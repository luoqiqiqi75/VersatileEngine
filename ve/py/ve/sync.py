"""Framework-agnostic VE Envelope v2.1 engine (aligned with C++ ``ve/cpp/src/service/node_commands.cpp``).

Zero web-framework dependencies: transport adapters (FastAPI, Starlette, aiohttp,
websockets, etc.) only implement the tiny PeerConnection protocol.
"""

from __future__ import annotations

import asyncio
from typing import Any, Callable, Dict, List, Optional, Protocol

from .command import CommandRegistry, command as global_command
from .data import (
    COPY_INSERT,
    COPY_REMOVE,
    COPY_REPLACE,
    COPY_UPDATE,
    DATA_CHANGED,
    Data,
    DataEvent,
    data as global_data,
    split_path,
)
from .schema import schema


class PeerConnection(Protocol):
    peer_id: str

    async def send_json(self, payload: Dict[str, Any]) -> None: ...


def _norm_path(path: str) -> str:
    return "/".join(split_path(path))


def _var_type_name(v: Any) -> str:
    if v is None:
        return "Null"
    if type(v) is bool:
        return "Bool"
    if isinstance(v, int):
        return "Int"
    if isinstance(v, float):
        return "Double"
    if isinstance(v, str):
        return "String"
    if isinstance(v, (bytes, bytearray, memoryview)):
        return "Bin"
    if isinstance(v, list):
        return "List"
    if isinstance(v, dict):
        return "Dict"
    return "Custom"


_BUILTIN_OP_DESCS: Dict[str, str] = {
    "get": "Read a single node's value",
    "set": "Create/write a node's value",
    "export": "Export subtree as JSON tree or formatted text (json/xml/md)",
    "import": "Import subtree with copy flags",
    "meta": "Read node value type and child count",
    "children": "List child keys with optional pagination, values, and meta",
    "erase": "Remove a node and its subtree",
    "reorder": "Reorder direct children of a node in-place (single DATA_REORDERED signal)",
    "trigger": "Manually fire DATA_CHANGED on an existing node",
    "subscribe": "Subscribe to exact-path DATA_CHANGED notifications",
    "unsubscribe": "Unsubscribe from exact-path DATA_CHANGED notifications",
    "commands": "List registered commands",
    "describe": "Describe a built-in op or registered command",
}


class _PeerSession:
    def __init__(self, conn: PeerConnection) -> None:
        self.conn = conn
        self.unsubs: Dict[str, Callable[[], None]] = {}

    def clear_subscriptions(self) -> None:
        for unsub in list(self.unsubs.values()):
            unsub()
        self.unsubs.clear()


class SyncHub:
    """Server-side VE Envelope v2.1 hub aligned with C++ ``NodeWsServer`` / ``NodeHttpServer``."""

    def __init__(
        self,
        root_getter: Callable[[], Data] = global_data.root,
        registry: CommandRegistry = global_command,
    ) -> None:
        self._root_getter = root_getter
        self._cmd = registry
        self._peers: Dict[str, _PeerSession] = {}
        self._loop: Optional[asyncio.AbstractEventLoop] = None

    async def on_connect(self, conn: PeerConnection) -> None:
        self._loop = asyncio.get_running_loop()
        self._peers[conn.peer_id] = _PeerSession(conn)
        self._root_getter().at("ve/server/node/ws/runtime").update("peers", len(self._peers))

    def on_disconnect(self, peer_id: str) -> None:
        session = self._peers.pop(peer_id, None)
        if session is not None:
            session.clear_subscriptions()
        self._root_getter().at("ve/server/node/ws/runtime").update("peers", len(self._peers))

    async def _safe_send(self, conn: PeerConnection, payload: Dict[str, Any]) -> None:
        try:
            await conn.send_json(payload)
        except Exception:
            pass

    def _validate_item(self, item: Any) -> Optional[Dict[str, Any]]:
        if not isinstance(item, dict):
            return {"code": -2, "message": "op or cmd required"}
        op = item.get("op")
        if isinstance(op, str) and op:
            if op not in _BUILTIN_OP_DESCS:
                return {"code": -3, "message": f"unknown: {op}"}
            return None
        cmd_name = item.get("cmd")
        if isinstance(cmd_name, str) and cmd_name:
            if not self._cmd.has(cmd_name) and cmd_name != "search":
                return {"code": -3, "message": f"unknown: {cmd_name}"}
            return None
        return {"code": -2, "message": "op or cmd required"}

    async def _execute_item(self, peer_id: Optional[str], item: Dict[str, Any]) -> Dict[str, Any]:
        params = item.get("params")
        eff_params = params if isinstance(params, dict) else {}
        op = item.get("op")
        if isinstance(op, str) and op:
            return self._handle_op(peer_id, op, eff_params)
        cmd_name = str(item.get("cmd", ""))
        result = await self._cmd.run(cmd_name, eff_params)
        return result.to_dict()

    async def _execute_envelope(self, peer_id: Optional[str], msg: Dict[str, Any]) -> Dict[str, Any]:
        req_id = msg.get("id")
        if "batch" in msg:
            batch_items = msg.get("batch")
            if not isinstance(batch_items, list):
                err: Dict[str, Any] = {"code": -2, "message": "batch must be a list"}
                if req_id is not None:
                    err["id"] = req_id
                return err
            out_list: List[Any] = []
            for sub in batch_items:
                step = await self._execute_item(peer_id, sub)
                code = int(step.get("code", 0))
                if code != 0:
                    fail: Dict[str, Any] = {"code": code}
                    if step.get("message"):
                        fail["message"] = step["message"]
                    if req_id is not None:
                        fail["id"] = req_id
                    return fail
                out_list.append(step.get("data"))
            reply: Dict[str, Any] = {"code": 0, "data": out_list}
            if req_id is not None:
                reply["id"] = req_id
            return reply

        reply = await self._execute_item(peer_id, msg)
        if req_id is not None:
            reply["id"] = req_id
        return reply

    async def handle_message(self, peer_id: Optional[str], msg: Dict[str, Any]) -> Optional[Dict[str, Any]]:
        """Process one VE Envelope v2.1 message (works identically for WS and HTTP POST /ve)."""
        if not isinstance(msg, dict):
            return {"code": -2, "message": "invalid envelope"}

        req_id = msg.get("id")

        # Validate op / cmd / batch synchronously (before async acceptance, matching C++ executeNodeRequest)
        if "batch" in msg:
            items = msg.get("batch")
            if not isinstance(items, list):
                err = {"code": -2, "message": "batch must be a list"}
                if req_id is not None:
                    err["id"] = req_id
                return err
            for sub in items:
                verr = self._validate_item(sub)
                if verr is not None:
                    if req_id is not None:
                        verr["id"] = req_id
                    return verr
        else:
            verr = self._validate_item(msg)
            if verr is not None:
                if req_id is not None:
                    verr["id"] = req_id
                return verr

        if bool(msg.get("async", False)):
            async def _run_background() -> None:
                final_reply = await self._execute_envelope(peer_id, msg)
                if peer_id and peer_id in self._peers:
                    await self._safe_send(self._peers[peer_id].conn, final_reply)

            asyncio.create_task(_run_background())
            accepted: Dict[str, Any] = {"code": 0, "accepted": True}
            if req_id is not None:
                accepted["id"] = req_id
            return accepted

        return await self._execute_envelope(peer_id, msg)

    def _handle_op(self, peer_id: Optional[str], op: str, params: Dict[str, Any]) -> Dict[str, Any]:
        root = self._root_getter()
        path = _norm_path(str(params.get("path", "") or ""))

        if op == "get":
            node = root if not path else root.find(path)
            if node is None:
                return {"code": -3, "message": f"not found: {path}"}
            return {"code": 0, "data": {"value": node.get()}}

        if op == "set":
            if "value" not in params:
                return {"code": -2, "message": "value required"}
            node = root if not path else root.at(path)
            val = params["value"]
            if isinstance(val, dict):
                node.from_native(val)
            else:
                node.set(val)
            return {"code": 0, "data": {"path": node.path(root)}}

        if op == "export":
            node = root if not path else root.find(path)
            if node is None:
                return {"code": -3, "message": f"not found: {path}"}
            depth = int(params.get("depth", -1))
            fmt = str(params.get("format", "") or "")
            if fmt:
                if fmt == "bin":
                    return {"code": -4, "message": "bin is not a text format"}
                if not schema.has(fmt):
                    return {"code": -2, "message": f"unknown format: {fmt}"}
                text = schema.from_data(fmt, node, depth=depth)
                return {"code": 0, "data": {"format": fmt, "text": text}}
            return {"code": 0, "data": {"tree": node.to_native(depth, auto_ignore=True)}}

        if op == "import":
            if "tree" not in params:
                return {"code": -2, "message": "tree required"}
            flags = (
                (int(COPY_INSERT) if bool(params.get("insert", True)) else 0)
                | (int(COPY_REPLACE) if bool(params.get("replace", True)) else 0)
                | (int(COPY_REMOVE) if bool(params.get("remove", False)) else 0)
                | (int(COPY_UPDATE) if bool(params.get("update", False)) else 0)
            )
            if "flags" in params and params["flags"] is not None:
                flags = int(params["flags"])
            node = root if not path else root.at(path)
            node.from_native(params["tree"], flags)
            return {"code": 0, "data": {"path": node.path(root)}}

        if op == "meta":
            node = root if not path else root.find(path)
            if node is None:
                return {"code": -3, "message": f"not found: {path}"}
            return {"code": 0, "data": {"type": _var_type_name(node.get()), "count": node.count()}}

        if op == "children":
            node = root if not path else root.find(path)
            if node is None:
                return {"code": -3, "message": f"not found: {path}"}
            offset = int(params.get("offset", 0))
            limit = int(params.get("limit", -1))
            inc_val = bool(params.get("value", False))
            inc_meta = bool(params.get("meta", False))
            entries = node.child_entries(offset, limit)
            if not entries:
                return {"code": 0, "data": {"children": None}}
            items: List[Dict[str, Any]] = []
            for k, ch in entries:
                item: Dict[str, Any] = {"key": k}
                if inc_val:
                    item["value"] = ch.get()
                if inc_meta:
                    item["type"] = _var_type_name(ch.get())
                    item["count"] = ch.count()
                items.append(item)
            return {"code": 0, "data": {"children": items}}

        if op == "erase":
            if not path:
                return {"code": -2, "message": "cannot erase root"}
            if not root.erase(path):
                return {"code": -3, "message": f"not found: {path}"}
            return {"code": 0, "data": {"path": path}}

        if op == "reorder":
            target = root if not path else root.find(path)
            if target is None:
                return {"code": -3, "message": f"not found: {path}"}
            has_from = "from" in params and params["from"] is not None
            has_to = "to" in params and params["to"] is not None
            if has_from or has_to:
                if not (has_from and has_to):
                    return {"code": -2, "message": "both from and to required"}
                raw_from = params["from"]
                raw_to = params["to"]
                if (
                    not isinstance(raw_from, int)
                    or isinstance(raw_from, bool)
                    or not isinstance(raw_to, int)
                    or isinstance(raw_to, bool)
                ):
                    return {"code": -2, "message": "from and to must be integers"}
                sz = target.count()
                frm = raw_from + sz if raw_from < 0 else raw_from
                dst = raw_to + sz if raw_to < 0 else raw_to
                if sz == 0 or frm < 0 or frm >= sz or dst < 0 or dst >= sz:
                    return {"code": -2, "message": "index out of range"}
                changed = target.reorder(frm, dst)
            elif "order" in params:
                raw_order = params["order"]
                if not isinstance(raw_order, list) or len(raw_order) == 0:
                    return {"code": -2, "message": "order must be a non-empty array"}
                for entry in raw_order:
                    if isinstance(entry, bool) or not isinstance(entry, (int, str)):
                        return {"code": -2, "message": "order items must be keys or indices"}
                changed = target.reorder(raw_order)
            else:
                return {"code": -2, "message": "from/to or order required"}
            return {"code": 0, "data": {"path": target.path(root), "changed": changed}}

        if op == "trigger":
            node = root if not path else root.find(path)
            if node is None:
                return {"code": -3, "message": f"not found: {path}"}
            node.trigger(DATA_CHANGED)
            return {"code": 0}

        if op == "subscribe":
            if peer_id is None or peer_id not in self._peers:
                return {"code": -4, "message": "subscribe not supported"}
            target = root if not path else root.find(path)
            if target is None:
                return {"code": -3, "message": f"not found: {path}"}
            session = self._peers[peer_id]
            target_path = target.path(root)
            prev_unsub = session.unsubs.pop(target_path, None)
            if prev_unsub is not None:
                prev_unsub()

            depth = int(params.get("depth", -1))
            once = bool(params.get("once", False))

            def _emit(ev: DataEvent) -> None:
                if once:
                    session.unsubs.pop(target_path, None)
                val_only = depth == 0 or target.empty()
                payload_data = ev.value if val_only else target.to_native(depth, auto_ignore=True)
                event_msg = {"event": "data.changed", "path": target_path, "data": payload_data}
                loop = self._loop
                if loop is not None and loop.is_running():
                    loop.create_task(self._safe_send(session.conn, event_msg))

            unsub = target.once(DATA_CHANGED, _emit) if once else target.on_changed(_emit)
            session.unsubs[target_path] = unsub

            if bool(params.get("immediate", False)):
                snap = target.get() if (depth == 0 or target.empty()) else target.to_native(depth, auto_ignore=True)
                return {"code": 0, "data": snap}
            return {"code": 0}

        if op == "unsubscribe":
            target = root if not path else root.find(path)
            if target is None:
                return {"code": -3, "message": f"not found: {path}"}
            if peer_id and peer_id in self._peers:
                unsub = self._peers[peer_id].unsubs.pop(target.path(root), None)
                if unsub is not None:
                    unsub()
            return {"code": 0}

        if op == "commands":
            cmds = [
                {"name": m["name"], "help": m.get("description", "")}
                for m in self._cmd._list_meta(local_only=True)
            ]
            return {"code": 0, "data": {"commands": cmds}}

        if op == "describe":
            name = str(params.get("name", "") or "")
            if not name:
                return {"code": -2, "message": "name required"}
            if name in _BUILTIN_OP_DESCS:
                return {"code": 0, "data": {"name": name, "description": _BUILTIN_OP_DESCS[name]}}
            meta = self._cmd.describe(name)
            if meta is None:
                return {"code": -3, "message": f"not found: {name}"}
            return {"code": 0, "data": meta}

        return {"code": -3, "message": f"unknown: {op}"}


default_hub = SyncHub()
