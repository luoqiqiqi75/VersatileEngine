"""Swappable FastAPI + Uvicorn transport adapter for VE Python.

Isolated from ve.data / ve.asset / ve.command / ve.sync so the server backend
can be replaced (e.g. aiohttp, bare ASGI, custom transport) without touching core.
"""

import asyncio
import time
import uuid
from typing import Any, Dict, Optional, Set, Tuple

from ..asset import AssetMountTable, asset as global_asset
from ..command import CommandRegistry, command as global_command
from ..data import COPY_DEFAULT, COPY_STRICT, Data, batch, data as global_data, split_path
from ..sync import SyncHub, default_hub


class _FastApiWsPeer:
    def __init__(self, ws: Any, peer_id: str) -> None:
        self._ws = ws
        self.peer_id = peer_id

    async def send_json(self, payload: Dict[str, Any]) -> None:
        await self._ws.send_json(payload)


def attach_to(
    app: Any,
    hub: SyncHub = default_hub,
    *,
    root_getter=global_data.root,
    assets: AssetMountTable = global_asset,
    registry: CommandRegistry = global_command,
    ws_path: Optional[str] = None,
) -> Any:
    """Attach VE WS + HTTP (/ve, /at, /cmd, /asset, /health) endpoints to a FastAPI app."""
    from fastapi import Request, Response, WebSocket, WebSocketDisconnect
    from fastapi.responses import JSONResponse

    start_mono = time.monotonic()
    root0 = root_getter()
    ws_d = root0.at("ve/server/data/ws")
    eff_ws_path = ws_path or ws_d.get("config/path") or "/ws"
    with batch():
        ws_d.update("enable", True)
        ws_d.at("config").update("path", eff_ws_path)
        ws_d.at("config").update("root", "/")
        ws_d.at("runtime").update("listening", True)
        if ws_d.find("runtime/peers") is None:
            ws_d.at("runtime").update("peers", 0)

    @app.get("/health")
    async def ve_health() -> Dict[str, Any]:
        return {
            "status": "ok",
            "uptime_s": int(time.monotonic() - start_mono),
            "ve": "py",
        }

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

    @app.post("/ve")
    async def ve_envelope(req: Request) -> JSONResponse:
        try:
            body = await req.json()
        except Exception:
            return JSONResponse({"code": -2, "message": "invalid JSON"}, status_code=200)
        reply = await hub.handle_message(None, body)
        out = reply or {"code": 0}
        status = 202 if out.get("accepted") else 200
        return JSONResponse(out, status_code=status)

    def _http_norm_and_sep(raw_path: str) -> Tuple[str, str]:
        norm = "/".join(split_path(raw_path))
        key_sep = ":" if (":" in norm and "#" not in norm) else "#"
        return norm, key_sep

    @app.get("/at")
    @app.get("/at/{path:path}")
    async def ve_at_get(path: str = "") -> JSONResponse:
        root = root_getter()
        norm, key_sep = _http_norm_and_sep(path)
        node = root if not norm else root.find(norm, key_sep=key_sep)
        if node is None:
            return JSONResponse({"error": f"not found: {norm}"}, status_code=404)
        return JSONResponse(node.to_native(auto_ignore=True))

    @app.put("/at/{path:path}")
    @app.post("/at/{path:path}")
    async def ve_at_write(path: str, req: Request) -> Response:
        root = root_getter()
        norm, key_sep = _http_norm_and_sep(path)
        node = root if not norm else root.find(norm, key_sep=key_sep)
        if node is None:
            return JSONResponse({"error": "node not found"}, status_code=404)
        try:
            body = await req.json()
        except Exception:
            return JSONResponse({"error": "invalid json"}, status_code=400)
        flags = COPY_STRICT if req.method == "POST" else COPY_DEFAULT
        node.from_native(body, flags)
        return Response(status_code=200)

    @app.delete("/at/{path:path}")
    async def ve_at_delete(path: str) -> Response:
        root = root_getter()
        norm, key_sep = _http_norm_and_sep(path)
        if not norm:
            return JSONResponse({"error": "cannot delete root"}, status_code=403)
        target = root.find(norm, key_sep=key_sep)
        if target is None or target.parent() is None or target.parent().take(target) is None:
            return JSONResponse({"error": f"not found: {norm}"}, status_code=404)
        return Response(status_code=200)

    @app.post("/cmd/{name}")
    async def ve_cmd_post(name: str, req: Request, async_: Optional[str] = None) -> JSONResponse:
        raw_body = await req.body()
        if raw_body:
            try:
                params = await req.json()
            except Exception:
                return JSONResponse({"code": -2, "message": "bad request"}, status_code=200)
        else:
            params = {}
        if not isinstance(params, dict):
            params = {"args": params}
        q_async = req.query_params.get("async", async_ or "")
        is_async = q_async in ("1", "true", "True")
        reply = await hub.handle_message(None, {"cmd": name, "params": params, "async": is_async})
        out = reply or {"code": 0}
        status = 202 if out.get("accepted") else 200
        return JSONResponse(out, status_code=status)

    @app.get("/asset/{mount_path:path}")
    async def ve_asset_get(mount_path: str, compress: bool = False) -> Response:
        shard = assets.find(mount_path)
        if shard is None:
            return JSONResponse({"error": f"asset not found: {mount_path}"}, status_code=404)
        return Response(content=shard.to_bytes(compress=compress), media_type="application/octet-stream")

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
    """Create a standalone FastAPI app serving VE WS + HTTP endpoints."""
    from fastapi import FastAPI
    from fastapi.middleware.cors import CORSMiddleware

    root0 = root_getter()
    http_d = root0.at("ve/server/data/http")
    pre_cors = http_d.get("config/cors")
    eff_cors = cors if cors is not None else (pre_cors if isinstance(pre_cors, bool) else True)
    with batch():
        http_d.update("enable", True)
        http_d.at("config").update("cors", eff_cors)
        http_d.at("config").update("root", http_d.get("config/root") or "/")
        http_d.at("runtime").update("listening", True)

    app = FastAPI(title="VE Python Runtime", lifespan=lifespan)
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
    """Start standalone VE server (FastAPI + Uvicorn)."""
    import uvicorn

    http_d = global_data.root().at("ve/server/data/http")
    pre_host = http_d.get("config/host")
    pre_port = http_d.get("config/port")
    eff_host = host or (str(pre_host) if isinstance(pre_host, str) and pre_host else "127.0.0.1")
    eff_port = (
        port
        if port is not None
        else (int(pre_port) if isinstance(pre_port, int) and pre_port > 0 else 12000)
    )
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
