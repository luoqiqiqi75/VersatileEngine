"""Unified VE NodeClient speaking Envelope v2.2 + Node HTTP routes (/d, /a, /cmd, /data, /asset, /command).

Supports Data, Asset, and Command under a single client concept:
  - Config lives at ``ve/client/node/<linkKey>/config/{url,http_url,mount_path,subscribe_root,subscribe_paths,reconnect,reconnect_ms,timeout_ms}``
  - Runtime state lives at ``ve/client/node/<linkKey>/runtime/{connected,last_error,bytes_sent,bytes_received,messages_received,events_received}``
"""

from __future__ import annotations

import asyncio
import json
from typing import Any, Callable, Dict, List, Optional, Sequence, Union
from urllib.parse import urlparse
import urllib.request

from ..asset import Asset, AssetMountTable, asset as global_asset
from ..command import CommandRegistry, Result, command as global_command
from ..data import (
    COPY_DEFAULT,
    COPY_REMOVE,
    COPY_STRICT,
    COPY_UPDATE,
    Data,
    batch,
    data as global_data,
    split_path,
)


def _derive_http_url(ws_url: str) -> str:
    if not ws_url:
        return ""
    parsed = urlparse(ws_url)
    if not parsed.scheme or not parsed.netloc:
        return ""
    scheme = "https" if parsed.scheme in ("wss", "https") else "http"
    return f"{scheme}://{parsed.netloc}"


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


class NodeClient:
    """Unified VE NodeClient for Data, Asset, and Command (compatible with C++ Node*Server & Python SyncHub)."""

    def __init__(
        self,
        url: str,
        mount_path: str = "",
        *,
        http_url: Optional[str] = None,
        subscribe_root: Optional[bool] = None,
        subscribe_paths: Optional[Sequence[Union[str, Dict[str, Any]]]] = None,
        reconnect: Optional[bool] = None,
        reconnect_ms: Optional[int] = None,
        timeout_ms: Optional[int] = None,
        root_getter: Callable[[], Data] = global_data.root,
        assets: AssetMountTable = global_asset,
        registry: CommandRegistry = global_command,
    ) -> None:
        self.mount_path = "/".join(split_path(mount_path))
        self._root_getter = root_getter
        self._assets = assets
        self._cmd = registry
        link_key = self.mount_path or "root"
        self._link_path = f"ve/client/node/{link_key}"
        self._origin = f"link:{link_key}:{id(self)}"
        self._ws: Any = None
        self._recv_task: Optional[asyncio.Task[None]] = None
        self._reconnect_task: Optional[asyncio.Task[None]] = None
        self._next_id = 1
        self._pending: Dict[
            int,
            tuple[asyncio.Future[Dict[str, Any]], bool, Optional[Callable[[], None]]],
        ] = {}
        self._subscriptions: Dict[str, tuple[int, bool]] = {}
        self._initial_targets: Optional[List[Union[str, Dict[str, Any]]]] = (
            list(subscribe_paths) if subscribe_paths is not None else None
        )
        self._connected = False
        self._state_listeners: List[Callable[[bool], None]] = []
        self._closed = False
        self._bytes_sent = 0
        self._bytes_received = 0
        self._messages_received = 0
        self._events_received = 0

        cfg = self._config_node()
        self.url = str(url or cfg.get("url", ""))
        self.http_url = str(http_url or cfg.get("http_url") or _derive_http_url(self.url)).rstrip("/")
        eff_sub_root = bool(cfg.get("subscribe_root", False) if subscribe_root is None else subscribe_root)
        pre_sub_paths = cfg.find("subscribe_paths").to_native() if cfg.find("subscribe_paths") is not None else None
        sub_path_strings: Optional[List[str]] = None
        if subscribe_paths is not None:
            sub_path_strings = [t if isinstance(t, str) else str(t.get("path", "")) for t in subscribe_paths]
        elif isinstance(pre_sub_paths, list):
            sub_path_strings = [str(p) for p in pre_sub_paths]
        eff_reconnect = bool(cfg.get("reconnect", True) if reconnect is None else reconnect)
        eff_reconnect_ms = int(cfg.get("reconnect_ms", 1000) if reconnect_ms is None else reconnect_ms) or 1000
        eff_timeout = int(cfg.get("timeout_ms", 15000) if timeout_ms is None else timeout_ms) or 15000
        with batch():
            cfg.update("url", self.url)
            cfg.update("http_url", self.http_url)
            cfg.update("mount_path", self.mount_path)
            cfg.update("subscribe_root", eff_sub_root)
            if sub_path_strings is not None:
                cfg.at("subscribe_paths").from_native(sub_path_strings, COPY_STRICT)
            cfg.update("reconnect", eff_reconnect)
            cfg.update("reconnect_ms", eff_reconnect_ms)
            cfg.update("timeout_ms", eff_timeout)
            rt = self._runtime_node()
            rt.update("connected", False)
            rt.update("last_error", "")
            rt.update("bytes_sent", 0)
            rt.update("bytes_received", 0)
            rt.update("messages_received", 0)
            rt.update("events_received", 0)

    @property
    def connected(self) -> bool:
        return self._connected

    def on_state_change(self, fn: Callable[[bool], None]) -> Callable[[], None]:
        self._state_listeners.append(fn)

        def unsub() -> None:
            if fn in self._state_listeners:
                self._state_listeners.remove(fn)

        return unsub

    def _set_connected(self, value: bool) -> None:
        changed = self._connected != value
        self._connected = value
        self._runtime_node().update("connected", value)
        if changed:
            for fn in list(self._state_listeners):
                fn(value)

    def _config_node(self) -> Data:
        return self._root_getter().at(f"{self._link_path}/config")

    def _runtime_node(self) -> Data:
        return self._root_getter().at(f"{self._link_path}/runtime")

    def _timeout_seconds(self) -> float:
        return (float(self._config_node().get("timeout_ms", 15000)) or 15000.0) / 1000.0

    def _reconnect_enabled(self) -> bool:
        return bool(self._config_node().get("reconnect", True))

    def _reconnect_seconds(self) -> float:
        return (float(self._config_node().get("reconnect_ms", 1000)) or 1000.0) / 1000.0

    def _resolve_initial_targets(self) -> Optional[List[Union[str, Dict[str, Any]]]]:
        if self._initial_targets:
            return list(self._initial_targets)
        node = self._config_node().find("subscribe_paths")
        if node is None:
            return None
        val = node.to_native()
        return [str(x) for x in val] if isinstance(val, list) and val else None

    def _http_base(self) -> str:
        live = str(self._config_node().get("http_url") or self.http_url or _derive_http_url(self.url)).rstrip("/")
        if not live:
            raise ValueError("http_url is not configured on NodeClient")
        return live

    def _mount_node(self) -> Data:
        root = self._root_getter()
        return root if not self.mount_path else root.at(self.mount_path)

    def _apply_incoming_data(self, remote_path: str, payload: Any, depth: int = -1) -> None:
        norm_p = "/".join(split_path(remote_path))
        is_global_root = (not self.mount_path) and (not norm_p)
        with batch(origin=self._origin):
            target = self._mount_node() if not norm_p else self._mount_node().at(norm_p)
            if depth == 0:
                target.update(payload)
                return
            tmp = Data(target.name())
            tmp.from_native(payload)
            _sync_snapshot_preserving_local_ve(target, tmp, is_global_root)

    async def _open_socket(self, live_url: str) -> Any:
        import websockets

        return await websockets.connect(live_url)

    async def connect(self, subscribe_root: Optional[bool] = None) -> "NodeClient":
        self._closed = False
        cfg = self._config_node()
        live_url = str(cfg.get("url") or self.url)
        eff_sub_root = bool(cfg.get("subscribe_root", False) if subscribe_root is None else subscribe_root)
        cfg.update("subscribe_root", eff_sub_root)

        try:
            self._ws = await self._open_socket(live_url)
        except Exception as exc:
            self._runtime_node().update("last_error", str(exc))
            raise

        self._runtime_node().update("last_error", "")
        self._set_connected(True)

        self._recv_task = asyncio.create_task(self._recv_loop())
        self._cmd._set_remote_fallback(self._origin, self._call_remote_cmd)
        await self.commands()

        if self._subscriptions:
            for p, (depth, once) in list(self._subscriptions.items()):
                if not once:
                    await self.subscribe(p, depth=depth, immediate=True)
        else:
            targets = self._resolve_initial_targets()
            if targets:
                for t in targets:
                    if isinstance(t, str):
                        await self.subscribe(t, immediate=True)
                    else:
                        await self.subscribe(
                            str(t.get("path", "")),
                            depth=int(t.get("depth", -1)),
                            immediate=bool(t.get("immediate", True)),
                            once=bool(t.get("once", False)),
                        )
            elif eff_sub_root:
                await self.subscribe("", depth=-1, immediate=True)
        return self

    async def close(self) -> None:
        self._closed = True
        if self._reconnect_task is not None:
            self._reconnect_task.cancel()
            try:
                await self._reconnect_task
            except BaseException:
                pass
            self._reconnect_task = None
        self._subscriptions.clear()
        self._cmd._clear_remote_origin(self._origin)
        for fut, _wait, _cb in list(self._pending.values()):
            if not fut.done():
                fut.set_exception(ConnectionError("Closed"))
        self._pending.clear()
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
        self._set_connected(False)

    # --- Asset operations over NodeHttpServer (/a, /asset) ---

    def _http_request_sync(self, method: str, path: str, body: Optional[bytes] = None, content_type: str = "") -> bytes:
        req = urllib.request.Request(f"{self._http_base()}{path}", data=body, method=method)
        if content_type:
            req.add_header("Content-Type", content_type)
        with urllib.request.urlopen(req, timeout=self._timeout_seconds()) as resp:
            return resp.read()

    async def remote_assets(self) -> List[str]:
        raw = await asyncio.to_thread(self._http_request_sync, "GET", "/a")
        out = json.loads(raw.decode("utf-8"))
        return [str(x) for x in out] if isinstance(out, list) else []

    async def fetch_asset(
        self,
        remote_path: str,
        mount_as: Optional[str] = None,
        *,
        compress: bool = False,
    ) -> Asset:
        norm = "/".join(split_path(remote_path))
        qs = "?compress=1" if compress else ""
        raw = await asyncio.to_thread(self._http_request_sync, "GET", f"/asset/{norm}{qs}")
        shard = Asset.from_bytes(raw)
        target_mount = norm if mount_as is None else "/".join(split_path(mount_as))
        if target_mount:
            self._assets.mount(target_mount, shard)
        return shard

    async def push_asset(self, remote_path: str, shard: Asset, *, compress: bool = False) -> None:
        norm = "/".join(split_path(remote_path))
        payload = shard.to_bytes(compress=compress)
        await asyncio.to_thread(
            self._http_request_sync,
            "PUT",
            f"/asset/{norm}",
            payload,
            "application/octet-stream",
        )

    async def unmount_remote_asset(self, remote_path: str) -> None:
        norm = "/".join(split_path(remote_path))
        await asyncio.to_thread(self._http_request_sync, "DELETE", f"/asset/{norm}")

    async def fetch_data(self, remote_path: str = "") -> Any:
        norm = "/".join(split_path(remote_path))
        url_path = f"/d/{norm}" if norm else "/d"
        raw = await asyncio.to_thread(self._http_request_sync, "GET", url_path)
        return json.loads(raw.decode("utf-8"))

    # --- Data & Command operations over Envelope v2.2 ---

    async def get(self, remote_path: str = "", default: Any = None) -> Any:
        norm = "/".join(split_path(remote_path))
        resp = await self._request({"op": "get", "params": {"path": norm}})
        val = (resp.get("data") or {}).get("value")
        return default if val is None else val

    async def set(self, remote_path: str, value: Any) -> None:
        norm = "/".join(split_path(remote_path))
        self._apply_incoming_data(norm, value, depth=0 if not isinstance(value, dict) else -1)
        await self._request({"op": "set", "params": {"path": norm, "value": value}})

    async def pull(
        self,
        remote_path: str = "",
        *,
        depth: int = -1,
        format: Optional[str] = None,
    ) -> Any:
        norm = "/".join(split_path(remote_path))
        params: Dict[str, Any] = {"path": norm, "depth": depth}
        if format:
            params["format"] = format
        resp = await self._request({"op": "pull", "params": params})
        data = resp.get("data") or {}
        if format:
            return data
        if "tree" in data:
            self._apply_incoming_data(norm, data["tree"], depth=depth)
        return data.get("tree")

    async def push(
        self,
        remote_path: str,
        tree: Any,
        *,
        flags: Optional[int] = None,
        insert: bool = True,
        replace: bool = True,
        remove: bool = False,
        update: bool = False,
    ) -> None:
        norm = "/".join(split_path(remote_path))
        params: Dict[str, Any] = {
            "path": norm,
            "tree": tree,
            "insert": insert,
            "replace": replace,
            "remove": remove,
            "update": update,
        }
        if flags is not None:
            params["flags"] = flags
        self._apply_incoming_data(norm, tree)
        await self._request({"op": "push", "params": params})

    async def meta(self, remote_path: str = "") -> Optional[Dict[str, Any]]:
        norm = "/".join(split_path(remote_path))
        resp = await self._request({"op": "meta", "params": {"path": norm}})
        if resp.get("code", -1) != 0:
            return None
        data = resp.get("data")
        return data if isinstance(data, dict) else None

    async def children(
        self,
        remote_path: str = "",
        *,
        offset: int = 0,
        limit: int = -1,
        value: bool = False,
        meta: bool = False,
    ) -> List[Dict[str, Any]]:
        norm = "/".join(split_path(remote_path))
        resp = await self._request(
            {
                "op": "children",
                "params": {
                    "path": norm,
                    "offset": offset,
                    "limit": limit,
                    "value": value,
                    "meta": meta,
                },
            }
        )
        items = (resp.get("data") or {}).get("children")
        return items if isinstance(items, list) else []

    async def erase(self, remote_path: str) -> bool:
        norm = "/".join(split_path(remote_path))
        if norm:
            with batch(origin=self._origin):
                self._mount_node().erase(norm)
        resp = await self._request({"op": "erase", "params": {"path": norm}})
        return resp.get("code", -1) == 0

    async def reorder(
        self,
        remote_path: str,
        *,
        order: Optional[Sequence[Union[int, str]]] = None,
        from_index: Optional[int] = None,
        to_index: Optional[int] = None,
    ) -> bool:
        norm = "/".join(split_path(remote_path))
        params: Dict[str, Any] = {"path": norm}
        if order is not None:
            order_list = list(order)
            params["order"] = order_list
            with batch(origin=self._origin):
                target = self._mount_node() if not norm else self._mount_node().find(norm)
                if target is not None:
                    target.reorder(order_list)
        elif from_index is not None and to_index is not None:
            params["from"] = from_index
            params["to"] = to_index
            with batch(origin=self._origin):
                target = self._mount_node() if not norm else self._mount_node().find(norm)
                if target is not None:
                    target.reorder(from_index, to_index)
        else:
            raise ValueError("specify either order=[...] or both from_index and to_index")
        resp = await self._request({"op": "reorder", "params": params})
        if resp.get("code", -1) != 0:
            return False
        data = resp.get("data")
        return bool(data.get("changed", True)) if isinstance(data, dict) else True

    async def trigger(self, remote_path: str = "") -> bool:
        norm = "/".join(split_path(remote_path))
        resp = await self._request({"op": "trigger", "params": {"path": norm}})
        return resp.get("code", -1) == 0

    async def subscribe(
        self,
        remote_path: str = "",
        depth: int = -1,
        immediate: bool = True,
        *,
        once: bool = False,
    ) -> Any:
        norm = "/".join(split_path(remote_path))
        self._subscriptions[norm] = (depth, once)
        resp = await self._request(
            {
                "op": "subscribe",
                "params": {
                    "path": norm,
                    "depth": depth,
                    "immediate": immediate,
                    "once": once,
                },
            }
        )
        if immediate and resp.get("code", 0) == 0 and "data" in resp:
            self._apply_incoming_data(norm, resp["data"], depth=depth)
        return resp.get("data")

    async def unsubscribe(self, remote_path: str = "") -> None:
        norm = "/".join(split_path(remote_path))
        self._subscriptions.pop(norm, None)
        if self._ws is not None:
            await self._request({"op": "unsubscribe", "params": {"path": norm}})

    async def commands(self) -> List[Dict[str, Any]]:
        resp = await self._request({"op": "commands"})
        cmds = (resp.get("data") or {}).get("commands")
        cmd_list = cmds if isinstance(cmds, list) else []
        self._cmd._clear_remote_origin(self._origin)
        self._cmd._set_remote_fallback(self._origin, self._call_remote_cmd)
        for item in cmd_list:
            if isinstance(item, dict) and item.get("name"):
                self._cmd._reg_remote(
                    {"name": str(item["name"]), "description": str(item.get("help", ""))},
                    self._origin,
                    self._call_remote_cmd,
                )
        return cmd_list

    async def describe(self, name: str) -> Optional[Dict[str, Any]]:
        resp = await self._request({"op": "describe", "params": {"name": name}})
        return resp.get("data") if resp.get("code", -1) == 0 else None

    async def call(
        self,
        key: str,
        params: Optional[Dict[str, Any]] = None,
        *,
        async_exec: bool = False,
        wait_result: bool = True,
        on_accepted: Optional[Callable[[], None]] = None,
    ) -> Result:
        payload: Dict[str, Any] = {"cmd": key, "params": params or {}}
        if async_exec:
            payload["async"] = True
        resp = await self._request(
            payload,
            wait_async_result=(async_exec and wait_result),
            on_accepted=on_accepted,
        )
        if resp.get("accepted") and not wait_result:
            return Result.accept()
        return Result(
            code=int(resp.get("code", 0)),
            message=str(resp.get("message", "")),
            data=resp.get("data"),
        )

    async def batch(
        self,
        requests: List[Dict[str, Any]],
        *,
        async_exec: bool = False,
        wait_result: bool = True,
        on_accepted: Optional[Callable[[], None]] = None,
    ) -> List[Any]:
        payload: Dict[str, Any] = {"batch": requests}
        if async_exec:
            payload["async"] = True
        resp = await self._request(
            payload,
            wait_async_result=(async_exec and wait_result),
            on_accepted=on_accepted,
        )
        out = resp.get("data")
        return out if isinstance(out, list) else []

    async def _call_remote_cmd(self, key: str, params: Dict[str, Any]) -> Result:
        return await self.call(key, params)

    async def _send(self, payload: Dict[str, Any]) -> None:
        if self._ws is not None:
            raw = json.dumps(payload, ensure_ascii=False)
            self._bytes_sent += len(raw)
            self._runtime_node().set("bytes_sent", self._bytes_sent)
            await self._ws.send(raw)

    async def _request(
        self,
        payload: Dict[str, Any],
        timeout: Optional[float] = None,
        *,
        wait_async_result: bool = False,
        on_accepted: Optional[Callable[[], None]] = None,
    ) -> Dict[str, Any]:
        req_id = self._next_id
        self._next_id += 1
        msg = dict(payload)
        msg["id"] = req_id
        fut: asyncio.Future[Dict[str, Any]] = asyncio.get_running_loop().create_future()
        self._pending[req_id] = (fut, wait_async_result, on_accepted)
        await self._send(msg)
        eff_timeout = timeout if timeout is not None else self._timeout_seconds()
        try:
            return await asyncio.wait_for(fut, timeout=eff_timeout)
        except Exception as exc:
            self._pending.pop(req_id, None)
            self._runtime_node().update("last_error", str(exc))
            raise

    async def _reconnect_loop(self) -> None:
        try:
            while not self._closed and self._reconnect_enabled():
                await asyncio.sleep(self._reconnect_seconds())
                if self._closed or self._connected:
                    return
                try:
                    await self.connect()
                    return
                except Exception:
                    continue
        except asyncio.CancelledError:
            raise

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
                if isinstance(msg, dict):
                    await self._handle_incoming(msg)
        except asyncio.CancelledError:
            raise
        except Exception as exc:
            self._runtime_node().update("last_error", str(exc))
        finally:
            self._ws = None
            for fut, _wait, _cb in list(self._pending.values()):
                if not fut.done():
                    fut.set_exception(ConnectionError("Disconnected"))
            self._pending.clear()
            self._cmd._clear_remote_origin(self._origin)
            self._set_connected(False)
            if not self._closed and self._reconnect_enabled():
                if self._reconnect_task is None or self._reconnect_task.done():
                    self._reconnect_task = asyncio.create_task(self._reconnect_loop())

    async def _handle_incoming(self, msg: Dict[str, Any]) -> None:
        if "code" in msg and "id" in msg and "cmd" not in msg and "op" not in msg:
            req_id = msg["id"]
            entry = self._pending.get(req_id)
            if entry is not None:
                fut, wait_async_result, on_accepted = entry
                if msg.get("accepted") is True:
                    if on_accepted is not None:
                        on_accepted()
                    if wait_async_result:
                        return
                self._pending.pop(req_id, None)
                if not fut.done():
                    fut.set_result(msg)
            return

        if msg.get("event") == "data.changed" and "data" in msg:
            self._events_received += 1
            self._runtime_node().set("events_received", self._events_received)
            p = "/".join(split_path(str(msg.get("path", "") or "")))
            sub_depth = self._subscriptions.get(p, (-1, False))[0]
            self._apply_incoming_data(p, msg["data"], depth=sub_depth)


WsLink = NodeClient
_links: Dict[str, NodeClient] = {}


async def connect(
    url: str = "",
    subscribe_root: Optional[bool] = None,
    *,
    http_url: Optional[str] = None,
    subscribe_paths: Optional[Sequence[Union[str, Dict[str, Any]]]] = None,
    reconnect: Optional[bool] = None,
    reconnect_ms: Optional[int] = None,
    timeout_ms: Optional[int] = None,
) -> NodeClient:
    return await mount(
        "",
        url,
        subscribe_root=subscribe_root,
        http_url=http_url,
        subscribe_paths=subscribe_paths,
        reconnect=reconnect,
        reconnect_ms=reconnect_ms,
        timeout_ms=timeout_ms,
    )


async def mount(
    mount_path: str,
    url: str = "",
    subscribe_root: Optional[bool] = None,
    *,
    http_url: Optional[str] = None,
    subscribe_paths: Optional[Sequence[Union[str, Dict[str, Any]]]] = None,
    reconnect: Optional[bool] = None,
    reconnect_ms: Optional[int] = None,
    timeout_ms: Optional[int] = None,
) -> NodeClient:
    norm = "/".join(split_path(mount_path))
    if norm in _links:
        await _links[norm].close()
    link = NodeClient(
        url,
        norm,
        http_url=http_url,
        subscribe_root=subscribe_root,
        subscribe_paths=subscribe_paths,
        reconnect=reconnect,
        reconnect_ms=reconnect_ms,
        timeout_ms=timeout_ms,
    )
    await link.connect(subscribe_root=subscribe_root)
    _links[norm] = link
    return link


async def unmount(mount_path: str = "") -> None:
    norm = "/".join(split_path(mount_path))
    link = _links.pop(norm, None)
    if link is not None:
        await link.close()
