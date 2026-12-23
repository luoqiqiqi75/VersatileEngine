"""Swappable FastAPI + Uvicorn transport adapter for VE Python (NodeHttpServer / NodeWsServer).

Short routes (GET only, read-only, never auto-create): /d, /a, /cmd
Long routes  (GET + POST / PUT / DELETE):              /data, /asset, /command
Envelope & health:                                     POST /ve, GET /health
"""

import asyncio
import json
import time
import uuid
from typing import Any, Dict, Optional, Set, Tuple

from ..asset import Asset, AssetMountTable, asset as global_asset
from ..command import CommandRegistry, command as global_command
from ..data import COPY_DEFAULT, COPY_STRICT, Data, batch, data as global_data, split_path
from ..sync import SyncHub, default_hub


class _FastApiWsPeer:
    def __init__(self, ws: Any, peer_id: str) -> None:
        self._ws = ws
        self.peer_id = peer_id

    async def send_json(self, payload: Dict[str, Any]) -> None:
        await self._ws.send_json(payload)


def _flag(val: Optional[str]) -> bool:
    return val in ("1", "true", "True")


def _http_norm_and_sep(raw_path: str) -> Tuple[str, str]:
    norm = "/".join(split_path(raw_path))
    return norm, (":" if (":" in norm and "#" not in norm) else "#")


def attach_to(
    app: Any,
    hub: SyncHub = default_hub,
    *,
    root_getter=global_data.root,
    assets: AssetMountTable = global_asset,
    registry: CommandRegistry = global_command,
    ws_path: Optional[str] = None,
) -> Any:
    """Attach VE Node WS + unified HTTP (/d, /a, /cmd, /data, /asset, /command, /ve, /health) endpoints."""
    from fastapi import Request, Response, WebSocket, WebSocketDisconnect
    from fastapi.responses import JSONResponse

    _ = registry
    start_mono = time.monotonic()
    root0 = root_getter()
    ws_d = root0.at("ve/server/node/ws")
    eff_ws_path = ws_path or ws_d.get("config/path") or "/ws"
    with batch():
        ws_d.update("enable", True)
        ws_d.at("config").update("path", eff_ws_path)
        ws_d.at("config").update("root", "/")
        ws_d.at("runtime").update("listening", True)
        if ws_d.find("runtime/peers") is None:
            ws_d.at("runtime").update("peers", 0)

    # 1. Health
    @app.get("/health")
    async def ve_health() -> Dict[str, Any]:
        return {"status": "ok", "uptime_s": int(time.monotonic() - start_mono), "ve": "py"}

    # 2. WebSocket (NodeWsServer)
    @app.websocket(eff_ws_path)
    async def ve_ws(ws: WebSocket) -> None:
        await ws.accept()
        peer_id = f"ws-{uuid.uuid4().hex[:8]}"
        peer = _FastApiWsPeer(ws, peer_id)
        await hub.on_connect(peer)
        inflight: Set[asyncio.Task[Any]] = set()

        async def _process(message: Dict[str, Any]) -> None:
            try:
                reply = await hub.handle_message(peer_id, message)
                if reply is not None:
                    await peer.send_json(reply)
            except Exception:
                pass

        try:
            while True:
                msg = await ws.receive_json()
                if isinstance(msg, dict) and ("cmd" in msg or "batch" in msg):
                    t = asyncio.create_task(_process(msg))
                    inflight.add(t)
                    t.add_done_callback(inflight.discard)
                else:
                    reply = await hub.handle_message(peer_id, msg)
                    if reply is not None:
                        await peer.send_json(reply)
        except WebSocketDisconnect:
            pass
        finally:
            for t in list(inflight):
                t.cancel()
            hub.on_disconnect(peer_id)

    # 3. Data: /d (GET read-only) & /data (GET / PUT / POST / DELETE)
    def _read_data(path: str) -> JSONResponse:
        root = root_getter()
        norm, key_sep = _http_norm_and_sep(path)
        node = root if not norm else root.find(norm, key_sep=key_sep)
        if node is None:
            return JSONResponse({"error": "data not found"}, status_code=404)
        return JSONResponse(node.to_native(auto_ignore=True))

    @app.get("/d")
    @app.get("/d/{path:path}")
    async def ve_d_get(path: str = "") -> JSONResponse:
        return _read_data(path)

    @app.get("/data")
    @app.get("/data/{path:path}")
    async def ve_data_get(path: str = "") -> JSONResponse:
        return _read_data(path)

    @app.put("/data")
    @app.put("/data/{path:path}")
    @app.post("/data")
    @app.post("/data/{path:path}")
    async def ve_data_write(req: Request, path: str = "") -> Response:
        try:
            body = await req.json()
        except Exception:
            return JSONResponse({"error": "invalid json"}, status_code=400)
        root = root_getter()
        norm, key_sep = _http_norm_and_sep(path)
        node = root if not norm else root.at(norm, key_sep=key_sep)
        node.from_native(body, COPY_STRICT if req.method == "POST" else COPY_DEFAULT)
        return Response(status_code=200)

    @app.delete("/data")
    @app.delete("/data/{path:path}")
    async def ve_data_delete(path: str = "") -> Response:
        norm, key_sep = _http_norm_and_sep(path)
        if not norm:
            return JSONResponse({"error": "cannot delete root"}, status_code=403)
        target = root_getter().find(norm, key_sep=key_sep)
        if target is None or target.parent() is None or target.parent().take(target) is None:
            return JSONResponse({"error": "data not found"}, status_code=404)
        return Response(status_code=200)

    # 4. Asset: /a (GET read-only, default JSON) & /asset (GET default .bin / PUT / POST / DELETE)
    def _read_asset(path: str, req: Request, default_bin: bool) -> Response:
        norm, key_sep = _http_norm_and_sep(path)
        if not norm:
            return JSONResponse(assets.mounts())
        node = assets.find(norm, key_sep=key_sep)
        if node is None:
            return JSONResponse({"error": "asset not found"}, status_code=404)
        fmt = req.query_params.get("format", "")
        as_bin = default_bin if not fmt else (fmt == "bin")
        if as_bin:
            gz = _flag(req.query_params.get("compress"))
            return Response(content=node.to_bytes(compress=gz), media_type="application/octet-stream")
        return JSONResponse(node.to_data().to_native(auto_ignore=False))

    @app.get("/a")
    @app.get("/a/{path:path}")
    async def ve_a_get(req: Request, path: str = "") -> Response:
        return _read_asset(path, req, default_bin=False)

    @app.get("/asset")
    @app.get("/asset/{path:path}")
    async def ve_asset_get(req: Request, path: str = "") -> Response:
        return _read_asset(path, req, default_bin=True)

    @app.put("/asset/{mount_path:path}")
    @app.post("/asset/{mount_path:path}")
    async def ve_asset_write(mount_path: str, req: Request) -> Response:
        norm, _ = _http_norm_and_sep(mount_path)
        raw = await req.body()
        if not norm or not raw:
            return JSONResponse({"error": "invalid asset"}, status_code=400)
        is_bin = raw[:4] == b"VEBN" or raw[:2] == b"\x1f\x8b"
        try:
            shard = Asset.from_bytes(raw) if is_bin else Asset.from_native(json.loads(raw.decode("utf-8")))
        except Exception:
            return JSONResponse({"error": "invalid asset"}, status_code=400)
        assets.mount(norm, shard)
        return Response(status_code=200)

    @app.delete("/asset/{mount_path:path}")
    async def ve_asset_delete(mount_path: str) -> Response:
        norm, _ = _http_norm_and_sep(mount_path)
        if not norm or not assets.unmount(norm):
            return JSONResponse({"error": "asset not found"}, status_code=404)
        return Response(status_code=200)

    # 5. Command: /cmd (GET read-only) & /command (GET + POST)
    async def _read_cmd(name: str) -> JSONResponse:
        clean = name.strip("/")
        msg = {"op": "describe", "params": {"name": clean}} if clean else {"op": "commands"}
        reply = await hub.handle_message(None, msg) or {"code": 0}
        status = 404 if (clean and reply.get("code") == -3) else 200
        return JSONResponse(reply, status_code=status)

    @app.get("/cmd")
    @app.get("/cmd/{name:path}")
    async def ve_cmd_get(name: str = "") -> JSONResponse:
        return await _read_cmd(name)

    @app.get("/command")
    @app.get("/command/{name:path}")
    async def ve_command_get(name: str = "") -> JSONResponse:
        return await _read_cmd(name)

    @app.post("/command/{name:path}")
    async def ve_command_post(name: str, req: Request) -> JSONResponse:
        raw_body = await req.body()
        try:
            params = json.loads(raw_body) if raw_body else {}
        except Exception:
            return JSONResponse({"code": -2, "message": "bad request"}, status_code=200)
        if not isinstance(params, dict):
            params = {"args": params}
        is_async = _flag(req.query_params.get("async"))
        reply = await hub.handle_message(None, {"cmd": name.strip("/"), "params": params, "async": is_async})
        out = reply or {"code": 0}
        return JSONResponse(out, status_code=202 if out.get("accepted") else 200)

    # 6. Envelope: POST /ve
    @app.post("/ve")
    async def ve_envelope(req: Request) -> JSONResponse:
        try:
            body = await req.json()
        except Exception:
            return JSONResponse({"code": -2, "message": "invalid JSON"}, status_code=200)
        out = (await hub.handle_message(None, body)) or {"code": 0}
        return JSONResponse(out, status_code=202 if out.get("accepted") else 200)

    return app


def create_app(
    hub: SyncHub = default_hub,
    *,
    cors: Optional[bool] = None,
    lifespan: Any = None,
    root_getter=global_data.root,
    assets: AssetMountTable = global_asset,
    registry: CommandRegistry = global_command,
) -> Any:
    """Create a standalone FastAPI app serving VE Node WS + HTTP endpoints."""
    from fastapi import FastAPI
    from fastapi.middleware.cors import CORSMiddleware

    http_d = root_getter().at("ve/server/node/http")
    eff_cors = bool(http_d.get("config/cors", default=True) if cors is None else cors)
    with batch():
        http_d.update("enable", True)
        http_d.at("config").update("cors", eff_cors)
        http_d.at("config").update("root", http_d.get("config/root", default="/") or "/")
        http_d.at("runtime").update("listening", True)

    app = FastAPI(title="VE Python Node Service", lifespan=lifespan)
    if eff_cors:
        app.add_middleware(
            CORSMiddleware,
            allow_origins=["*"],
            allow_credentials=True,
            allow_methods=["*"],
            allow_headers=["*"],
        )
    return attach_to(app, hub, root_getter=root_getter, assets=assets, registry=registry)


async def serve(
    host: Optional[str] = None,
    port: Optional[int] = None,
    hub: SyncHub = default_hub,
    log_level: str = "warning",
) -> None:
    """Start standalone VE Node server (FastAPI + Uvicorn)."""
    import uvicorn

    http_d = global_data.root().at("ve/server/node/http")
    eff_host = str(host or http_d.get("config/host", default="127.0.0.1") or "127.0.0.1")
    eff_port = int(http_d.get("config/port", default=12000) if port is None else port) or 12000
    with batch():
        http_d.at("config").update("host", eff_host)
        http_d.at("config").update("port", eff_port)
        http_d.at("runtime").update("host", eff_host)
        http_d.at("runtime").update("port", eff_port)
        http_d.at("runtime").update("listening", True)

    app = create_app(hub)
    config = uvicorn.Config(app, host=eff_host, port=eff_port, log_level=log_level)
    server = uvicorn.Server(config)
    try:
        await server.serve()
    finally:
        http_d.at("runtime").update("listening", False)
