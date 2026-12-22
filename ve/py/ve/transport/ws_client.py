"""Swappable WebSocket client transport for connecting Python VE to remote VE servers."""

from __future__ import annotations

import asyncio
import json
from typing import Any, Callable, Dict, List, Optional

from ..command import CommandRegistry, Result, command as global_command
from ..data import (
    COPY_STRICT,
    COPY_UPDATE,
    DATA_ACTIVATED,
    Data,
    DataEvent,
    batch,
    data as global_data,
    split_path,
)
from ..sync import _event_to_delta, apply_delta


class WsLink:
    """Bidirectional VE WebSocket client syncing a remote tree into a local mount point."""

    def __init__(
        self,
        url: str,
        mount_path: str = "",
        *,
        root_getter: Callable[[], Data] = global_data.root,
        registry: CommandRegistry = global_command,
    ) -> None:
        self.url = url
        self.mount_path = "/".join(split_path(mount_path))
        self._root_getter = root_getter
        self._cmd = registry
        self._origin = f"link:{self.mount_path or 'root'}:{id(self)}"
        self._ws: Any = None
        self._recv_task: Optional[asyncio.Task[None]] = None
        self._next_id = 1
        self._pending: Dict[int, asyncio.Future[Dict[str, Any]]] = {}
        self._unsub_bubble: Optional[Callable[[], None]] = None
        self._unsub_cmd: Optional[Callable[[], None]] = None
        self._closed = False

    def _mount_node(self) -> Data:
        root = self._root_getter()
        return root if not self.mount_path else root.at(self.mount_path)

    async def connect(self, subscribe_root: bool = True) -> "WsLink":
        import websockets

        self._ws = await websockets.connect(self.url)
        self._recv_task = asyncio.create_task(self._recv_loop())

        mount_node = self._mount_node()
        mount_node.watch(True)
        self._unsub_bubble = mount_node.on_activated(self._on_local_mutation)
        self._unsub_cmd = self._cmd.on_change(self._on_local_cmd_change)

        # Announce our local commands to the server
        await self._send({"event": "cmd.sync", "commands": self._cmd.list_meta(local_only=True)})

        if subscribe_root:
            await self.subscribe("")
        return self

    async def close(self) -> None:
        self._closed = True
        if self._unsub_bubble:
            self._unsub_bubble()
            self._unsub_bubble = None
        if self._unsub_cmd:
            self._unsub_cmd()
            self._unsub_cmd = None
        self._cmd.clear_remote_origin(self._origin)
        if self._ws is not None:
            await self._ws.close()
            self._ws = None
        if self._recv_task is not None:
            self._recv_task.cancel()
            try:
                await self._recv_task
            except BaseException:
                pass
            self._recv_task = None

    async def subscribe(self, remote_path: str = "", depth: int = -1, immediate: bool = True) -> None:
        resp = await self._request(
            {
                "op": "subscribe",
                "params": {
                    "path": remote_path,
                    "depth": depth,
                    "immediate": immediate,
                    "delta": True,
                },
            }
        )
        data = resp.get("data") or {}
        if "wire" in data:
            with batch(origin=self._origin):
                target = self._mount_node() if not remote_path else self._mount_node().at(remote_path)
                target.copy(Data.from_wire_tree(data["wire"]), COPY_STRICT | COPY_UPDATE)

    async def call_remote_cmd(self, key: str, params: Dict[str, Any]) -> Result:
        resp = await self._request({"cmd": key, "params": params})
        return Result(
            code=resp.get("code", 0),
            message=resp.get("message", ""),
            data=resp.get("data"),
        )

    async def _send(self, payload: Dict[str, Any]) -> None:
        if self._ws is not None:
            await self._ws.send(json.dumps(payload, ensure_ascii=False))

    async def _request(self, payload: Dict[str, Any], timeout: float = 15.0) -> Dict[str, Any]:
        req_id = self._next_id
        self._next_id += 1
        msg = dict(payload)
        msg["id"] = req_id
        fut: asyncio.Future[Dict[str, Any]] = asyncio.get_running_loop().create_future()
        self._pending[req_id] = fut
        await self._send(msg)
        return await asyncio.wait_for(fut, timeout=timeout)

    def _on_local_mutation(self, ev: DataEvent) -> None:
        if ev.origin == self._origin or self._ws is None:
            return
        if ev.path.startswith("_ve/"):
            return
        delta = _event_to_delta(ev)
        if delta is None:
            return
        if self.mount_path:
            p = delta["path"]
            if p == self.mount_path:
                delta["path"] = ""
            elif p.startswith(self.mount_path + "/"):
                delta["path"] = p[len(self.mount_path) + 1 :]
        asyncio.get_running_loop().create_task(self._send({"event": "data.delta", **delta}))

    def _on_local_cmd_change(self, op: str, name: str, meta: Optional[Dict[str, Any]]) -> None:
        if self._ws is None:
            return
        if meta is not None and meta.get("origin", "local") != "local":
            return
        payload: Dict[str, Any] = (
            {"event": "cmd.unreg", "name": name}
            if op == "unreg"
            else {"event": f"cmd.{op}", "command": meta}
        )
        asyncio.get_running_loop().create_task(self._send(payload))

    async def _recv_loop(self) -> None:
        assert self._ws is not None
        try:
            async for raw in self._ws:
                msg = json.loads(raw)
                await self._handle_incoming(msg)
        except asyncio.CancelledError:
            raise
        except Exception:
            pass

    async def _handle_incoming(self, msg: Dict[str, Any]) -> None:
        # 1. Response to our pending request
        if "code" in msg and "id" in msg and "cmd" not in msg and "op" not in msg:
            fut = self._pending.pop(msg["id"], None)
            if fut is not None and not fut.done():
                fut.set_result(msg)
            return

        # 2. Reverse RPC from server -> run our local command concurrently so nested RPC cannot deadlock
        if "cmd" in msg:
            async def _run_and_reply(m: Dict[str, Any]) -> None:
                res = await self._cmd.run(m["cmd"], m.get("params") or {})
                reply = res.to_dict()
                if "id" in m:
                    reply["id"] = m["id"]
                await self._send(reply)

            asyncio.create_task(_run_and_reply(msg))
            return

        # 3. Push events
        ev = msg.get("event")
        if ev == "data.delta":
            apply_delta(self._mount_node(), msg, origin=self._origin)
        elif ev == "data.batch":
            with batch(origin=self._origin):
                for op_item in msg.get("ops", ()):
                    apply_delta(self._mount_node(), op_item, origin=self._origin)
        elif ev in ("data.changed", "node.changed") and "data" in msg:
            # Compatibility with legacy/C++ snapshot pushes
            p = "/".join(split_path(msg.get("path", "")))
            with batch(origin=self._origin):
                target = self._mount_node() if not p else self._mount_node().at(p)
                target.from_native(msg["data"], COPY_STRICT | COPY_UPDATE)
        elif ev == "cmd.sync":
            self._cmd.clear_remote_origin(self._origin)
            for meta in msg.get("commands", ()):
                self._cmd.reg_remote(meta, self._origin, self.call_remote_cmd)
        elif ev in ("cmd.reg", "cmd.update"):
            meta = msg.get("command")
            if meta:
                self._cmd.reg_remote(meta, self._origin, self.call_remote_cmd)
        elif ev == "cmd.unreg":
            self._cmd.unreg_remote(msg.get("name", ""), self._origin)


_links: Dict[str, WsLink] = {}


async def connect(url: str, subscribe_root: bool = True) -> WsLink:
    return await mount("", url, subscribe_root=subscribe_root)


async def mount(mount_path: str, url: str, subscribe_root: bool = True) -> WsLink:
    norm = "/".join(split_path(mount_path))
    if norm in _links:
        await _links[norm].close()
    link = WsLink(url, norm)
    await link.connect(subscribe_root=subscribe_root)
    _links[norm] = link
    return link


async def unmount(mount_path: str = "") -> None:
    norm = "/".join(split_path(mount_path))
    link = _links.pop(norm, None)
    if link is not None:
        await link.close()
