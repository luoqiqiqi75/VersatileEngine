"""Swappable FastAPI + Uvicorn transport adapter for VE Python.

Isolated from ve.data / ve.asset / ve.command / ve.sync so the server backend
can be replaced (e.g. aiohttp, bare ASGI, custom transport) without touching core.
"""

import asyncio
import uuid
from typing import Any, Dict, Optional, Set

from ..asset import AssetMountTable, asset as global_asset
from ..command import CommandRegistry, command as global_command
from ..data import COPY_DEFAULT, COPY_STRICT, Data, data as global_data, split_path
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
    ws_path: str = "/ws",
) -> Any:
    """Attach VE WS + HTTP (/ve, /at, /cmd, /asset, /health) endpoints to a FastAPI app."""
    from fastapi import Request, Response, WebSocket, WebSocketDisconnect
    from fastapi.responses import JSONResponse

    @app.get("/health")
    async def ve_health() -> Dict[str, Any]:
        return {"status": "ok", "ve": "py"}

    @app.websocket(ws_path)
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
                # Fast-path replies/events inline so reverse-RPC futures resolve immediately;
                # dispatch command/request execution concurrently to allow bidirectional nested RPC.
                if "cmd" in msg or "batch" in msg:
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
        body = await req.json()
        reply = await hub.handle_message(None, body)
        return JSONResponse(reply or {"code": 0})

    @app.get("/at")
    @app.get("/at/{path:path}")
    async def ve_at_get(path: str = "") -> JSONResponse:
        root = root_getter()
        norm = "/".join(split_path(path))
        node = root if not norm else root.find(norm)
        if node is None:
            return JSONResponse({"error": f"not found: {norm}"}, status_code=404)
        return JSONResponse(node.to_native(auto_ignore=True))

    @app.put("/at/{path:path}")
    @app.post("/at/{path:path}")
    async def ve_at_write(path: str, req: Request) -> Response:
        root = root_getter()
        norm = "/".join(split_path(path))
        node = root if not norm else root.at(norm)
        body = await req.json()
        flags = COPY_STRICT if req.method == "POST" else COPY_DEFAULT
        node.from_native(body, flags)
        return Response(status_code=200)

    @app.delete("/at/{path:path}")
    async def ve_at_delete(path: str) -> Response:
        root = root_getter()
        norm = "/".join(split_path(path))
        if not root.erase(norm):
            return JSONResponse({"error": f"not found: {norm}"}, status_code=404)
        return Response(status_code=200)

    @app.post("/cmd/{name}")
    async def ve_cmd_post(name: str, req: Request) -> JSONResponse:
        try:
            params = await req.json()
        except Exception:
            params = {}
        if not isinstance(params, dict):
            params = {"args": params}
        res = await registry.run(name, params)
        return JSONResponse(res.to_dict())

    @app.get("/asset/{mount_path:path}")
    async def ve_asset_get(mount_path: str, compress: bool = False) -> Response:
        shard = assets.get_shard(mount_path)
        if shard is None:
            shard = assets.find(mount_path)
        if shard is None:
            return JSONResponse({"error": f"asset not found: {mount_path}"}, status_code=404)
        return Response(content=shard.to_bytes(compress=compress), media_type="application/octet-stream")

    return app


def create_app(
    hub: SyncHub = default_hub,
    *,
    cors: bool = True,
    lifespan: Any = None,
    root_getter=global_data.root,
    assets: AssetMountTable = global_asset,
    registry: CommandRegistry = global_command,
) -> Any:
    """Create a standalone FastAPI app serving VE WS + HTTP endpoints."""
    from fastapi import FastAPI
    from fastapi.middleware.cors import CORSMiddleware

    app = FastAPI(title="VE Python Runtime", lifespan=lifespan)
    if cors:
        app.add_middleware(
            CORSMiddleware,
            allow_origins=["*"],
            allow_credentials=True,
            allow_methods=["*"],
            allow_headers=["*"],
        )
    return attach_to(app, hub, root_getter=root_getter, assets=assets, registry=registry)


async def serve(
    host: str = "127.0.0.1",
    port: int = 12100,
    hub: SyncHub = default_hub,
    log_level: str = "warning",
) -> None:
    """Start standalone VE server (FastAPI + Uvicorn)."""
    import uvicorn

    app = create_app(hub)
    config = uvicorn.Config(app, host=host, port=port, log_level=log_level)
    server = uvicorn.Server(config)
    await server.serve()
