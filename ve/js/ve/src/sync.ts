/**
 * Unified VE NodeClient for Browser & Node.js (Data + Asset + Command).
 *
 * Speaks standard C++ Envelope v2.1 + NodeHttpServer routes (`/d`, `/a`, `/cmd`, `/data`, `/asset`, `/command`),
 * interoperating directly with both C++ `NodeWsServer` / `NodeHttpServer` and Python `SyncHub`:
 *   - Client parameters live at `ve/client/node/<linkKey>/config/{url,http_url,mount_path,subscribe_root,subscribe_paths,reconnect,reconnect_ms,timeout_ms}`.
 *   - Live telemetry & state live at `ve/client/node/<linkKey>/runtime/{connected,last_error,bytes_sent,bytes_received,messages_received,events_received}`.
 */

import { Asset, AssetMountTable, asset as globalAsset } from "./asset.js";
import {
  type CommandMeta,
  CommandRegistry,
  Result,
  _clearRemoteOrigin,
  _regRemoteCommand,
  _setRemoteFallback,
  command as globalCommand,
} from "./command.js";
import {
  COPY_DEFAULT,
  COPY_REMOVE,
  COPY_STRICT,
  COPY_UPDATE,
  Data,
  type Unsub,
  batch,
  data as globalData,
  splitPath,
} from "./data.js";

export interface SocketAdapter {
  send(text: string): void;
  close(): void;
  onOpen(fn: () => void): void;
  onMessage(fn: (text: string) => void): void;
  onClose(fn: () => void): void;
  onError(fn: (err: unknown) => void): void;
}

function createWebSocketAdapter(url: string): SocketAdapter {
  const WS = globalThis.WebSocket;
  if (!WS) throw new Error("Global WebSocket not available; provide a custom socketFactory");
  const ws = new WS(url);
  return {
    send: (text) => ws.send(text),
    close: () => ws.close(),
    onOpen: (fn) => {
      ws.addEventListener("open", () => fn());
    },
    onMessage: (fn) => {
      ws.addEventListener("message", (ev: MessageEvent) => {
        fn(typeof ev.data === "string" ? ev.data : String(ev.data));
      });
    },
    onClose: (fn) => {
      ws.addEventListener("close", () => fn());
    },
    onError: (fn) => {
      ws.addEventListener("error", (ev: unknown) => fn(ev));
    },
  };
}

function normPath(path: string): string {
  return splitPath(path).join("/");
}

function deriveHttpUrl(wsUrl: string): string {
  if (!wsUrl) return "";
  try {
    const u = new URL(wsUrl);
    const proto = u.protocol === "wss:" || u.protocol === "https:" ? "https:" : "http:";
    return `${proto}//${u.host}`;
  } catch {
    return "";
  }
}

/** Sync incoming root snapshot without clobbering the local process's own `ve/` system subtree. */
function syncSnapshotPreservingLocalVe(target: Data, incoming: Data, isGlobalRoot: boolean): void {
  if (!isGlobalRoot) {
    target.copy(incoming, COPY_STRICT | COPY_UPDATE);
    return;
  }
  const incomingEntries = incoming.childEntries().filter((e) => e.key !== "ve");
  const incomingKeys = new Set(incomingEntries.map((e) => e.key));
  for (const { key, data: curChild } of target.childEntries()) {
    if (key === "ve") continue;
    if (!incomingKeys.has(key)) target.take(curChild);
  }
  for (const { key, data: srcChild } of incomingEntries) {
    let dst = target.find(key);
    if (!dst) dst = target.append(srcChild.name());
    dst.copy(srcChild, COPY_DEFAULT | COPY_REMOVE | COPY_UPDATE);
  }
  target.update(incoming.get());
}

export type SubscribeTarget = string | { path: string; depth?: number; immediate?: boolean; once?: boolean };

export interface SubscribeOptions {
  depth?: number;
  immediate?: boolean;
  once?: boolean;
}

export interface AsyncCallOptions {
  async?: boolean;
  waitResult?: boolean;
  onAccepted?: () => void;
}

export interface ImportOptions {
  flags?: number;
  insert?: boolean;
  replace?: boolean;
  remove?: boolean;
  update?: boolean;
}

export interface ChildrenOptions {
  offset?: number;
  limit?: number;
  value?: boolean;
  meta?: boolean;
}

export type ReorderSpec =
  | { from: number; to: number }
  | { order: readonly (number | string)[] };

export interface ConnectOptions {
  httpUrl?: string;
  subscribeRoot?: boolean;
  subscribePaths?: SubscribeTarget[];
  reconnect?: boolean;
  reconnectMs?: number;
  timeoutMs?: number;
  socketFactory?: (url: string) => SocketAdapter;
  rootGetter?: () => Data;
  assets?: AssetMountTable;
  registry?: CommandRegistry;
}

export interface LinkStats {
  bytesReceived: number;
  bytesSent: number;
  messagesReceived: number;
  eventsReceived: number;
}

export class NodeClient {
  readonly url: string;
  readonly httpUrl: string;
  readonly mountPath: string;
  readonly stats: LinkStats = {
    bytesReceived: 0,
    bytesSent: 0,
    messagesReceived: 0,
    eventsReceived: 0,
  };

  #socketFactory?: (url: string) => SocketAdapter;
  #rootGetter: () => Data;
  #assets: AssetMountTable;
  #cmd: CommandRegistry;
  #linkPath: string;
  #origin: string;
  #sock: SocketAdapter | null = null;
  #connected = false;
  #closed = false;
  #nextId = 1;
  #pending = new Map<
    number,
    {
      resolve: (msg: Record<string, unknown>) => void;
      reject: (err: Error) => void;
      timer: ReturnType<typeof setTimeout>;
      waitAsyncResult: boolean;
      onAccepted?: () => void;
    }
  >();
  #subscriptions = new Map<string, { depth: number; once: boolean }>();
  #initialTargets: SubscribeTarget[] | undefined;
  #reconnectTimer: ReturnType<typeof setTimeout> | null = null;
  #stateListeners: Array<(connected: boolean) => void> = [];

  constructor(url: string, mountPath: string = "", options: ConnectOptions = {}) {
    this.mountPath = normPath(mountPath);
    this.#rootGetter = options.rootGetter ?? globalData.root;
    this.#assets = options.assets ?? globalAsset;
    this.#cmd = options.registry ?? globalCommand;
    this.#socketFactory = options.socketFactory;
    this.#initialTargets = options.subscribePaths;
    const linkKey = this.mountPath || "root";
    this.#linkPath = `ve/client/node/${linkKey}`;
    this.#origin = `link:${linkKey}:${Math.random().toString(36).slice(2, 8)}`;

    const cfg = this.#configNode();
    const resolvedUrl = url || cfg.get<string>("url") || "";
    this.url = resolvedUrl;
    const resolvedHttp = (
      options.httpUrl ??
      cfg.get<string>("http_url") ??
      deriveHttpUrl(resolvedUrl)
    ).replace(/\/+$/, "");
    this.httpUrl = resolvedHttp;

    const subscribeRoot = options.subscribeRoot ?? Boolean(cfg.get("subscribe_root") ?? false);
    const preSubPaths = cfg.find("subscribe_paths")?.toNative();
    const subscribePathStrings = options.subscribePaths
      ? options.subscribePaths.map((t) => (typeof t === "string" ? t : t.path))
      : Array.isArray(preSubPaths)
        ? preSubPaths.map(String)
        : undefined;
    const reconnect = options.reconnect ?? Boolean(cfg.get("reconnect") ?? true);
    const reconnectMs = options.reconnectMs ?? (Number(cfg.get("reconnect_ms")) || 1000);
    const timeoutMs = options.timeoutMs ?? (Number(cfg.get("timeout_ms")) || 15000);

    batch(() => {
      cfg.update("url", resolvedUrl);
      cfg.update("http_url", resolvedHttp);
      cfg.update("mount_path", this.mountPath);
      cfg.update("subscribe_root", subscribeRoot);
      if (subscribePathStrings) {
        cfg.at("subscribe_paths").fromNative(subscribePathStrings, COPY_STRICT);
      }
      cfg.update("reconnect", reconnect);
      cfg.update("reconnect_ms", reconnectMs);
      cfg.update("timeout_ms", timeoutMs);

      const rt = this.#runtimeNode();
      rt.update("connected", false);
      rt.update("last_error", "");
      rt.update("bytes_sent", 0);
      rt.update("bytes_received", 0);
      rt.update("messages_received", 0);
      rt.update("events_received", 0);
    });
  }

  #configNode(): Data {
    return this.#rootGetter().at(`${this.#linkPath}/config`);
  }

  #runtimeNode(): Data {
    return this.#rootGetter().at(`${this.#linkPath}/runtime`);
  }

  #httpBase(): string {
    const live = (this.#configNode().get<string>("http_url") || this.httpUrl || deriveHttpUrl(this.url)).replace(
      /\/+$/,
      ""
    );
    return live;
  }

  #timeoutMs(): number {
    return Number(this.#configNode().get("timeout_ms")) || 15000;
  }

  #reconnectEnabled(): boolean {
    return Boolean(this.#configNode().get("reconnect") ?? true);
  }

  #reconnectMs(): number {
    return Number(this.#configNode().get("reconnect_ms")) || 1000;
  }

  #subscribeRootEnabled(): boolean {
    return Boolean(this.#configNode().get("subscribe_root") ?? false);
  }

  #resolveInitialTargets(): SubscribeTarget[] | undefined {
    if (this.#initialTargets && this.#initialTargets.length > 0) return this.#initialTargets;
    const node = this.#configNode().find("subscribe_paths");
    if (!node) return undefined;
    const val = node.toNative();
    return Array.isArray(val) && val.length > 0 ? val.map(String) : undefined;
  }

  get connected(): boolean {
    return this.#connected;
  }

  onStateChange(fn: (connected: boolean) => void): Unsub {
    this.#stateListeners.push(fn);
    return () => {
      const idx = this.#stateListeners.indexOf(fn);
      if (idx >= 0) this.#stateListeners.splice(idx, 1);
    };
  }

  #mountNode(): Data {
    const root = this.#rootGetter();
    return this.mountPath ? root.at(this.mountPath) : root;
  }

  #applyIncomingData(remotePath: string, payload: unknown, depth: number = -1): void {
    const p = normPath(remotePath);
    const isGlobalRoot = !this.mountPath && !p;
    batch(() => {
      const target = p ? this.#mountNode().at(p) : this.#mountNode();
      if (depth === 0) {
        target.update(payload);
        return;
      }
      const tmp = new Data(target.name());
      tmp.fromNative(payload);
      syncSnapshotPreservingLocalVe(target, tmp, isGlobalRoot);
    }, this.#origin);
  }

  connect(): Promise<this> {
    this.#closed = false;
    return new Promise((resolve, reject) => {
      let settled = false;
      const liveUrl = this.#configNode().get<string>("url") || this.url;
      const factory = this.#socketFactory ?? createWebSocketAdapter;
      const sock = factory(liveUrl);
      this.#sock = sock;

      sock.onOpen(async () => {
        this.#connected = true;
        batch(() => {
          const rt = this.#runtimeNode();
          rt.update("connected", true);
          rt.update("last_error", "");
        });
        for (const fn of [...this.#stateListeners]) fn(true);

        _setRemoteFallback(this.#cmd, this.#origin, (k, p) => this.call(k, p));

        try {
          await this.commands();
          if (this.#subscriptions.size > 0) {
            for (const [p, sub] of [...this.#subscriptions.entries()]) {
              if (!sub.once) {
                await this.subscribe(p, { depth: sub.depth, immediate: true });
              }
            }
          } else {
            const targets = this.#resolveInitialTargets();
            if (targets && targets.length > 0) {
              for (const t of targets) {
                if (typeof t === "string") {
                  await this.subscribe(t, { immediate: true });
                } else {
                  await this.subscribe(t.path, {
                    depth: t.depth ?? -1,
                    immediate: t.immediate ?? true,
                    once: t.once ?? false,
                  });
                }
              }
            } else if (this.#subscribeRootEnabled()) {
              await this.subscribe("", { depth: -1, immediate: true });
            }
          }
          if (!settled) {
            settled = true;
            resolve(this);
          }
        } catch (err) {
          const errMsg = err instanceof Error ? err.message : String(err);
          this.#runtimeNode().update("last_error", errMsg);
          if (!settled) {
            settled = true;
            reject(err);
          }
        }
      });

      sock.onMessage((text) => {
        this.stats.bytesReceived += text.length;
        this.stats.messagesReceived += 1;
        const rt = this.#runtimeNode();
        rt.set("bytes_received", this.stats.bytesReceived);
        rt.set("messages_received", this.stats.messagesReceived);
        try {
          const msg = JSON.parse(text) as Record<string, unknown>;
          this.#handleIncoming(msg);
        } catch {
          // ignore malformed frame
        }
      });

      sock.onError((err) => {
        const errObj = err instanceof Error ? err : new Error(String(err));
        this.#runtimeNode().update("last_error", errObj.message);
        if (!settled) {
          settled = true;
          reject(errObj);
        }
      });

      sock.onClose(() => {
        this.#connected = false;
        this.#runtimeNode().update("connected", false);
        for (const fn of [...this.#stateListeners]) fn(false);
        this.#rejectAllPending(new Error("Disconnected"));
        _clearRemoteOrigin(this.#cmd, this.#origin);
        if (!this.#closed && this.#reconnectEnabled()) {
          this.#reconnectTimer = setTimeout(() => {
            if (!this.#closed) void this.connect().catch(() => {});
          }, this.#reconnectMs());
        }
      });
    });
  }

  close(): void {
    this.#closed = true;
    if (this.#reconnectTimer) {
      clearTimeout(this.#reconnectTimer);
      this.#reconnectTimer = null;
    }
    this.#subscriptions.clear();
    this.#rejectAllPending(new Error("Closed"));
    _clearRemoteOrigin(this.#cmd, this.#origin);
    this.#sock?.close();
    this.#sock = null;
    this.#connected = false;
    this.#runtimeNode().update("connected", false);
  }

  // --- Unified Asset operations over NodeHttpServer (/a, /asset) ---

  async remoteAssets(): Promise<string[]> {
    const resp = await globalThis.fetch(`${this.#httpBase()}/a`);
    if (!resp.ok) throw new Error(`HTTP ${resp.status} /a`);
    const list = await resp.json();
    return Array.isArray(list) ? list.map(String) : [];
  }

  async fetchAsset(
    remotePath: string,
    mountAs?: string,
    options: { compress?: boolean } = {}
  ): Promise<Asset> {
    const p = normPath(remotePath);
    const qs = options.compress ? "?compress=1" : "";
    const shard = await Asset.fetch(`${this.#httpBase()}/asset/${p}${qs}`);
    const targetMount = mountAs === undefined ? p : normPath(mountAs);
    if (targetMount) this.#assets.mount(targetMount, shard);
    return shard;
  }

  async pushAsset(
    remotePath: string,
    shard: Asset,
    options: { compress?: boolean; checksum?: boolean } = {}
  ): Promise<void> {
    const p = normPath(remotePath);
    const bytes = shard.toBytes({ compress: options.compress, checksum: options.checksum });
    const resp = await globalThis.fetch(`${this.#httpBase()}/asset/${p}`, {
      method: "PUT",
      headers: { "Content-Type": "application/octet-stream" },
      body: bytes as unknown as BodyInit,
    });
    if (!resp.ok) throw new Error(`HTTP ${resp.status} PUT /asset/${p}`);
  }

  async unmountRemoteAsset(remotePath: string): Promise<void> {
    const p = normPath(remotePath);
    const resp = await globalThis.fetch(`${this.#httpBase()}/asset/${p}`, { method: "DELETE" });
    if (!resp.ok) throw new Error(`HTTP ${resp.status} DELETE /asset/${p}`);
  }

  async fetchData<T = unknown>(remotePath: string = ""): Promise<T> {
    const p = normPath(remotePath);
    const urlPath = p ? `/d/${p}` : "/d";
    const resp = await globalThis.fetch(`${this.#httpBase()}${urlPath}`);
    if (!resp.ok) throw new Error(`HTTP ${resp.status} ${urlPath}`);
    return (await resp.json()) as T;
  }

  // --- Standard VE Envelope v2.1 Data & Command Operations ---

  async get<T = unknown>(remotePath: string = ""): Promise<T> {
    const p = normPath(remotePath);
    const resp = await this.#request({ op: "get", params: { path: p } });
    const data = resp.data as Record<string, unknown> | undefined;
    return (data?.value ?? null) as T;
  }

  async set(remotePath: string, value: unknown): Promise<void> {
    const p = normPath(remotePath);
    const isPlainObj =
      value !== null &&
      typeof value === "object" &&
      !Array.isArray(value) &&
      !(value instanceof Uint8Array);
    this.#applyIncomingData(p, value, isPlainObj ? -1 : 0);
    await this.#request({ op: "set", params: { path: p, value } });
  }

  async export(
    remotePath: string = "",
    options: { depth?: number; format?: string } = {}
  ): Promise<unknown> {
    const p = normPath(remotePath);
    const depth = options.depth ?? -1;
    const params: Record<string, unknown> = { path: p, depth };
    if (options.format) params.format = options.format;
    const resp = await this.#request({ op: "export", params });
    const data = resp.data as Record<string, unknown> | undefined;
    if (options.format) return data;
    if (data && "tree" in data) {
      this.#applyIncomingData(p, data.tree, depth);
      return data.tree;
    }
    return null;
  }

  async import(remotePath: string, tree: unknown, options: ImportOptions = {}): Promise<void> {
    const p = normPath(remotePath);
    const params: Record<string, unknown> = {
      path: p,
      tree,
      insert: options.insert ?? true,
      replace: options.replace ?? true,
      remove: options.remove ?? false,
      update: options.update ?? false,
    };
    if (options.flags !== undefined) params.flags = options.flags;
    this.#applyIncomingData(p, tree, -1);
    await this.#request({ op: "import", params });
  }

  async meta(remotePath: string = ""): Promise<{ type: string; count: number } | null> {
    const p = normPath(remotePath);
    const resp = await this.#request({ op: "meta", params: { path: p } });
    if (resp.code !== 0) return null;
    return (resp.data as { type: string; count: number }) ?? null;
  }

  async children(
    remotePath: string = "",
    options: ChildrenOptions = {}
  ): Promise<Array<{ key: string; value?: unknown; type?: string; count?: number }>> {
    const p = normPath(remotePath);
    const resp = await this.#request({
      op: "children",
      params: {
        path: p,
        offset: options.offset ?? 0,
        limit: options.limit ?? -1,
        value: options.value ?? false,
        meta: options.meta ?? false,
      },
    });
    const data = resp.data as { children?: unknown } | undefined;
    return Array.isArray(data?.children) ? data.children : [];
  }

  async erase(remotePath: string): Promise<boolean> {
    const p = normPath(remotePath);
    if (p) {
      batch(() => {
        this.#mountNode().erase(p);
      }, this.#origin);
    }
    const resp = await this.#request({ op: "erase", params: { path: p } });
    return resp.code === 0;
  }

  async reorder(remotePath: string, spec: ReorderSpec): Promise<boolean> {
    const p = normPath(remotePath);
    const params: Record<string, unknown> =
      "order" in spec
        ? { path: p, order: [...spec.order] }
        : { path: p, from: spec.from, to: spec.to };
    batch(() => {
      const target = p ? this.#mountNode().find(p) : this.#mountNode();
      if (!target) return;
      if ("order" in spec) target.reorder(spec.order);
      else target.reorder(spec.from, spec.to);
    }, this.#origin);
    const resp = await this.#request({ op: "reorder", params });
    if (resp.code !== 0) return false;
    const data = resp.data as { changed?: unknown } | undefined;
    return Boolean(data?.changed ?? true);
  }

  async trigger(remotePath: string = ""): Promise<boolean> {
    const p = normPath(remotePath);
    const resp = await this.#request({ op: "trigger", params: { path: p } });
    return resp.code === 0;
  }

  async subscribe(
    remotePath: string = "",
    depthOrOpts: number | SubscribeOptions = {},
    immediateArg?: boolean
  ): Promise<unknown> {
    const p = normPath(remotePath);
    const opts: SubscribeOptions =
      typeof depthOrOpts === "number"
        ? { depth: depthOrOpts, immediate: immediateArg ?? true }
        : depthOrOpts;
    const depth = opts.depth ?? -1;
    const immediate = opts.immediate ?? true;
    const once = opts.once ?? false;
    this.#subscriptions.set(p, { depth, once });

    const resp = await this.#request({
      op: "subscribe",
      params: { path: p, depth, immediate, once },
    });
    if (immediate && resp.code === 0 && "data" in resp) {
      this.#applyIncomingData(p, resp.data, depth);
    }
    return resp.data;
  }

  async unsubscribe(remotePath: string = ""): Promise<void> {
    const p = normPath(remotePath);
    this.#subscriptions.delete(p);
    if (this.#connected) {
      await this.#request({ op: "unsubscribe", params: { path: p } });
    }
  }

  async commands(): Promise<Array<{ name: string; help: string }>> {
    const resp = await this.#request({ op: "commands" });
    const data = resp.data as { commands?: Array<{ name: string; help?: string }> } | undefined;
    const list = Array.isArray(data?.commands) ? data.commands : [];
    _clearRemoteOrigin(this.#cmd, this.#origin);
    _setRemoteFallback(this.#cmd, this.#origin, (k, p) => this.call(k, p));
    for (const item of list) {
      if (!item?.name) continue;
      const meta: CommandMeta = {
        name: item.name,
        description: item.help ?? "",
        input_schema: { type: "object", properties: {} },
        output_schema: { type: "object" },
        origin: this.#origin,
      };
      _regRemoteCommand(this.#cmd, meta, this.#origin, (k, p) => this.call(k, p));
    }
    return list.map((c) => ({ name: c.name, help: c.help ?? "" }));
  }

  async describe(name: string): Promise<CommandMeta | null> {
    const resp = await this.#request({ op: "describe", params: { name } });
    if (resp.code !== 0) return null;
    return (resp.data as CommandMeta) ?? null;
  }

  async call<T = unknown>(
    key: string,
    params: Record<string, unknown> = {},
    options: AsyncCallOptions = {}
  ): Promise<Result<T>> {
    const isAsync = Boolean(options.async);
    const waitResult = options.waitResult ?? true;
    const payload: Record<string, unknown> = { cmd: key, params };
    if (isAsync) payload.async = true;

    const resp = await this.#request(payload, {
      waitAsyncResult: isAsync && waitResult,
      onAccepted: options.onAccepted,
    });
    if (resp.accepted === true && !waitResult) {
      return Result.accept<T>();
    }
    return new Result<T>(
      typeof resp.code === "number" ? resp.code : 0,
      typeof resp.message === "string" ? resp.message : "",
      (resp.data ?? null) as T
    );
  }

  async batch(
    requests: Array<Record<string, unknown>>,
    options: AsyncCallOptions = {}
  ): Promise<unknown[]> {
    const isAsync = Boolean(options.async);
    const waitResult = options.waitResult ?? true;
    const payload: Record<string, unknown> = { batch: requests };
    if (isAsync) payload.async = true;
    const resp = await this.#request(payload, {
      waitAsyncResult: isAsync && waitResult,
      onAccepted: options.onAccepted,
    });
    return Array.isArray(resp.data) ? resp.data : [];
  }

  #request(
    payload: Record<string, unknown>,
    opts: { waitAsyncResult?: boolean; onAccepted?: () => void } = {}
  ): Promise<Record<string, unknown>> {
    return new Promise((resolve, reject) => {
      if (!this.#sock || !this.#connected) {
        reject(new Error("Not connected"));
        return;
      }
      const id = this.#nextId++;
      const timeoutMs = this.#timeoutMs();
      const timer = setTimeout(() => {
        this.#pending.delete(id);
        const err = new Error(`Request timeout (${timeoutMs}ms)`);
        this.#runtimeNode().update("last_error", err.message);
        reject(err);
      }, timeoutMs);
      this.#pending.set(id, {
        resolve,
        reject,
        timer,
        waitAsyncResult: Boolean(opts.waitAsyncResult),
        onAccepted: opts.onAccepted,
      });
      this.#send({ ...payload, id });
    });
  }

  #send(payload: Record<string, unknown>): void {
    if (!this.#sock || !this.#connected) return;
    const text = JSON.stringify(payload);
    this.stats.bytesSent += text.length;
    this.#runtimeNode().set("bytes_sent", this.stats.bytesSent);
    this.#sock.send(text);
  }

  #handleIncoming(msg: Record<string, unknown>): void {
    if ("code" in msg && "id" in msg && !("cmd" in msg) && !("op" in msg)) {
      const id = msg.id as number;
      const pending = this.#pending.get(id);
      if (pending) {
        if (msg.accepted === true) {
          pending.onAccepted?.();
          if (pending.waitAsyncResult) return;
        }
        clearTimeout(pending.timer);
        this.#pending.delete(id);
        pending.resolve(msg);
      }
      return;
    }

    if (msg.event === "data.changed" && "data" in msg) {
      this.stats.eventsReceived += 1;
      this.#runtimeNode().set("events_received", this.stats.eventsReceived);
      const p = normPath(String(msg.path ?? ""));
      const sub = this.#subscriptions.get(p);
      if (sub?.once) this.#subscriptions.delete(p);
      this.#applyIncomingData(p, msg.data, sub?.depth ?? -1);
    }
  }

  #rejectAllPending(err: Error): void {
    for (const [, p] of this.#pending) {
      clearTimeout(p.timer);
      p.reject(err);
    }
    this.#pending.clear();
  }
}

export const VeLink = NodeClient;
export type VeLink = NodeClient;

const activeClients = new Map<string, NodeClient>();

export function connect(url: string, options: ConnectOptions = {}): Promise<NodeClient> {
  return mount("", url, options);
}

export async function mount(
  mountPath: string,
  url: string,
  options: ConnectOptions = {}
): Promise<NodeClient> {
  const norm = normPath(mountPath);
  const existing = activeClients.get(norm);
  if (existing) existing.close();
  const client = new NodeClient(url, norm, options);
  activeClients.set(norm, client);
  return client.connect();
}

export function unmount(mountPath: string = ""): void {
  const norm = normPath(mountPath);
  const client = activeClients.get(norm);
  if (client) {
    client.close();
    activeClients.delete(norm);
  }
}
