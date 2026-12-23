"""Framework-agnostic VE Sync engine (Data delta bubbling + bidirectional Command RPC).

Zero web-framework dependencies: transport adapters (FastAPI, Starlette, aiohttp,
websockets, etc.) only implement the tiny PeerConnection protocol.
"""

from __future__ import annotations

import asyncio
from typing import Any, Awaitable, Callable, Dict, List, Optional, Protocol, Set

from .command import CommandRegistry, Result, command as global_command
from .data import (
    COPY_DEFAULT,
    COPY_STRICT,
    COPY_UPDATE,
    DATA_ACTIVATED,
    DATA_ADDED,
    DATA_CHANGED,
    DATA_REMOVED,
    Data,
    DataEvent,
    _add_batch_flush_hook,
    _current_batch_depth,
    batch,
    data as global_data,
    split_path,
)


class PeerConnection(Protocol):
    peer_id: str

    async def send_json(self, payload: Dict[str, Any]) -> None: ...


def _norm_path(path: str) -> str:
    return "/".join(split_path(path))


def _is_under(path: str, sub: str) -> bool:
    if not sub:
        return True
    return path == sub or path.startswith(sub + "/")


def _is_local_ve_system_path(path: str) -> bool:
    return path == "ve" or path.startswith("ve/")


def _encode_wire_tree(
    node: Data,
    depth: int = -1,
    auto_ignore: bool = False,
    skip_top_ve: bool = False,
) -> List[Any]:
    nm = node.name()
    val = node.get()
    if depth != 0 and not node.empty():
        next_depth = -1 if depth < 0 else depth - 1
        ch = [
            _encode_wire_tree(c, next_depth, auto_ignore, False)
            for c in node
            if not (auto_ignore and c.name().startswith("_"))
            and not (skip_top_ve and c.name() == "ve")
        ]
        if ch:
            return [nm, val, ch]
    if val is None:
        return [nm]
    return [nm, val]


def _decode_wire_tree(wire: Any) -> Data:
    if isinstance(wire, list):
        name = str(wire[0]) if len(wire) > 0 else ""
        val = wire[1] if len(wire) > 1 else None
        node = Data(name, val)
        if len(wire) > 2 and wire[2]:
            for ch_wire in wire[2]:
                node.insert(_decode_wire_tree(ch_wire))
        return node
    node = Data(wire.get("n", ""), wire.get("v", None))
    raw_c = wire.get("c")
    if raw_c:
        for ch_wire in raw_c:
            node.insert(_decode_wire_tree(ch_wire))
    return node


def _event_to_delta(ev: DataEvent) -> Optional[Dict[str, Any]]:
    if ev.signal == DATA_CHANGED:
        return {"op": "set", "path": ev.path, "value": ev.value}
    if ev.signal == DATA_ADDED:
        child = ev.value
        wire = _encode_wire_tree(child) if isinstance(child, Data) else None
        return {
            "op": "add",
            "path": ev.path,
            "key": ev.key,
            "index": ev.index,
            "wire": wire,
        }
    if ev.signal == DATA_REMOVED:
        if ev.op == "clear":
            return {"op": "clear", "path": ev.path}
        return {"op": "remove", "path": ev.path, "key": ev.key, "index": ev.index}
    return None


def _apply_delta(root: Data, delta: Dict[str, Any], origin: Optional[str] = None) -> None:
    """Apply a single delta op onto root with echo-suppression origin."""
    op = delta.get("op")
    path = _norm_path(delta.get("path", ""))
    with batch(origin=origin):
        if op == "set":
            node = root if not path else root.at(path)
            node.update(delta.get("value"))
        elif op == "add":
            parent = root if not path else root.at(path)
            wire = delta.get("wire")
            key = delta.get("key", "")
            idx = delta.get("index", -1)
            if wire is not None:
                incoming = _decode_wire_tree(wire)
                existing = parent.find(key) if key else None
                if existing is not None:
                    existing.copy(incoming, COPY_STRICT | COPY_UPDATE)
                else:
                    parent.insert(incoming, idx if isinstance(idx, int) else -1)
            elif key:
                parent.at(key)
        elif op == "remove":
            parent = root if not path else root.find(path)
            if parent is None:
                return
            key = delta.get("key", "")
            target = parent.find(key) if key else parent.child(delta.get("index", -1))
            if target is not None:
                parent.take(target)
        elif op == "clear":
            node = root if not path else root.find(path)
            if node is not None:
                node.clear()


class _PeerSession:
    def __init__(self, conn: PeerConnection) -> None:
        self.conn = conn
        self.subscriptions: Dict[str, Dict[str, Any]] = {}  # norm_path -> {depth, delta, once}
        self.pending_rpc: Dict[int, asyncio.Future[Result]] = {}
        self.next_rpc_id: int = 1
        self.queued_deltas: List[Dict[str, Any]] = []


class SyncHub:
    """Server-side VE hub coordinating Data sync, bubbling deltas, and bidirectional Command RPC."""

    def __init__(
        self,
        root_getter: Callable[[], Data] = global_data.root,
        registry: CommandRegistry = global_command,
    ) -> None:
        self._root_getter = root_getter
        self._cmd = registry
        self._peers: Dict[str, _PeerSession] = {}
        self._loop: Optional[asyncio.AbstractEventLoop] = None
        self._watched_root: Optional[Data] = None
        self._unsub_bubble: Optional[Callable[[], None]] = None
        self._unsub_cmd: Optional[Callable[[], None]] = None
        self._unsub_flush: Optional[Callable[[], None]] = None
        self._flush_scheduled: bool = False
        self._ensure_hooks()

    def _ensure_hooks(self) -> None:
        root = self._root_getter()
        if self._watched_root is not root:
            if self._unsub_bubble:
                self._unsub_bubble()
            self._watched_root = root
            self._unsub_bubble = root.on_activated(self._on_root_activated)
        if self._unsub_cmd is None:
            self._unsub_cmd = self._cmd.on_change(self._on_cmd_change)
        if self._unsub_flush is None:
            self._unsub_flush = _add_batch_flush_hook(self._flush_all_deltas)

    def _enable_subscription_watch(self, path: str, depth: int = -1) -> None:
        root = self._root_getter()
        target = root if not path else root.find(path)
        if target is None:
            root.watch(True)
            return
        # Enable single-node watch along ancestor chain up to root so target bubbles to root
        anc = target.parent()
        while anc is not None:
            anc.watch(True)
            anc = anc.parent()
        # Watch only the subscribed subtree up to `depth` (skipping local `ve/` system tree on root)
        target.watch(True)
        if depth != 0:
            nxt = -1 if depth < 0 else depth - 1
            for ch in target:
                if not path and ch.name() == "ve":
                    continue
                ch.watch_all(True, nxt)

    # --- peer lifecycle ---

    async def on_connect(self, conn: PeerConnection) -> None:
        self._ensure_hooks()
        self._loop = asyncio.get_running_loop()
        session = _PeerSession(conn)
        self._peers[conn.peer_id] = session
        self._root_getter().at("ve/server/data/ws/runtime").update("peers", len(self._peers))
        await self._safe_send(
            conn,
            {"event": "cmd.sync", "commands": self._cmd._list_meta(local_only=True)},
        )

    def on_disconnect(self, peer_id: str) -> None:
        session = self._peers.pop(peer_id, None)
        if session is not None:
            for fut in session.pending_rpc.values():
                if not fut.done():
                    fut.set_result(Result.fail("peer disconnected"))
            session.pending_rpc.clear()
        self._root_getter().at("ve/server/data/ws/runtime").update("peers", len(self._peers))
        self._cmd._clear_remote_origin(f"peer:{peer_id}")

    # --- bubbling -> delta broadcast ---

    def _on_root_activated(self, ev: DataEvent) -> None:
        if not self._peers:
            return
        if _is_local_ve_system_path(ev.path):
            return
        # Propagate watch onto dynamically added subtrees inside active subscription bounds
        if ev.signal == DATA_ADDED:
            root = self._root_getter()
            for session in self._peers.values():
                for sub_path, sub_cfg in session.subscriptions.items():
                    if _is_under(ev.path, sub_path):
                        sub_depth = sub_cfg.get("depth", -1)
                        if sub_depth < 0:
                            for ch in ev.source:
                                if not sub_path and ev.source is root and ch.name() == "ve":
                                    continue
                                if not ch.is_watching():
                                    ch.watch_all(True)
                        else:
                            rel = ev.path[len(sub_path) :].strip("/") if sub_path else ev.path
                            cur_depth = len(split_path(rel)) + 1
                            if cur_depth <= sub_depth:
                                rem = sub_depth - cur_depth
                                for ch in ev.source:
                                    if not sub_path and ev.source is root and ch.name() == "ve":
                                        continue
                                    ch.watch_all(True, rem)
        delta = _event_to_delta(ev)
        if delta is None:
            return
        for peer_id, session in list(self._peers.items()):
            if ev.origin == peer_id:
                continue
            if not session.subscriptions:
                continue
            matched = False
            for sub_path in list(session.subscriptions.keys()):
                if _is_under(ev.path, sub_path):
                    matched = True
                    break
            if not matched:
                continue
            session.queued_deltas.append(delta)

        if _current_batch_depth() == 0:
            self._schedule_flush()

    def _schedule_flush(self) -> None:
        if self._flush_scheduled or self._loop is None:
            return
        self._flush_scheduled = True
        self._loop.call_soon_threadsafe(self._flush_all_deltas)

    def _flush_all_deltas(self) -> None:
        self._flush_scheduled = False
        if self._loop is None:
            return
        for session in list(self._peers.values()):
            if not session.queued_deltas:
                continue
            ops = session.queued_deltas
            session.queued_deltas = []
            payload: Dict[str, Any] = (
                {"event": "data.delta", **ops[0]}
                if len(ops) == 1
                else {"event": "data.batch", "ops": ops}
            )
            self._loop.create_task(self._safe_send(session.conn, payload))

    # --- command CRUD broadcast ---

    def _on_cmd_change(self, op: str, name: str, meta: Optional[Dict[str, Any]]) -> None:
        if self._loop is None or not self._peers:
            return
        if meta is not None and meta.get("origin", "local") != "local":
            return
        if op == "unreg":
            payload: Dict[str, Any] = {"event": "cmd.unreg", "name": name}
        else:
            payload = {"event": f"cmd.{op}", "command": meta}
        for session in list(self._peers.values()):
            self._loop.create_task(self._safe_send(session.conn, payload))

    async def _safe_send(self, conn: PeerConnection, payload: Dict[str, Any]) -> None:
        try:
            await conn.send_json(payload)
        except Exception:
            pass

    # --- server -> client reverse RPC ---

    async def _call_peer_cmd(self, peer_id: str, key: str, params: Dict[str, Any]) -> Result:
        session = self._peers.get(peer_id)
        if session is None:
            return Result.fail(f"peer offline: {peer_id}")
        req_id = session.next_rpc_id
        session.next_rpc_id += 1
        loop = asyncio.get_running_loop()
        fut: asyncio.Future[Result] = loop.create_future()
        session.pending_rpc[req_id] = fut
        await self._safe_send(session.conn, {"cmd": key, "id": req_id, "params": params})
        try:
            return await asyncio.wait_for(fut, timeout=30.0)
        except asyncio.TimeoutError:
            session.pending_rpc.pop(req_id, None)
            return Result.fail(f"remote command timeout: {key}")

    # --- incoming message handling ---

    async def handle_message(self, peer_id: Optional[str], msg: Dict[str, Any]) -> Optional[Dict[str, Any]]:
        """Process one VE envelope message (works for both WS and HTTP POST /ve)."""
        self._ensure_hooks()

        # 1. Reply to our server->client reverse RPC
        if "code" in msg and "id" in msg and "op" not in msg and "cmd" not in msg:
            if peer_id and peer_id in self._peers:
                fut = self._peers[peer_id].pending_rpc.pop(msg["id"], None)
                if fut is not None and not fut.done():
                    fut.set_result(
                        Result(
                            code=msg.get("code", 0),
                            message=msg.get("message", ""),
                            data=msg.get("data"),
                        )
                    )
            return None

        # 2. Client command announcement events (bidirectional Command CRUD!)
        if "event" in msg and peer_id:
            ev = msg["event"]
            origin = f"peer:{peer_id}"
            runner = lambda k, p, pid=peer_id: self._call_peer_cmd(pid, k, p)
            if ev == "cmd.sync":
                self._cmd._clear_remote_origin(origin)
                for meta in msg.get("commands", ()):
                    self._cmd._reg_remote(meta, origin, runner)
            elif ev in ("cmd.reg", "cmd.update"):
                meta = msg.get("command")
                if meta:
                    self._cmd._reg_remote(meta, origin, runner)
            elif ev == "cmd.unreg":
                self._cmd._unreg_remote(msg.get("name", ""), origin)
            elif ev == "data.delta":
                _apply_delta(self._root_getter(), msg, origin=peer_id)
            elif ev == "data.batch":
                with batch(origin=peer_id):
                    for op_item in msg.get("ops", ()):
                        _apply_delta(self._root_getter(), op_item, origin=peer_id)
            return None

        req_id = msg.get("id")

        # 3. Batch envelope
        if "batch" in msg:
            results = []
            for sub in msg["batch"]:
                res = await self.handle_message(peer_id, sub)
                results.append(res)
            reply: Dict[str, Any] = {"code": 0, "data": results}
            if req_id is not None:
                reply["id"] = req_id
            return reply

        # 4. Command invocation {cmd, params}
        if "cmd" in msg:
            cmd_name = msg["cmd"]
            params = msg.get("params") or {}
            result = await self._cmd.run(cmd_name, params)
            reply = result.to_dict()
            if req_id is not None:
                reply["id"] = req_id
            return reply

        # 5. Built-in Data protocol ops {op, params}
        op = msg.get("op")
        params = msg.get("params") or {}
        reply = self._handle_op(peer_id, op, params)
        if req_id is not None:
            reply["id"] = req_id
        return reply

    def _handle_op(self, peer_id: Optional[str], op: Optional[str], params: Dict[str, Any]) -> Dict[str, Any]:
        root = self._root_getter()
        path = _norm_path(params.get("path", ""))

        if op == "get":
            node = root if not path else root.find(path)
            if node is None:
                return {"code": -3, "message": f"not found: {path}"}
            return {"code": 0, "data": {"value": node.get()}}

        if op == "set":
            with batch(origin=peer_id):
                node = root if not path else root.at(path)
                node.set(params.get("value"))
            return {"code": 0, "data": {"path": path}}

        if op == "export":
            node = root if not path else root.find(path)
            if node is None:
                return {"code": -3, "message": f"not found: {path}"}
            depth = params.get("depth", -1)
            wire = bool(params.get("wire", False))
            if wire:
                return {"code": 0, "data": {"wire": _encode_wire_tree(node, depth, auto_ignore=True)}}
            return {"code": 0, "data": {"tree": node.to_native(depth, auto_ignore=True)}}

        if op == "import":
            flags = params.get("flags", int(COPY_DEFAULT))
            with batch(origin=peer_id):
                node = root if not path else root.at(path)
                if "wire" in params:
                    node.copy(_decode_wire_tree(params["wire"]), flags)
                else:
                    node.from_native(params.get("tree"), flags)
            return {"code": 0, "data": {"path": path}}

        if op == "meta":
            node = root if not path else root.find(path)
            if node is None:
                return {"code": -3, "message": f"not found: {path}"}
            v = node.get()
            tname = (
                "Null" if v is None
                else "Bool" if type(v) is bool
                else "Int" if isinstance(v, int)
                else "Double" if isinstance(v, float)
                else "String" if isinstance(v, str)
                else "Bin" if isinstance(v, (bytes, bytearray))
                else "List" if isinstance(v, list)
                else "Dict" if isinstance(v, dict)
                else "Custom"
            )
            return {"code": 0, "data": {"type": tname, "count": node.count()}}

        if op == "children":
            node = root if not path else root.find(path)
            if node is None:
                return {"code": -3, "message": f"not found: {path}"}
            offset = params.get("offset", 0)
            limit = params.get("limit", -1)
            inc_val = bool(params.get("value", False))
            inc_meta = bool(params.get("meta", False))
            items = []
            for k, ch in node.child_entries(offset, limit):
                item: Dict[str, Any] = {"key": k}
                if inc_val:
                    item["value"] = ch.get()
                if inc_meta:
                    item["count"] = ch.count()
                items.append(item)
            return {"code": 0, "data": {"children": items}}

        if op == "erase":
            if not path:
                root.clear()
                return {"code": 0, "data": {"path": ""}}
            with batch(origin=peer_id):
                ok = root.erase(path)
            if not ok:
                return {"code": -3, "message": f"not found: {path}"}
            return {"code": 0, "data": {"path": path}}

        if op == "trigger":
            node = root if not path else root.find(path)
            if node is None:
                return {"code": -3, "message": f"not found: {path}"}
            node.set(node.get())
            return {"code": 0, "data": {"path": path}}

        if op == "subscribe":
            if peer_id is None or peer_id not in self._peers:
                return {"code": -4, "message": "subscribe requires a push-capable session"}
            session = self._peers[peer_id]
            depth = params.get("depth", -1)
            immediate = bool(params.get("immediate", True))
            session.subscriptions[path] = {"depth": depth, "delta": bool(params.get("delta", True))}
            self._enable_subscription_watch(path, depth)
            data_out: Dict[str, Any] = {"path": path}
            if immediate:
                node = root if not path else root.find(path)
                if node is not None:
                    data_out["wire"] = _encode_wire_tree(
                        node,
                        depth,
                        auto_ignore=True,
                        skip_top_ve=(not path),
                    )
            return {"code": 0, "data": data_out}

        if op == "search":
            pattern = params.get("pattern", "")
            sub_root_path = _norm_path(params.get("root", path))
            start_node = root if not sub_root_path else root.find(sub_root_path)
            if start_node is None:
                return {"code": -3, "message": f"not found: {sub_root_path}"}
            try:
                matches = start_node.search(
                    str(pattern),
                    mode=str(params.get("mode", "contains")),
                    target=str(params.get("target", "key")),
                    case_sensitive=bool(params.get("case_sensitive", False)),
                    top=int(params.get("top", 100)),
                )
            except ValueError as exc:
                return {"code": -2, "message": str(exc)}
            return {"code": 0, "data": {"matches": matches, "count": len(matches)}}

        if op == "unsubscribe":
            if peer_id and peer_id in self._peers:
                self._peers[peer_id].subscriptions.pop(path, None)
            return {"code": 0, "data": {"path": path}}

        if op == "commands":
            cmds = [
                {"name": m["name"], "help": m.get("description", "")}
                for m in self._cmd._list_meta()
            ]
            return {"code": 0, "data": {"commands": cmds}}

        if op == "describe":
            name = params.get("name", "")
            meta = self._cmd.describe(name)
            if meta is None:
                return {"code": -3, "message": f"command not found: {name}"}
            return {"code": 0, "data": meta}

        return {"code": -2, "message": f"unknown op: {op}"}


default_hub = SyncHub()
