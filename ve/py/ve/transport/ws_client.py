"""Swappable WebSocket client transport for connecting Python VE to remote VE servers.

Aligned with C++ ``ve/client/...`` Data-tree configuration & runtime observability:
  - Config lives at ``ve/client/data/ws/<linkKey>/config/{url,mount_path,subscribe_root,timeout_ms}``
  - Runtime state lives at ``ve/client/data/ws/<linkKey>/runtime/{connected,last_error,bytes_sent,bytes_received,messages_received,delta_ops_received}``
"""

from __future__ import annotations

import asyncio
import json
from typing import Any, Callable, Dict, Optional

from ..command import CommandRegistry, Result, command as global_command
from ..data import (
    COPY_DEFAULT,
    COPY_REMOVE,
    COPY_STRICT,
    COPY_UPDATE,
    DATA_ADDED,
    Data,
    DataEvent,
    batch,
    data as global_data,
    split_path,
)
from ..sync import _apply_delta, _decode_wire_tree, _event_to_delta, _is_local_ve_system_path


def _sync_snapshot_preserving_local_ve(target: Data, incoming: Data, is_global_root: bool) -> None:
    if not is_global_root:
        target.copy(incoming, COPY_STRICT | COPY_UPDATE)
        return
    inc_entries = [(k, ch) for k, ch in incoming.child_entries() if k != "ve"]
    inc_keys = {k for k, _ in inc_entries}
    for k, cur_ch in list(target.child_entries()):
        if k == "ve":
            continue
        if k not in inc_keys:
            target.take(cur_ch)
    for k, src_ch in inc_entries:
        dst = target.find(k)
        if dst is None:
            dst = target.append(src_ch.name())
            assert dst is not None
        dst.copy(src_ch, COPY_DEFAULT | COPY_REMOVE | COPY_UPDATE)
    target.update(incoming.get())


class WsLink:
    """Bidirectional VE WebSocket client syncing a remote tree into a local mount point."""

    def __init__(
        self,
        url: str,
        mount_path: str = "",
        *,
        timeout_ms: Optional[int] = None,
        root_getter: Callable[[], Data] = global_data.root,
        registry: CommandRegistry = global_command,
    ) -> None:
        self.mount_path = "/".join(split_path(mount_path))
        self._root_getter = root_getter
        self._cmd = registry
        link_key = self.mount_path or "root"
        self._link_path = f"ve/client/data/ws/{link_key}"
        self._origin = f"link:{link_key}:{id(self)}"
        self._ws: Any = None
        self._recv_task: Optional[asyncio.Task[None]] = None
        self._next_id = 1
        self._pending: Dict[int, asyncio.Future[Dict[str, Any]]] = {}
        self._unsub_bubble: Optional[Callable[[], None]] = None
        self._unsub_cmd: Optional[Callable[[], None]] = None
        self._closed = False
        self._bytes_sent = 0
        self._bytes_received = 0
        self._messages_received = 0
        self._delta_ops_received = 0

        cfg = self._config_node()
        resolved_url = url or cfg.get("url") or ""
        self.url = str(resolved_url)
        pre_timeout = cfg.get("timeout_ms")
        eff_timeout = (
            timeout_ms
            if timeout_ms is not None
            else (int(pre_timeout) if isinstance(pre_timeout, (int, float)) and pre_timeout > 0 else 15000)
        )
        with batch():
            cfg.update("url", self.url)
            cfg.update("mount_path", self.mount_path)
            cfg.update("timeout_ms", eff_timeout)
            rt = self._runtime_node()
            rt.update("connected", False)
            rt.update("last_error", "")
            rt.update("bytes_sent", 0)
            rt.update("bytes_received", 0)
            rt.update("messages_received", 0)
            rt.update("delta_ops_received", 0)

    def _config_node(self) -> Data:
        return self._root_getter().at(f"{self._link_path}/config")

    def _runtime_node(self) -> Data:
        return self._root_getter().at(f"{self._link_path}/runtime")

    def _timeout_seconds(self) -> float:
        v = self._config_node().get("timeout_ms")
        return float(v) / 1000.0 if isinstance(v, (int, float)) and v > 0 else 15.0

    def _mount_node(self) -> Data:
        root = self._root_getter()
        return root if not self.mount_path else root.at(self.mount_path)

    async def connect(self, subscribe_root: Optional[bool] = None) -> "WsLink":
        import websockets

        cfg = self._config_node()
        live_url = str(cfg.get("url") or self.url)
        pre_sub = cfg.get("subscribe_root")
        eff_sub_root = (
            subscribe_root
            if subscribe_root is not None
            else (pre_sub if isinstance(pre_sub, bool) else True)
        )
        cfg.update("subscribe_root", eff_sub_root)

        try:
            self._ws = await websockets.connect(live_url)
        except Exception as exc:
            self._runtime_node().update("last_error", str(exc))
            raise

        with batch():
            rt = self._runtime_node()
            rt.update("connected", True)
            rt.update("last_error", "")

        self._recv_task = asyncio.create_task(self._recv_loop())

        mount_node = self._mount_node()
        self._watch_subtree_preserve_ve(mount_node, -1, not self.mount_path)
        self._unsub_bubble = mount_node.on_activated(self._on_mount_activated)
        self._unsub_cmd = self._cmd.on_change(self._on_local_cmd_change)

        await self._send({"event": "cmd.sync", "commands": self._cmd._list_meta(local_only=True)})

        if eff_sub_root:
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
        self._cmd._clear_remote_origin(self._origin)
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
        self._runtime_node().update("connected", False)

    async def subscribe(self, remote_path: str = "", depth: int = -1, immediate: bool = True) -> None:
        norm_remote = "/".join(split_path(remote_path))
        resp = await self._request(
            {
                "op": "subscribe",
                "params": {
                    "path": norm_remote,
                    "depth": depth,
                    "immediate": immediate,
                    "delta": True,
                },
            }
        )
        data = resp.get("data") or {}
        is_global_root = (not self.mount_path) and (not norm_remote)
        if "wire" in data:
            with batch(origin=self._origin):
                target = self._mount_node() if not norm_remote else self._mount_node().at(norm_remote)
                _sync_snapshot_preserving_local_ve(target, _decode_wire_tree(data["wire"]), is_global_root)
                self._watch_subtree_preserve_ve(target, depth, is_global_root)

    async def batch(self, requests: list[Dict[str, Any]]) -> list[Any]:
        resp = await self._request({"batch": requests})
        out = resp.get("data")
        return out if isinstance(out, list) else []

    @staticmethod
    def _watch_subtree_preserve_ve(target: Data, depth: int = -1, skip_top_ve: bool = False) -> None:
        target.watch(True)
        if depth == 0:
            return
        nxt = -1 if depth < 0 else depth - 1
        for ch in target:
            if skip_top_ve and ch.name() == "ve":
                continue
            ch.watch_all(True, nxt)

    def _on_mount_activated(self, ev: DataEvent) -> None:
        if ev.signal == DATA_ADDED and not _is_local_ve_system_path(ev.path):
            mount_node = self._mount_node()
            for ch in ev.source:
                if not self.mount_path and ev.source is mount_node and ch.name() == "ve":
                    continue
                if not ch.is_watching():
                    ch.watch_all(True)
        self._on_local_mutation(ev)

    async def _call_remote_cmd(self, key: str, params: Dict[str, Any]) -> Result:
        resp = await self._request({"cmd": key, "params": params})
        return Result(
            code=resp.get("code", 0),
            message=resp.get("message", ""),
            data=resp.get("data"),
        )

    async def _send(self, payload: Dict[str, Any]) -> None:
        if self._ws is not None:
            raw = json.dumps(payload, ensure_ascii=False)
            self._bytes_sent += len(raw)
            self._runtime_node().set("bytes_sent", self._bytes_sent)
            await self._ws.send(raw)

    async def _request(self, payload: Dict[str, Any], timeout: Optional[float] = None) -> Dict[str, Any]:
        req_id = self._next_id
        self._next_id += 1
        msg = dict(payload)
        msg["id"] = req_id
        fut: asyncio.Future[Dict[str, Any]] = asyncio.get_running_loop().create_future()
        self._pending[req_id] = fut
        await self._send(msg)
        eff_timeout = timeout if timeout is not None else self._timeout_seconds()
        try:
            return await asyncio.wait_for(fut, timeout=eff_timeout)
        except Exception as exc:
            self._runtime_node().update("last_error", str(exc))
            raise

    def _on_local_mutation(self, ev: DataEvent) -> None:
        if ev.origin == self._origin or self._ws is None:
            return
        if _is_local_ve_system_path(ev.path):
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
                text = raw if isinstance(raw, str) else raw.decode("utf-8")
                self._bytes_received += len(text)
                self._messages_received += 1
                rt = self._runtime_node()
                rt.set("bytes_received", self._bytes_received)
                rt.set("messages_received", self._messages_received)
                msg = json.loads(text)
                await self._handle_incoming(msg)
        except asyncio.CancelledError:
            raise
        except Exception as exc:
            self._runtime_node().update("last_error", str(exc))
        finally:
            self._runtime_node().update("connected", False)

    async def _handle_incoming(self, msg: Dict[str, Any]) -> None:
        if "code" in msg and "id" in msg and "cmd" not in msg and "op" not in msg:
            fut = self._pending.pop(msg["id"], None)
            if fut is not None and not fut.done():
                fut.set_result(msg)
            return

        if "cmd" in msg:
            async def _run_and_reply(m: Dict[str, Any]) -> None:
                res = await self._cmd.run(m["cmd"], m.get("params") or {})
                reply = res.to_dict()
                if "id" in m:
                    reply["id"] = m["id"]
                await self._send(reply)

            asyncio.create_task(_run_and_reply(msg))
            return

        ev = msg.get("event")
        if ev == "data.delta":
            self._delta_ops_received += 1
            self._runtime_node().set("delta_ops_received", self._delta_ops_received)
            _apply_delta(self._mount_node(), msg, origin=self._origin)
        elif ev == "data.batch":
            ops = msg.get("ops", ())
            self._delta_ops_received += len(ops)
            self._runtime_node().set("delta_ops_received", self._delta_ops_received)
            with batch(origin=self._origin):
                for op_item in ops:
                    _apply_delta(self._mount_node(), op_item, origin=self._origin)
        elif ev in ("data.changed", "node.changed") and "data" in msg:
            p = "/".join(split_path(msg.get("path", "")))
            is_global_root = (not self.mount_path) and (not p)
            with batch(origin=self._origin):
                target = self._mount_node() if not p else self._mount_node().at(p)
                tmp = Data(target.name())
                tmp.from_native(msg["data"])
                _sync_snapshot_preserving_local_ve(target, tmp, is_global_root)
        elif ev == "cmd.sync":
            self._cmd._clear_remote_origin(self._origin)
            for meta in msg.get("commands", ()):
                self._cmd._reg_remote(meta, self._origin, self._call_remote_cmd)
        elif ev in ("cmd.reg", "cmd.update"):
            meta = msg.get("command")
            if meta:
                self._cmd._reg_remote(meta, self._origin, self._call_remote_cmd)
        elif ev == "cmd.unreg":
            self._cmd._unreg_remote(msg.get("name", ""), self._origin)


_links: Dict[str, WsLink] = {}


async def connect(url: str = "", subscribe_root: Optional[bool] = None) -> WsLink:
    return await mount("", url, subscribe_root=subscribe_root)


async def mount(mount_path: str, url: str = "", subscribe_root: Optional[bool] = None) -> WsLink:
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
