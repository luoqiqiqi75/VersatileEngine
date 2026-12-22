/**
 * Pure TypeScript VE Command layer — CRUD registry + schema + bidirectional RPC.
 * All internal maps and remote sync hooks are encapsulated via ES2022 `#private` slots.
 */

import { Data, type Unsub } from "./data.js";

export const CMD_SEP = ".";

export class Result<T = unknown> {
  static readonly SUCCESS = 0;
  static readonly FAILED = -1;
  static readonly ACCEPTED = 1;

  constructor(
    public code: number = Result.SUCCESS,
    public message: string = "",
    public data: T = null as T
  ) {}

  isSuccess(): boolean {
    return this.code === Result.SUCCESS;
  }

  isError(): boolean {
    return this.code < 0;
  }

  isAccepted(): boolean {
    return this.code > 0;
  }

  static ok<T = unknown>(data: T = null as T, message: string = ""): Result<T> {
    return new Result(Result.SUCCESS, message, data);
  }

  static fail<T = unknown>(
    message: string = "",
    code: number = Result.FAILED,
    data: T = null as T
  ): Result<T> {
    return new Result(code < 0 ? code : Result.FAILED, message, data);
  }

  static accept<T = unknown>(
    message: string = "",
    code: number = Result.ACCEPTED,
    data: T = null as T
  ): Result<T> {
    return new Result(code > 0 ? code : Result.ACCEPTED, message, data);
  }

  toJSON(): Record<string, unknown> {
    const out: Record<string, unknown> = { code: this.code };
    if (this.message) out.message = this.message;
    if (this.data !== null && this.data !== undefined) out.data = this.data;
    return out;
  }
}

export interface CommandMeta {
  name: string;
  description: string;
  input_schema: Record<string, unknown>;
  output_schema: Record<string, unknown>;
  origin: string;
}

export interface CommandRegOptions {
  desc?: string;
  description?: string;
  input_schema?: Record<string, unknown>;
  output_schema?: Record<string, unknown>;
  raw?: boolean;
}

export type CommandHandler<P = Record<string, any>> = (params: P) => unknown | Promise<unknown>;
export type RawCommandHandler = (ctx: Data, input: Data, output: Data) => unknown | Promise<unknown>;

/** @internal */
export type _RemoteRunner = (key: string, params: Record<string, unknown>) => Promise<Result>;

interface LocalEntry {
  meta: CommandMeta;
  fn: CommandHandler<any> | RawCommandHandler;
  raw: boolean;
}

/** @internal */
export let _regRemoteCommand!: (
  reg: CommandRegistry,
  meta: CommandMeta,
  origin: string,
  runner: _RemoteRunner
) => void;
/** @internal */
export let _unregRemoteCommand!: (reg: CommandRegistry, name: string, origin?: string) => void;
/** @internal */
export let _clearRemoteOrigin!: (reg: CommandRegistry, origin: string) => void;
/** @internal */
export let _listCommandMeta!: (reg: CommandRegistry, localOnly?: boolean) => CommandMeta[];

export class CommandRegistry {
  #local = new Map<string, LocalEntry>();
  #remote = new Map<string, Map<string, { meta: CommandMeta; runner: _RemoteRunner }>>();
  #listeners: Array<(op: "reg" | "update" | "unreg", name: string, meta?: CommandMeta) => void> = [];

  static {
    _regRemoteCommand = (reg, meta, origin, runner) => reg.#regRemote(meta, origin, runner);
    _unregRemoteCommand = (reg, name, origin) => reg.#unregRemote(name, origin);
    _clearRemoteOrigin = (reg, origin) => reg.#clearRemoteOrigin(origin);
    _listCommandMeta = (reg, localOnly = false) => reg.#listMeta(localOnly);
  }

  #notify(op: "reg" | "update" | "unreg", name: string, meta?: CommandMeta): void {
    for (const fn of [...this.#listeners]) fn(op, name, meta);
  }

  onChange(fn: (op: "reg" | "update" | "unreg", name: string, meta?: CommandMeta) => void): Unsub {
    this.#listeners.push(fn);
    return () => {
      const idx = this.#listeners.indexOf(fn);
      if (idx >= 0) this.#listeners.splice(idx, 1);
    };
  }

  // --- CRUD ---

  reg<P = Record<string, any>>(
    key: string,
    fn: CommandHandler<P>,
    opts?: (Omit<CommandRegOptions, "raw"> & { raw?: false }) | string
  ): this;
  reg(key: string, fn: RawCommandHandler, opts: CommandRegOptions & { raw: true }): this;
  reg<P = Record<string, any>>(
    key: string,
    fn: CommandHandler<P> | RawCommandHandler,
    opts: CommandRegOptions | string = {}
  ): this {
    const options: CommandRegOptions = typeof opts === "string" ? { description: opts } : opts;
    const existed = this.#local.has(key);
    const meta: CommandMeta = {
      name: key,
      description: options.description ?? options.desc ?? "",
      input_schema: options.input_schema ?? { type: "object", properties: {} },
      output_schema: options.output_schema ?? { type: "object" },
      origin: "local",
    };
    this.#local.set(key, {
      meta,
      fn: fn as CommandHandler<any> | RawCommandHandler,
      raw: Boolean(options.raw),
    });
    this.#notify(existed ? "update" : "reg", key, meta);
    return this;
  }

  update<P = Record<string, any>>(
    key: string,
    fn?: CommandHandler<P> | RawCommandHandler,
    opts: CommandRegOptions | string = {}
  ): boolean {
    const options: CommandRegOptions = typeof opts === "string" ? { description: opts } : opts;
    const existing = this.#local.get(key);
    if (!existing) {
      if (!fn) return false;
      this.reg(key, fn as CommandHandler<P>, options as Omit<CommandRegOptions, "raw">);
      return true;
    }
    const meta: CommandMeta = {
      name: key,
      description: options.description ?? options.desc ?? existing.meta.description,
      input_schema: options.input_schema ?? existing.meta.input_schema,
      output_schema: options.output_schema ?? existing.meta.output_schema,
      origin: "local",
    };
    this.#local.set(key, {
      meta,
      fn: (fn as CommandHandler<any> | RawCommandHandler) ?? existing.fn,
      raw: options.raw ?? existing.raw,
    });
    this.#notify("update", key, meta);
    return true;
  }

  unreg(key: string): boolean {
    if (!this.#local.delete(key)) return false;
    this.#notify("unreg", key);
    return true;
  }

  // --- internal remote peer mirroring ---

  #pickRemote(key: string): { meta: CommandMeta; runner: _RemoteRunner } | undefined {
    const byOrigin = this.#remote.get(key);
    if (!byOrigin || byOrigin.size === 0) return undefined;
    for (const v of byOrigin.values()) return v;
    return undefined;
  }

  #regRemote(meta: CommandMeta, origin: string, runner: _RemoteRunner): void {
    const fullMeta: CommandMeta = {
      name: meta.name,
      description: meta.description ?? "",
      input_schema: meta.input_schema ?? { type: "object", properties: {} },
      output_schema: meta.output_schema ?? { type: "object" },
      origin,
    };
    let byOrigin = this.#remote.get(meta.name);
    const existed = Boolean(byOrigin && byOrigin.size > 0);
    if (!byOrigin) {
      byOrigin = new Map();
      this.#remote.set(meta.name, byOrigin);
    }
    byOrigin.set(origin, { meta: fullMeta, runner });
    this.#notify(existed ? "update" : "reg", meta.name, fullMeta);
  }

  #unregRemote(name: string, origin?: string): void {
    const byOrigin = this.#remote.get(name);
    if (!byOrigin) return;
    if (origin !== undefined) {
      if (!byOrigin.delete(origin)) return;
      if (byOrigin.size > 0) return;
    }
    this.#remote.delete(name);
    this.#notify("unreg", name);
  }

  #clearRemoteOrigin(origin: string): void {
    for (const [k, byOrigin] of [...this.#remote.entries()]) {
      if (byOrigin.has(origin)) this.#unregRemote(k, origin);
    }
  }

  #listMeta(localOnly: boolean = false): CommandMeta[] {
    return this.keys("", localOnly)
      .map((k) => this.describe(k))
      .filter((m): m is CommandMeta => m !== null);
  }

  // --- introspection ---

  has(key: string): boolean {
    return this.#local.has(key) || this.#pickRemote(key) !== undefined;
  }

  keys(prefix: string = "", localOnly: boolean = false): string[] {
    const set = new Set<string>(this.#local.keys());
    if (!localOnly) {
      for (const [k, byOrigin] of this.#remote.entries()) {
        if (byOrigin.size > 0) set.add(k);
      }
    }
    const sorted = [...set].sort();
    return prefix ? sorted.filter((k) => k.startsWith(prefix)) : sorted;
  }

  list(prefix: string = ""): string[] {
    return this.keys(prefix);
  }

  describe(key: string): CommandMeta | null {
    return this.#local.get(key)?.meta ?? this.#pickRemote(key)?.meta ?? null;
  }

  clear(): void {
    this.#local.clear();
    this.#remote.clear();
  }

  // --- execution ---

  async run<T = unknown>(key: string, params: Record<string, unknown> = {}): Promise<Result<T>> {
    const local = this.#local.get(key);
    if (local) return this.#runLocal<T>(local, params);
    const remote = this.#pickRemote(key);
    if (remote) return (await remote.runner(key, params)) as Result<T>;
    return Result.fail<T>(`command not found: ${key}`, -3);
  }

  async #runLocal<T>(entry: LocalEntry, params: Record<string, unknown>): Promise<Result<T>> {
    try {
      if (entry.raw) {
        const ctx = new Data("_ctx");
        const inD = new Data("_in");
        inD.fromNative(params);
        const outD = new Data("_out");
        const ret = await (entry.fn as RawCommandHandler)(ctx, inD, outD);
        if (ret instanceof Result) {
          if (ret.data === null && (outD.get() !== null || outD.count() > 0)) {
            ret.data = outD.toNative();
          }
          return ret as Result<T>;
        }
        return Result.ok<T>((ret === undefined ? outD.toNative() : ret) as T);
      }
      const ret = await (entry.fn as CommandHandler)(params);
      if (ret instanceof Result) return ret as Result<T>;
      return Result.ok<T>((ret === undefined ? null : ret) as T);
    } catch (err) {
      const msg = err instanceof Error ? err.message : String(err);
      return Result.fail<T>(msg);
    }
  }
}

export const command = new CommandRegistry();
export const cmd = command;
