/**
 * Pure TypeScript VE Command layer — CRUD registry + schema + bidirectional RPC.
 */

import { Data, data as globalData, type Unsub } from "./data.js";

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
export type RemoteRunner = (key: string, params: Record<string, unknown>) => Promise<Result>;

interface LocalEntry {
  meta: CommandMeta;
  fn: CommandHandler<any> | RawCommandHandler;
  raw: boolean;
}

export class CommandRegistry {
  private _rootGetter: () => Data;
  private _local = new Map<string, LocalEntry>();
  // name -> (origin -> { meta, runner }) so multiple connections can expose the same command safely
  private _remote = new Map<string, Map<string, { meta: CommandMeta; runner: RemoteRunner }>>();
  private _listeners: Array<(op: "reg" | "update" | "unreg", name: string, meta?: CommandMeta) => void> = [];

  constructor(rootGetter: () => Data = globalData.root) {
    this._rootGetter = rootGetter;
  }

  private _factoryRoot(): Data {
    return this._rootGetter().at("_ve/factory/cmd");
  }

  private _syncToData(meta: CommandMeta): void {
    const path = meta.name.replaceAll(CMD_SEP, "/");
    const node = this._factoryRoot().at(path);
    node.set(meta.origin);
    const inst = node.at("instruction");
    inst.set("description", meta.description);
    inst.set("input_schema", meta.input_schema);
    inst.set("output_schema", meta.output_schema);
  }

  private _removeFromData(name: string): void {
    this._factoryRoot().erase(name.replaceAll(CMD_SEP, "/"));
  }

  private _notify(op: "reg" | "update" | "unreg", name: string, meta?: CommandMeta): void {
    for (const fn of [...this._listeners]) fn(op, name, meta);
  }

  onChange(fn: (op: "reg" | "update" | "unreg", name: string, meta?: CommandMeta) => void): Unsub {
    this._listeners.push(fn);
    return () => {
      const idx = this._listeners.indexOf(fn);
      if (idx >= 0) this._listeners.splice(idx, 1);
    };
  }

  // --- CRUD ---

  reg<P = Record<string, any>>(
    key: string,
    fn: CommandHandler<P>,
    opts?: (Omit<CommandRegOptions, "raw"> & { raw?: false }) | string
  ): this;
  reg(
    key: string,
    fn: RawCommandHandler,
    opts: CommandRegOptions & { raw: true }
  ): this;
  reg<P = Record<string, any>>(
    key: string,
    fn: CommandHandler<P> | RawCommandHandler,
    opts: CommandRegOptions | string = {}
  ): this {
    const options: CommandRegOptions = typeof opts === "string" ? { description: opts } : opts;
    const existed = this._local.has(key);
    const meta: CommandMeta = {
      name: key,
      description: options.description ?? options.desc ?? "",
      input_schema: options.input_schema ?? { type: "object", properties: {} },
      output_schema: options.output_schema ?? { type: "object" },
      origin: "local",
    };
    this._local.set(key, { meta, fn: fn as CommandHandler<any> | RawCommandHandler, raw: Boolean(options.raw) });
    this._syncToData(meta);
    this._notify(existed ? "update" : "reg", key, meta);
    return this;
  }

  update<P = Record<string, any>>(
    key: string,
    fn?: CommandHandler<P> | RawCommandHandler,
    opts: CommandRegOptions | string = {}
  ): boolean {
    const options: CommandRegOptions = typeof opts === "string" ? { description: opts } : opts;
    const existing = this._local.get(key);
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
    this._local.set(key, {
      meta,
      fn: (fn as CommandHandler<any> | RawCommandHandler) ?? existing.fn,
      raw: options.raw ?? existing.raw,
    });
    this._syncToData(meta);
    this._notify("update", key, meta);
    return true;
  }

  unreg(key: string): boolean {
    if (!this._local.delete(key)) return false;
    if (!this._remote.has(key)) this._removeFromData(key);
    this._notify("unreg", key);
    return true;
  }

  // --- remote peer mirroring ---

  private _pickRemote(key: string): { meta: CommandMeta; runner: RemoteRunner } | undefined {
    const byOrigin = this._remote.get(key);
    if (!byOrigin || byOrigin.size === 0) return undefined;
    for (const v of byOrigin.values()) return v;
    return undefined;
  }

  regRemote(meta: CommandMeta, origin: string, runner: RemoteRunner): void {
    const fullMeta: CommandMeta = {
      name: meta.name,
      description: meta.description ?? "",
      input_schema: meta.input_schema ?? { type: "object", properties: {} },
      output_schema: meta.output_schema ?? { type: "object" },
      origin,
    };
    let byOrigin = this._remote.get(meta.name);
    const existed = Boolean(byOrigin && byOrigin.size > 0);
    if (!byOrigin) {
      byOrigin = new Map();
      this._remote.set(meta.name, byOrigin);
    }
    byOrigin.set(origin, { meta: fullMeta, runner });
    if (!this._local.has(meta.name)) this._syncToData(fullMeta);
    this._notify(existed ? "update" : "reg", meta.name, fullMeta);
  }

  unregRemote(name: string, origin?: string): void {
    const byOrigin = this._remote.get(name);
    if (!byOrigin) return;
    if (origin !== undefined) {
      if (!byOrigin.delete(origin)) return;
      if (byOrigin.size > 0) return;
    }
    this._remote.delete(name);
    if (!this._local.has(name)) this._removeFromData(name);
    this._notify("unreg", name);
  }

  clearRemoteOrigin(origin: string): void {
    for (const [k, byOrigin] of [...this._remote.entries()]) {
      if (byOrigin.has(origin)) this.unregRemote(k, origin);
    }
  }

  // --- introspection ---

  has(key: string): boolean {
    return this._local.has(key) || this._pickRemote(key) !== undefined;
  }

  keys(prefix: string = "", localOnly: boolean = false): string[] {
    const set = new Set<string>(this._local.keys());
    if (!localOnly) {
      for (const [k, byOrigin] of this._remote.entries()) {
        if (byOrigin.size > 0) set.add(k);
      }
    }
    const sorted = [...set].sort();
    return prefix ? sorted.filter((k) => k.startsWith(prefix)) : sorted;
  }

  describe(key: string): CommandMeta | null {
    return this._local.get(key)?.meta ?? this._pickRemote(key)?.meta ?? null;
  }

  listMeta(localOnly: boolean = false): CommandMeta[] {
    return this.keys("", localOnly)
      .map((k) => this.describe(k))
      .filter((m): m is CommandMeta => m !== null);
  }

  clear(): void {
    this._local.clear();
    this._remote.clear();
  }

  // --- execution ---

  async run<T = unknown>(key: string, params: Record<string, unknown> = {}): Promise<Result<T>> {
    const local = this._local.get(key);
    if (local) return this._runLocal<T>(local, params);
    const remote = this._pickRemote(key);
    if (remote) return (await remote.runner(key, params)) as Result<T>;
    return Result.fail<T>(`command not found: ${key}`, -3);
  }

  private async _runLocal<T>(entry: LocalEntry, params: Record<string, unknown>): Promise<Result<T>> {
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
