/**
 * Pure TypeScript VE Command & Version Factory layer — aligned with C++ `ve/factory/*`:
 *   - Registered commands project live onto `d("ve/factory/cmd/<path>/instruction/...")`
 *   - Registered versions project live onto `d("ve/factory/version/<path>")`
 *   - Internal maps and remote sync hooks use ES2022 `#private` slots.
 */

import { COPY_STRICT, Data, batch, data as globalData, type Unsub } from "./data.js";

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
    messageOrCode: string | number = "",
    codeOrMessage: number | string = Result.FAILED,
    data: T = null as T
  ): Result<T> {
    if (typeof messageOrCode === "number") {
      const c = messageOrCode < 0 ? messageOrCode : Result.FAILED;
      const msg = typeof codeOrMessage === "string" ? codeOrMessage : "";
      return new Result(c, msg, data);
    }
    const c = typeof codeOrMessage === "number" && codeOrMessage < 0 ? codeOrMessage : Result.FAILED;
    return new Result(c, messageOrCode, data);
  }

  static accept<T = unknown>(
    messageOrCode: string | number = "",
    codeOrMessage: number | string = Result.ACCEPTED,
    data: T = null as T
  ): Result<T> {
    if (typeof messageOrCode === "number") {
      const c = messageOrCode < 0 ? -messageOrCode : messageOrCode || Result.ACCEPTED;
      const msg = typeof codeOrMessage === "string" ? codeOrMessage : "";
      return new Result(c, msg, data);
    }
    const c =
      typeof codeOrMessage === "number" && codeOrMessage > 0 ? codeOrMessage : Result.ACCEPTED;
    return new Result(c, messageOrCode, data);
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
  usage?: string;
  input_schema: Record<string, unknown>;
  output_schema: Record<string, unknown>;
  origin: string;
}

export interface CommandRegOptions {
  desc?: string;
  description?: string;
  usage?: string;
  input_schema?: Record<string, unknown>;
  output_schema?: Record<string, unknown>;
  raw?: boolean;
}

export type CommandHandler<P = Record<string, any>> = (params: P) => unknown | Promise<unknown>;
export type RawCommandHandler = (ctx: Data, input: Data, output: Data) => unknown | Promise<unknown>;
export type BatchCommandItem =
  | { cmd: string; params?: Record<string, unknown> }
  | [cmd: string, params?: Record<string, unknown>];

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
export let _setRemoteFallback!: (reg: CommandRegistry, origin: string, runner: _RemoteRunner) => void;
/** @internal */
export let _listCommandMeta!: (reg: CommandRegistry, localOnly?: boolean) => CommandMeta[];

function keyToPath(key: string): string {
  return key.replaceAll(CMD_SEP, "/");
}

export class CommandRegistry {
  #rootGetter: () => Data;
  #local = new Map<string, LocalEntry>();
  #remote = new Map<string, Map<string, { meta: CommandMeta; runner: _RemoteRunner }>>();
  #fallbacks = new Map<string, _RemoteRunner>();
  #listeners: Array<(op: "reg" | "update" | "unreg", name: string, meta?: CommandMeta) => void> = [];

  static {
    _regRemoteCommand = (reg, meta, origin, runner) => reg.#regRemote(meta, origin, runner);
    _unregRemoteCommand = (reg, name, origin) => reg.#unregRemote(name, origin);
    _clearRemoteOrigin = (reg, origin) => reg.#clearRemoteOrigin(origin);
    _setRemoteFallback = (reg, origin, runner) => reg.#fallbacks.set(origin, runner);
    _listCommandMeta = (reg, localOnly = false) => reg.#listMeta(localOnly);
  }

  constructor(rootGetter: () => Data = globalData.root) {
    this.#rootGetter = rootGetter;
  }

  #factoryRoot(create: boolean = true): Data | null {
    const root = this.#rootGetter();
    return create ? root.at("ve/factory/cmd") : root.find("ve/factory/cmd");
  }

  #syncToData(meta: CommandMeta): void {
    const fRoot = this.#factoryRoot(true)!;
    const relPath = keyToPath(meta.name);
    batch(() => {
      const node = fRoot.at(relPath);
      node.update(meta.origin);
      const inst = node.at("instruction");
      inst.update("description", meta.description);
      if (meta.usage !== undefined) {
        inst.update("usage", meta.usage);
      }
      inst.at("input_schema").fromNative(meta.input_schema, COPY_STRICT);
      inst.at("output_schema").fromNative(meta.output_schema, COPY_STRICT);
    });
  }

  #removeFromData(name: string): void {
    const fRoot = this.#factoryRoot(false);
    if (!fRoot) return;
    const relPath = keyToPath(name);
    const target = fRoot.find(relPath);
    if (!target) return;
    batch(() => {
      let parent = target.parent();
      fRoot.erase(relPath);
      while (parent && parent !== fRoot && parent.empty() && parent.get() === null) {
        const up = parent.parent();
        up?.take(parent);
        parent = up;
      }
    });
  }

  #readLiveMeta(fallback: CommandMeta): CommandMeta {
    const fRoot = this.#factoryRoot(false);
    const node = fRoot?.find(keyToPath(fallback.name));
    const inst = node?.find("instruction");
    if (!inst) return fallback;
    const desc = inst.get<string>("description");
    const usage = inst.get<string>("usage");
    const inSchema = inst.find("input_schema")?.toNative();
    const outSchema = inst.find("output_schema")?.toNative();
    return {
      name: fallback.name,
      description: typeof desc === "string" ? desc : fallback.description,
      ...(typeof usage === "string" && usage ? { usage } : fallback.usage ? { usage: fallback.usage } : {}),
      input_schema:
        inSchema && typeof inSchema === "object" && !Array.isArray(inSchema)
          ? (inSchema as Record<string, unknown>)
          : fallback.input_schema,
      output_schema:
        outSchema && typeof outSchema === "object" && !Array.isArray(outSchema)
          ? (outSchema as Record<string, unknown>)
          : fallback.output_schema,
      origin: typeof node?.get() === "string" ? (node.get() as string) : fallback.origin,
    };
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
      ...(options.usage ? { usage: options.usage } : {}),
      input_schema: options.input_schema ?? { type: "object", properties: {} },
      output_schema: options.output_schema ?? { type: "object" },
      origin: "local",
    };
    this.#local.set(key, {
      meta,
      fn: fn as CommandHandler<any> | RawCommandHandler,
      raw: Boolean(options.raw),
    });
    this.#syncToData(meta);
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
    const curMeta = this.#readLiveMeta(existing.meta);
    const meta: CommandMeta = {
      name: key,
      description: options.description ?? options.desc ?? curMeta.description,
      ...((options.usage ?? curMeta.usage) ? { usage: options.usage ?? curMeta.usage } : {}),
      input_schema: options.input_schema ?? curMeta.input_schema,
      output_schema: options.output_schema ?? curMeta.output_schema,
      origin: "local",
    };
    this.#local.set(key, {
      meta,
      fn: (fn as CommandHandler<any> | RawCommandHandler) ?? existing.fn,
      raw: options.raw ?? existing.raw,
    });
    this.#syncToData(meta);
    this.#notify("update", key, meta);
    return true;
  }

  unreg(key: string): boolean {
    if (!this.#local.delete(key)) return false;
    const rem = this.#pickRemote(key);
    if (rem) this.#syncToData(rem.meta);
    else this.#removeFromData(key);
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
      ...(meta.usage ? { usage: meta.usage } : {}),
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
    if (!this.#local.has(meta.name)) this.#syncToData(fullMeta);
    this.#notify(existed ? "update" : "reg", meta.name, fullMeta);
  }

  #unregRemote(name: string, origin?: string): void {
    const byOrigin = this.#remote.get(name);
    if (!byOrigin) return;
    if (origin !== undefined) {
      if (!byOrigin.delete(origin)) return;
      if (byOrigin.size > 0) {
        if (!this.#local.has(name)) {
          const next = this.#pickRemote(name);
          if (next) this.#syncToData(next.meta);
        }
        return;
      }
    }
    this.#remote.delete(name);
    if (!this.#local.has(name)) this.#removeFromData(name);
    this.#notify("unreg", name);
  }

  #clearRemoteOrigin(origin: string): void {
    this.#fallbacks.delete(origin);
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

  describe(key: string): CommandMeta | null {
    const base = this.#local.get(key)?.meta ?? this.#pickRemote(key)?.meta;
    if (!base) return null;
    return this.#readLiveMeta(base);
  }

  clear(): void {
    this.#local.clear();
    this.#remote.clear();
    this.#fallbacks.clear();
    const root = this.#rootGetter();
    root.erase("ve/factory/cmd");
  }

  // --- execution ---

  async run<T = unknown>(key: string, params: Record<string, unknown> = {}): Promise<Result<T>> {
    const local = this.#local.get(key);
    if (local) return this.#runLocal<T>(local, params);
    const remote = this.#pickRemote(key);
    if (remote) return (await remote.runner(key, params)) as Result<T>;
    for (const runner of this.#fallbacks.values()) {
      return (await runner(key, params)) as Result<T>;
    }
    if (key === "search") return this.#runBuiltinSearch(params) as Result<T>;
    return Result.fail<T>(-3, `command not found: ${key}`);
  }

  async batch(items: readonly BatchCommandItem[]): Promise<Result[]> {
    const results: Result[] = [];
    for (const item of items) {
      const key = Array.isArray(item) ? item[0] : item.cmd;
      const params = (Array.isArray(item) ? item[1] : item.params) ?? {};
      results.push(await this.run(key, params));
    }
    return results;
  }

  #runBuiltinSearch(params: Record<string, unknown>): Result<{ matches: string[]; count: number }> {
    const pattern = typeof params.pattern === "string" ? params.pattern : "";
    const rootPath = typeof params.root === "string" ? params.root : "";
    const mode = (params.mode ?? "contains") as "contains" | "glob" | "exact";
    const target = (params.target ?? "key") as "key" | "value";
    const caseSensitive = Boolean(params.case_sensitive ?? params.caseSensitive ?? false);
    const top = typeof params.top === "number" ? params.top : 100;

    const baseRoot = this.#rootGetter();
    const startNode = rootPath ? baseRoot.find(rootPath) : baseRoot;
    if (!startNode) return Result.fail(-3, `not found: ${rootPath}`);
    try {
      const matches = startNode.search(pattern, { mode, target, caseSensitive, top });
      return Result.ok({ matches, count: matches.length });
    } catch (err) {
      const msg = err instanceof Error ? err.message : String(err);
      return Result.fail(-2, msg);
    }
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

/** Named version registry stored under `ve/factory/version/<key>` (aligned with C++ `ve::version`). */
export const version = {
  reg(key: string, ver: number, rootGetter: () => Data = globalData.root): void {
    rootGetter().at(`ve/factory/version/${keyToPath(key)}`).set(ver);
  },
  number(key: string, rootGetter: () => Data = globalData.root): number {
    const v = rootGetter().find(`ve/factory/version/${keyToPath(key)}`)?.get();
    return typeof v === "number" ? v : 0;
  },
  check(key: string, minApi: number, rootGetter: () => Data = globalData.root): boolean {
    return this.number(key, rootGetter) >= minApi;
  },
};

export const command = new CommandRegistry();
export const cmd = command;
