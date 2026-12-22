/**
 * Swappable transport-agnostic VE Sync client for Browser & Node.js.
 * Uses standard WebSocket by default (zero third-party dependencies).
 */

import { type CommandMeta, CommandRegistry, Result, command as globalCommand } from "./command.js";
import {
  COPY_STRICT,
  COPY_UPDATE,
  DATA_ADDED,
  DATA_CHANGED,
  DATA_REMOVED,
  Data,
  type DataEvent,
  type Unsub,
  type WireNode,
  addBatchFlushHook,
  batch,
  currentBatchDepth,
  data as globalData,
  splitPath,
} from "./data.js";

export interface DeltaOp {
  op: "set" | "add" | "remove" | "clear";
  path: string;
  value?: unknown;
  key?: string;
  index?: number;
  wire?: WireNode | null;
}

export interface SocketAdapter {
  send(text: string): void;
  close(): void;
  onOpen(fn: () => void): void;
  onMessage(fn: (text: string) => void): void;
  onClose(fn: () => void): void;
  onError(fn: (err: unknown) => void): void;
}

export function createWebSocketAdapter(url: string): SocketAdapter {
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
      wire: child ? child.toWireTree() : null,
    };
  }
  if (ev.signal === DATA_REMOVED) {
    if (ev.op === "clear") return { op: "clear", path: ev.path };
    return { op: "remove", path: ev.path, key: ev.key, index: ev.index };
  }
  return null;
}

export function applyDelta(root: Data, delta: DeltaOp, origin?: string): void {
  const p = normPath(delta.path ?? "");
  batch(() => {
    if (delta.op === "set") {
      const node = p ? root.at(p) : root;
      node.update(delta.value);
    } else if (delta.op === "add") {
      const parent = p ? root.at(p) : root;
      if (delta.wire) {
        const incoming = Data.fromWireTree(delta.wire);
        const existing = delta.key ? parent.findKey(delta.key) : null;
        if (existing) {
          existing.copy(incoming, COPY_STRICT | COPY_UPDATE);
        } else {
          parent.insert(incoming, typeof delta.index === "number" ? delta.index : -1);
        }
      } else if (delta.key) {
        parent.atKey(delta.key);
      }
    } else if (delta.op === "remove") {
      const parent = p ? root.find(p) : root;
      if (!parent) return;
      const target = delta.key
        ? parent.findKey(delta.key)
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

  private _opts: Required<Pick<ConnectOptions, "subscribeRoot" | "reconnect" | "reconnectMs" | "timeoutMs">> &
    Pick<ConnectOptions, "subscribePaths" | "socketFactory">;
  private _rootGetter: () => Data;
  private _cmd: CommandRegistry;
  private _origin: string;
  private _sock: SocketAdapter | null = null;
  private _connected = false;
  private _closed = false;
  private _nextId = 1;
  private _pending = new Map<
    number,
    { resolve: (msg: Record<string, unknown>) => void; reject: (err: Error) => void; timer: ReturnType<typeof setTimeout> }
  >();
  private _subscriptions = new Set<string>();
  private _queuedOutbound: DeltaOp[] = [];
  private _outboundScheduled = false;
  private _unsubBubble: Unsub | null = null;
  private _unsubCmd: Unsub | null = null;
  private _unsubFlush: Unsub | null = null;
  private _reconnectTimer: ReturnType<typeof setTimeout> | null = null;
  private _stateListeners: Array<(connected: boolean) => void> = [];
  private _onCmdSync: (() => void) | null = null;

  constructor(url: string, mountPath: string = "", options: ConnectOptions = {}) {
    this.url = url;
    this.mountPath = normPath(mountPath);
    this._opts = {
      subscribeRoot: options.subscribeRoot ?? true,
      subscribePaths: options.subscribePaths,
      reconnect: options.reconnect ?? true,
      reconnectMs: options.reconnectMs ?? 1000,
      timeoutMs: options.timeoutMs ?? 15000,
      socketFactory: options.socketFactory,
    };
    this._rootGetter = options.rootGetter ?? globalData.root;
    this._cmd = options.registry ?? globalCommand;
    this._origin = `link:${this.mountPath || "root"}:${Math.random().toString(36).slice(2, 8)}`;
  }

  get connected(): boolean {
    return this._connected;
  }

  onStateChange(fn: (connected: boolean) => void): Unsub {
    this._stateListeners.push(fn);
    return () => {
      const idx = this._stateListeners.indexOf(fn);
      if (idx >= 0) this._stateListeners.splice(idx, 1);
    };
  }

  private _mountNode(): Data {
    const root = this._rootGetter();
    return this.mountPath ? root.at(this.mountPath) : root;
  }

  connect(): Promise<this> {
    this._closed = false;
    return new Promise((resolve, reject) => {
      let settled = false;
      let cmdSyncDone = false;
      const cmdSyncPromise = new Promise<void>((res) => {
        this._onCmdSync = () => {
          cmdSyncDone = true;
          this._onCmdSync = null;
          res();
        };
      });
      const factory = this._opts.socketFactory ?? createWebSocketAdapter;
      const sock = factory(this.url);
      this._sock = sock;

      sock.onOpen(async () => {
        this._connected = true;
        for (const fn of [...this._stateListeners]) fn(true);
        this._attachLocalHooks();

        // Announce our local commands to server
        this._send({ event: "cmd.sync", commands: this._cmd.listMeta(true) });

        try {
          if (this._opts.subscribePaths && this._opts.subscribePaths.length > 0) {
            for (const p of this._opts.subscribePaths) {
              await this.subscribe(p);
            }
          } else if (this._opts.subscribeRoot) {
            await this.subscribe("");
          } else if (!cmdSyncDone) {
            // Wait briefly for server's initial cmd.sync (fallback for legacy servers)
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
          if (!settled) {
            settled = true;
            reject(err);
          }
        }
      });

      sock.onMessage((text) => {
        this.stats.bytesReceived += text.length;
        this.stats.messagesReceived += 1;
        try {
          const msg = JSON.parse(text) as Record<string, unknown>;
          void this._handleIncoming(msg);
        } catch {
          // ignore malformed frame
        }
      });

      sock.onError((err) => {
        if (!settled) {
          settled = true;
          reject(err instanceof Error ? err : new Error(String(err)));
        }
      });

      sock.onClose(() => {
        this._connected = false;
        for (const fn of [...this._stateListeners]) fn(false);
        this._rejectAllPending(new Error("Disconnected"));
        this._cmd.clearRemoteOrigin(this._origin);
        if (!this._closed && this._opts.reconnect) {
          this._reconnectTimer = setTimeout(() => {
            if (!this._closed) void this.connect().catch(() => {});
          }, this._opts.reconnectMs);
        }
      });
    });
  }

  close(): void {
    this._closed = true;
    if (this._reconnectTimer) {
      clearTimeout(this._reconnectTimer);
      this._reconnectTimer = null;
    }
    this._detachLocalHooks();
    this._rejectAllPending(new Error("Closed"));
    this._cmd.clearRemoteOrigin(this._origin);
    this._sock?.close();
    this._sock = null;
    this._connected = false;
  }

  async subscribe(remotePath: string = "", depth: number = -1, immediate: boolean = true): Promise<void> {
    const p = normPath(remotePath);
    this._subscriptions.add(p);
    const resp = await this.request({
      op: "subscribe",
      params: { path: p, depth, immediate, delta: true },
    });
    const payload = resp.data as Record<string, unknown> | undefined;
    if (payload && payload.wire) {
      batch(() => {
        const target = p ? this._mountNode().at(p) : this._mountNode();
        target.copy(Data.fromWireTree(payload.wire as WireNode), COPY_STRICT | COPY_UPDATE);
      }, this._origin);
    } else if (payload && payload.tree !== undefined) {
      batch(() => {
        const target = p ? this._mountNode().at(p) : this._mountNode();
        target.fromNative(payload.tree, COPY_STRICT | COPY_UPDATE);
      }, this._origin);
    }
  }

  async unsubscribe(remotePath: string = ""): Promise<void> {
    const p = normPath(remotePath);
    this._subscriptions.delete(p);
    if (this._connected) {
      await this.request({ op: "unsubscribe", params: { path: p } });
    }
  }

  async callRemoteCmd(key: string, params: Record<string, unknown>): Promise<Result> {
    const resp = await this.request({ cmd: key, params });
    return new Result(
      typeof resp.code === "number" ? resp.code : 0,
      typeof resp.message === "string" ? resp.message : "",
      resp.data ?? null
    );
  }

  request(payload: Record<string, unknown>): Promise<Record<string, unknown>> {
    return new Promise((resolve, reject) => {
      if (!this._sock || !this._connected) {
        reject(new Error("Not connected"));
        return;
      }
      const id = this._nextId++;
      const timer = setTimeout(() => {
        this._pending.delete(id);
        reject(new Error(`Request timeout (${this._opts.timeoutMs}ms)`));
      }, this._opts.timeoutMs);
      this._pending.set(id, { resolve, reject, timer });
      this._send({ ...payload, id });
    });
  }

  private _send(payload: Record<string, unknown>): void {
    if (!this._sock || !this._connected) return;
    const text = JSON.stringify(payload);
    this.stats.bytesSent += text.length;
    this._sock.send(text);
  }

  private _attachLocalHooks(): void {
    this._detachLocalHooks();
    const mountNode = this._mountNode();
    mountNode.watch(true);
    this._unsubBubble = mountNode.onActivated((ev) => this._onLocalMutation(ev));
    this._unsubCmd = this._cmd.onChange((op, name, meta) => this._onLocalCmdChange(op, name, meta));
    this._unsubFlush = addBatchFlushHook(() => this._flushOutbound());
  }

  private _detachLocalHooks(): void {
    this._unsubBubble?.();
    this._unsubBubble = null;
    this._unsubCmd?.();
    this._unsubCmd = null;
    this._unsubFlush?.();
    this._unsubFlush = null;
  }

  private _onLocalMutation(ev: DataEvent): void {
    if (!this._connected || ev.origin === this._origin) return;
    if (ev.path.startsWith("_ve/")) return;
    const delta = eventToDelta(ev);
    if (!delta) return;
    if (this.mountPath) {
      if (delta.path === this.mountPath) delta.path = "";
      else if (delta.path.startsWith(this.mountPath + "/")) {
        delta.path = delta.path.slice(this.mountPath.length + 1);
      }
    }
    this._queuedOutbound.push(delta);
    if (currentBatchDepth() === 0 && !this._outboundScheduled) {
      this._outboundScheduled = true;
      queueMicrotask(() => this._flushOutbound());
    }
  }

  private _flushOutbound(): void {
    this._outboundScheduled = false;
    if (!this._connected || this._queuedOutbound.length === 0) return;
    const ops = this._queuedOutbound;
    this._queuedOutbound = [];
    if (ops.length === 1) {
      this._send({ event: "data.delta", ...ops[0] });
    } else {
      this._send({ event: "data.batch", ops });
    }
  }

  private _onLocalCmdChange(op: "reg" | "update" | "unreg", name: string, meta?: CommandMeta): void {
    if (!this._connected) return;
    if (meta && meta.origin !== "local") return;
    if (op === "unreg") {
      this._send({ event: "cmd.unreg", name });
    } else if (meta) {
      this._send({ event: `cmd.${op}`, command: meta });
    }
  }

  private async _handleIncoming(msg: Record<string, unknown>): Promise<void> {
    // 1. Reply to our pending request
    if ("code" in msg && "id" in msg && !("cmd" in msg) && !("op" in msg)) {
      const id = msg.id as number;
      const pending = this._pending.get(id);
      if (pending) {
        clearTimeout(pending.timer);
        this._pending.delete(id);
        pending.resolve(msg);
      }
      return;
    }

    // 2. Reverse RPC from server -> execute our local command & reply
    if ("cmd" in msg) {
      const res = await this._cmd.run(
        String(msg.cmd),
        (msg.params as Record<string, unknown>) ?? {}
      );
      const reply: Record<string, unknown> = res.toJSON();
      if ("id" in msg) reply.id = msg.id;
      this._send(reply);
      return;
    }

    // 3. Push events
    const ev = msg.event;
    if (ev === "data.delta") {
      this.stats.deltaOpsReceived += 1;
      applyDelta(this._mountNode(), msg as unknown as DeltaOp, this._origin);
    } else if (ev === "data.batch") {
      const ops = (msg.ops as DeltaOp[]) ?? [];
      this.stats.deltaOpsReceived += ops.length;
      batch(() => {
        for (const opItem of ops) applyDelta(this._mountNode(), opItem, this._origin);
      }, this._origin);
    } else if ((ev === "data.changed" || ev === "node.changed") && "data" in msg) {
      // Compatibility with C++ VE snapshot pushes
      const p = normPath(String(msg.path ?? ""));
      batch(() => {
        const target = p ? this._mountNode().at(p) : this._mountNode();
        target.fromNative(msg.data, COPY_STRICT | COPY_UPDATE);
      }, this._origin);
    } else if (ev === "cmd.sync") {
      this._cmd.clearRemoteOrigin(this._origin);
      const list = (msg.commands as CommandMeta[]) ?? [];
      for (const meta of list) {
        this._cmd.regRemote(meta, this._origin, (k, p) => this.callRemoteCmd(k, p));
      }
      this._onCmdSync?.();
    } else if (ev === "cmd.reg" || ev === "cmd.update") {
      const meta = msg.command as CommandMeta | undefined;
      if (meta) {
        this._cmd.regRemote(meta, this._origin, (k, p) => this.callRemoteCmd(k, p));
      }
    } else if (ev === "cmd.unreg") {
      this._cmd.unregRemote(String(msg.name ?? ""), this._origin);
    }
  }

  private _rejectAllPending(err: Error): void {
    for (const [, p] of this._pending) {
      clearTimeout(p.timer);
      p.reject(err);
    }
    this._pending.clear();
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
