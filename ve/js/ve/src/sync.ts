/**
 * Swappable transport-agnostic VE Sync client for Browser & Node.js.
 *
 * Aligned with C++ `ve/client/...` Data-tree configuration & runtime observability:
 *   - Client parameters live at `ve/client/data/ws/<linkKey>/config/{url,mount_path,subscribe_root,subscribe_paths,reconnect,reconnect_ms,timeout_ms}`.
 *   - Pre-setting `d("ve/client/data/ws/root/config/timeout_ms")` before `connect()` configures defaults,
 *     and mutating `config/{reconnect,reconnect_ms,timeout_ms}` at runtime takes effect immediately!
 *   - Live telemetry & state live at `ve/client/data/ws/<linkKey>/runtime/{connected,last_error,bytes_sent,bytes_received,messages_received,delta_ops_received}`.
 */

import {
  type CommandMeta,
  CommandRegistry,
  Result,
  _clearRemoteOrigin,
  _listCommandMeta,
  _regRemoteCommand,
  _unregRemoteCommand,
  command as globalCommand,
} from "./command.js";
import {
  COPY_DEFAULT,
  COPY_REMOVE,
  COPY_STRICT,
  COPY_UPDATE,
  DATA_ADDED,
  DATA_CHANGED,
  DATA_REMOVED,
  Data,
  type DataEvent,
  type Unsub,
  _addBatchFlushHook,
  _currentBatchDepth,
  batch,
  data as globalData,
  splitPath,
} from "./data.js";

type WireTuple =
  | [name: string]
  | [name: string, value: unknown]
  | [name: string, value: unknown, children: WireTuple[]];

type WirePayload = WireTuple | { n?: string; v?: unknown; c?: WirePayload[] };

interface DeltaOp {
  op: "set" | "add" | "remove" | "clear";
  path: string;
  value?: unknown;
  key?: string;
  index?: number;
  wire?: WirePayload | null;
}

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
      ws.addEventListener("error", (ev) => fn(ev));
    },
  };
}

function normPath(path: string): string {
  return splitPath(path).join("/");
}

function isLocalVeSystemPath(path: string): boolean {
  return path === "ve" || path.startsWith("ve/");
}

function encodeWireTree(node: Data, depth: number = -1, autoIgnore: boolean = false): WireTuple {
  const nm = node.name();
  const val = node.get();
  if (depth !== 0 && !node.empty()) {
    const nextDepth = depth < 0 ? -1 : depth - 1;
    const ch: WireTuple[] = [];
    for (const c of node) {
      if (autoIgnore && c.name().startsWith("_")) continue;
      ch.push(encodeWireTree(c, nextDepth, autoIgnore));
    }
    if (ch.length > 0) return [nm, val, ch];
  }
  if (val === null) return [nm];
  return [nm, val];
}

function decodeWireTree(wire: WirePayload): Data {
  if (Array.isArray(wire)) {
    const name = wire.length > 0 ? String(wire[0] ?? "") : "";
    const val = wire.length > 1 ? wire[1] : null;
    const node = new Data(name, val);
    if (wire.length > 2 && Array.isArray(wire[2])) {
      for (let i = 0; i < wire[2].length; i++) {
        node.insert(decodeWireTree(wire[2][i]));
      }
    }
    return node;
  }
  const node = new Data(wire.n ?? "", wire.v === undefined ? null : wire.v);
  if (wire.c && wire.c.length > 0) {
    for (let i = 0; i < wire.c.length; i++) {
      node.insert(decodeWireTree(wire.c[i]));
    }
  }
  return node;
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

function eventToDelta(ev: DataEvent): DeltaOp | null {
  if (ev.signal === DATA_CHANGED) {
    return { op: "set", path: ev.path, value: ev.value };
  }
  if (ev.signal === DATA_ADDED) {
    const child = ev.value instanceof Data ? ev.value : null;
    return {
      op: "add",
      path: ev.path,
      key: ev.key,
      index: ev.index,
      wire: child ? encodeWireTree(child) : null,
    };
  }
  if (ev.signal === DATA_REMOVED) {
    if (ev.op === "clear") return { op: "clear", path: ev.path };
    return { op: "remove", path: ev.path, key: ev.key, index: ev.index };
  }
  return null;
}

function applyDelta(root: Data, delta: DeltaOp, origin?: string): void {
  const p = normPath(delta.path ?? "");
  batch(() => {
    if (delta.op === "set") {
      const node = p ? root.at(p) : root;
      node.update(delta.value);
    } else if (delta.op === "add") {
      const parent = p ? root.at(p) : root;
      if (delta.wire) {
        const incoming = decodeWireTree(delta.wire);
        const existing = delta.key ? parent.find(delta.key) : null;
        if (existing) {
          existing.copy(incoming, COPY_STRICT | COPY_UPDATE);
        } else {
          parent.insert(incoming, typeof delta.index === "number" ? delta.index : -1);
        }
      } else if (delta.key) {
        parent.at(delta.key);
      }
    } else if (delta.op === "remove") {
      const parent = p ? root.find(p) : root;
      if (!parent) return;
      const target = delta.key
        ? parent.find(delta.key)
        : parent.child(typeof delta.index === "number" ? delta.index : -1);
      if (target) parent.take(target);
    } else if (delta.op === "clear") {
      const node = p ? root.find(p) : root;
      if (node) node.clear();
    }
  }, origin);
}

export interface ConnectOptions {
  subscribeRoot?: boolean;
  subscribePaths?: string[];
  reconnect?: boolean;
  reconnectMs?: number;
  timeoutMs?: number;
  socketFactory?: (url: string) => SocketAdapter;
  rootGetter?: () => Data;
  registry?: CommandRegistry;
}

export interface LinkStats {
  bytesReceived: number;
  bytesSent: number;
  messagesReceived: number;
  deltaOpsReceived: number;
}

export class VeLink {
  readonly url: string;
  readonly mountPath: string;
  readonly stats: LinkStats = {
    bytesReceived: 0,
    bytesSent: 0,
    messagesReceived: 0,
    deltaOpsReceived: 0,
  };

  #socketFactory?: (url: string) => SocketAdapter;
  #rootGetter: () => Data;
  #cmd: CommandRegistry;
  #linkPath: string;
  #origin: string;
  #sock: SocketAdapter | null = null;
  #connected = false;
  #closed = false;
  #nextId = 1;
  #pending = new Map<
    number,
    { resolve: (msg: Record<string, unknown>) => void; reject: (err: Error) => void; timer: ReturnType<typeof setTimeout> }
  >();
  #subscriptions = new Set<string>();
  #queuedOutbound: DeltaOp[] = [];
  #outboundScheduled = false;
  #unsubBubble: Unsub | null = null;
  #unsubCmd: Unsub | null = null;
  #unsubFlush: Unsub | null = null;
  #reconnectTimer: ReturnType<typeof setTimeout> | null = null;
  #stateListeners: Array<(connected: boolean) => void> = [];
  #onCmdSync: (() => void) | null = null;

  constructor(url: string, mountPath: string = "", options: ConnectOptions = {}) {
    this.mountPath = normPath(mountPath);
    this.#rootGetter = options.rootGetter ?? globalData.root;
    this.#cmd = options.registry ?? globalCommand;
    this.#socketFactory = options.socketFactory;
    const linkKey = this.mountPath || "root";
    this.#linkPath = `ve/client/data/ws/${linkKey}`;
    this.#origin = `link:${linkKey}:${Math.random().toString(36).slice(2, 8)}`;

    // Sync configuration with `ve/client/data/ws/<linkKey>/config` (pre-existing tree config acts as default!)
    const cfg = this.#configNode();
    const resolvedUrl = url || cfg.get<string>("url") || "";
    this.url = resolvedUrl;

    const preSubRoot = cfg.get("subscribe_root");
    const subscribeRoot =
      options.subscribeRoot ?? (typeof preSubRoot === "boolean" ? preSubRoot : true);

    const preSubPaths = cfg.find("subscribe_paths")?.toNative();
    const subscribePaths =
      options.subscribePaths ??
      (Array.isArray(preSubPaths) ? preSubPaths.map(String) : undefined);

    const preReconnect = cfg.get("reconnect");
    const reconnect = options.reconnect ?? (typeof preReconnect === "boolean" ? preReconnect : true);

    const preReconnectMs = cfg.get("reconnect_ms");
    const reconnectMs =
      options.reconnectMs ?? (typeof preReconnectMs === "number" ? preReconnectMs : 1000);

    const preTimeoutMs = cfg.get("timeout_ms");
    const timeoutMs =
      options.timeoutMs ?? (typeof preTimeoutMs === "number" ? preTimeoutMs : 15000);

    batch(() => {
      cfg.update("url", resolvedUrl);
      cfg.update("mount_path", this.mountPath);
      cfg.update("subscribe_root", subscribeRoot);
      if (subscribePaths) cfg.at("subscribe_paths").fromNative(subscribePaths, COPY_STRICT);
      cfg.update("reconnect", reconnect);
      cfg.update("reconnect_ms", reconnectMs);
      cfg.update("timeout_ms", timeoutMs);

      const rt = this.#runtimeNode();
      rt.update("connected", false);
      rt.update("last_error", "");
      rt.update("bytes_sent", 0);
      rt.update("bytes_received", 0);
      rt.update("messages_received", 0);
      rt.update("delta_ops_received", 0);
    });
  }

  #configNode(): Data {
    return this.#rootGetter().at(`${this.#linkPath}/config`);
  }

  #runtimeNode(): Data {
    return this.#rootGetter().at(`${this.#linkPath}/runtime`);
  }

  #timeoutMs(): number {
    const v = this.#configNode().get("timeout_ms");
    return typeof v === "number" && v > 0 ? v : 15000;
  }

  #reconnectEnabled(): boolean {
    const v = this.#configNode().get("reconnect");
    return typeof v === "boolean" ? v : true;
  }

  #reconnectMs(): number {
    const v = this.#configNode().get("reconnect_ms");
    return typeof v === "number" && v > 0 ? v : 1000;
  }

  #subscribeRootEnabled(): boolean {
    const v = this.#configNode().get("subscribe_root");
    return typeof v === "boolean" ? v : true;
  }

  #subscribePathsList(): string[] | undefined {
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

  connect(): Promise<this> {
    this.#closed = false;
    return new Promise((resolve, reject) => {
      let settled = false;
      let cmdSyncDone = false;
      const cmdSyncPromise = new Promise<void>((res) => {
        this.#onCmdSync = () => {
          cmdSyncDone = true;
          this.#onCmdSync = null;
          res();
        };
      });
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
        this.#attachLocalHooks();

        this.#send({ event: "cmd.sync", commands: _listCommandMeta(this.#cmd, true) });

        try {
          const subPaths = this.#subscribePathsList();
          if (subPaths && subPaths.length > 0) {
            for (const p of subPaths) {
              await this.subscribe(p);
            }
          } else if (this.#subscribeRootEnabled()) {
            await this.subscribe("");
          } else if (!cmdSyncDone) {
            await Promise.race([
              cmdSyncPromise,
              new Promise<void>((r) => setTimeout(r, 150)),
            ]);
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
          void this.#handleIncoming(msg);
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
    this.#detachLocalHooks();
    this.#rejectAllPending(new Error("Closed"));
    _clearRemoteOrigin(this.#cmd, this.#origin);
    this.#sock?.close();
    this.#sock = null;
    this.#connected = false;
    this.#runtimeNode().update("connected", false);
  }

  async subscribe(remotePath: string = "", depth: number = -1, immediate: boolean = true): Promise<void> {
    const p = normPath(remotePath);
    this.#subscriptions.add(p);
    const resp = await this.#request({
      op: "subscribe",
      params: { path: p, depth, immediate, delta: true },
    });
    const payload = resp.data as Record<string, unknown> | undefined;
    const isGlobalRoot = !this.mountPath && !p;
    if (payload && payload.wire) {
      batch(() => {
        const target = p ? this.#mountNode().at(p) : this.#mountNode();
        syncSnapshotPreservingLocalVe(target, decodeWireTree(payload.wire as WirePayload), isGlobalRoot);
        this.#watchSubtreePreserveVe(target, depth, isGlobalRoot);
      }, this.#origin);
    } else if (payload && payload.tree !== undefined) {
      batch(() => {
        const target = p ? this.#mountNode().at(p) : this.#mountNode();
        const tmp = new Data(target.name());
        tmp.fromNative(payload.tree);
        syncSnapshotPreservingLocalVe(target, tmp, isGlobalRoot);
        this.#watchSubtreePreserveVe(target, depth, isGlobalRoot);
      }, this.#origin);
    }
  }

  async batch(requests: Array<Record<string, unknown>>): Promise<unknown[]> {
    const resp = await this.#request({ batch: requests });
    return Array.isArray(resp.data) ? resp.data : [];
  }

  async unsubscribe(remotePath: string = ""): Promise<void> {
    const p = normPath(remotePath);
    this.#subscriptions.delete(p);
    if (this.#connected) {
      await this.#request({ op: "unsubscribe", params: { path: p } });
    }
  }

  async #callRemoteCmd(key: string, params: Record<string, unknown>): Promise<Result> {
    const resp = await this.#request({ cmd: key, params });
    return new Result(
      typeof resp.code === "number" ? resp.code : 0,
      typeof resp.message === "string" ? resp.message : "",
      resp.data ?? null
    );
  }

  #request(payload: Record<string, unknown>): Promise<Record<string, unknown>> {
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
      this.#pending.set(id, { resolve, reject, timer });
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

  #watchSubtreePreserveVe(target: Data, depth: number = -1, skipTopVe: boolean = false): void {
    target.watch(true);
    if (depth === 0) return;
    const next = depth < 0 ? -1 : depth - 1;
    for (const ch of target) {
      if (skipTopVe && ch.name() === "ve") continue;
      ch.watchAll(true, next);
    }
  }

  #attachLocalHooks(): void {
    this.#detachLocalHooks();
    const mountNode = this.#mountNode();
    this.#watchSubtreePreserveVe(mountNode, -1, !this.mountPath);
    this.#unsubBubble = mountNode.onActivated((ev) => {
      if (ev.signal === DATA_ADDED && !isLocalVeSystemPath(ev.path)) {
        for (const ch of ev.source) {
          if (!this.mountPath && ev.source === mountNode && ch.name() === "ve") continue;
          if (!ch.isWatching()) ch.watchAll(true);
        }
      }
      this.#onLocalMutation(ev);
    });
    this.#unsubCmd = this.#cmd.onChange((op, name, meta) => this.#onLocalCmdChange(op, name, meta));
    this.#unsubFlush = _addBatchFlushHook(() => this.#flushOutbound());
  }

  #detachLocalHooks(): void {
    this.#unsubBubble?.();
    this.#unsubBubble = null;
    this.#unsubCmd?.();
    this.#unsubCmd = null;
    this.#unsubFlush?.();
    this.#unsubFlush = null;
  }

  #onLocalMutation(ev: DataEvent): void {
    if (!this.#connected || ev.origin === this.#origin) return;
    if (isLocalVeSystemPath(ev.path)) return;
    const delta = eventToDelta(ev);
    if (!delta) return;
    if (this.mountPath) {
      if (delta.path === this.mountPath) delta.path = "";
      else if (delta.path.startsWith(this.mountPath + "/")) {
        delta.path = delta.path.slice(this.mountPath.length + 1);
      }
    }
    this.#queuedOutbound.push(delta);
    if (_currentBatchDepth() === 0 && !this.#outboundScheduled) {
      this.#outboundScheduled = true;
      queueMicrotask(() => this.#flushOutbound());
    }
  }

  #flushOutbound(): void {
    this.#outboundScheduled = false;
    if (!this.#connected || this.#queuedOutbound.length === 0) return;
    const ops = this.#queuedOutbound;
    this.#queuedOutbound = [];
    if (ops.length === 1) {
      this.#send({ event: "data.delta", ...ops[0] });
    } else {
      this.#send({ event: "data.batch", ops });
    }
  }

  #onLocalCmdChange(op: "reg" | "update" | "unreg", name: string, meta?: CommandMeta): void {
    if (!this.#connected) return;
    if (meta && meta.origin !== "local") return;
    if (op === "unreg") {
      this.#send({ event: "cmd.unreg", name });
    } else if (meta) {
      this.#send({ event: `cmd.${op}`, command: meta });
    }
  }

  async #handleIncoming(msg: Record<string, unknown>): Promise<void> {
    if ("code" in msg && "id" in msg && !("cmd" in msg) && !("op" in msg)) {
      const id = msg.id as number;
      const pending = this.#pending.get(id);
      if (pending) {
        clearTimeout(pending.timer);
        this.#pending.delete(id);
        pending.resolve(msg);
      }
      return;
    }

    if ("cmd" in msg) {
      const res = await this.#cmd.run(
        String(msg.cmd),
        (msg.params as Record<string, unknown>) ?? {}
      );
      const reply: Record<string, unknown> = res.toJSON();
      if ("id" in msg) reply.id = msg.id;
      this.#send(reply);
      return;
    }

    const ev = msg.event;
    if (ev === "data.delta") {
      this.stats.deltaOpsReceived += 1;
      this.#runtimeNode().set("delta_ops_received", this.stats.deltaOpsReceived);
      applyDelta(this.#mountNode(), msg as unknown as DeltaOp, this.#origin);
    } else if (ev === "data.batch") {
      const ops = (msg.ops as DeltaOp[]) ?? [];
      this.stats.deltaOpsReceived += ops.length;
      this.#runtimeNode().set("delta_ops_received", this.stats.deltaOpsReceived);
      batch(() => {
        for (const opItem of ops) applyDelta(this.#mountNode(), opItem, this.#origin);
      }, this.#origin);
    } else if ((ev === "data.changed" || ev === "node.changed") && "data" in msg) {
      const p = normPath(String(msg.path ?? ""));
      const isGlobalRoot = !this.mountPath && !p;
      batch(() => {
        const target = p ? this.#mountNode().at(p) : this.#mountNode();
        const tmp = new Data(target.name());
        tmp.fromNative(msg.data);
        syncSnapshotPreservingLocalVe(target, tmp, isGlobalRoot);
      }, this.#origin);
    } else if (ev === "cmd.sync") {
      _clearRemoteOrigin(this.#cmd, this.#origin);
      const list = (msg.commands as CommandMeta[]) ?? [];
      for (const meta of list) {
        _regRemoteCommand(this.#cmd, meta, this.#origin, (k, p) => this.#callRemoteCmd(k, p));
      }
      this.#onCmdSync?.();
    } else if (ev === "cmd.reg" || ev === "cmd.update") {
      const meta = msg.command as CommandMeta | undefined;
      if (meta) {
        _regRemoteCommand(this.#cmd, meta, this.#origin, (k, p) => this.#callRemoteCmd(k, p));
      }
    } else if (ev === "cmd.unreg") {
      _unregRemoteCommand(this.#cmd, String(msg.name ?? ""), this.#origin);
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

const activeLinks = new Map<string, VeLink>();

export function connect(url: string, options: ConnectOptions = {}): Promise<VeLink> {
  return mount("", url, options);
}

export async function mount(
  mountPath: string,
  url: string,
  options: ConnectOptions = {}
): Promise<VeLink> {
  const norm = normPath(mountPath);
  const existing = activeLinks.get(norm);
  if (existing) existing.close();
  const link = new VeLink(url, norm, options);
  activeLinks.set(norm, link);
  return link.connect();
}

export function unmount(mountPath: string = ""): void {
  const norm = normPath(mountPath);
  const link = activeLinks.get(norm);
  if (link) {
    link.close();
    activeLinks.delete(norm);
  }
}
