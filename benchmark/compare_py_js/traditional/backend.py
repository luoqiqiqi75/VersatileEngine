"""Traditional Python backend: FastAPI + Pydantic + REST + WebSocket broadcast.

Implements the exact same Telemetry & Task Console as ve_app/backend.py:
  - 500 devices x 10 metrics (5,500+ fields)
  - Dynamic task queue (start / progress / cancel / remove)
  - Editable system config (gain / mode)
  - Static read-only model catalog
  - 50-leaf burst updates + reverse server->client toast notification
"""

from __future__ import annotations

import asyncio
import sys
from typing import Any, Dict, List, Optional, Set

from fastapi import FastAPI, HTTPException, WebSocket, WebSocketDisconnect
from fastapi.middleware.cors import CORSMiddleware
from pydantic import BaseModel
import uvicorn

# --- 1. Pydantic DTOs (must be kept in sync with frontend TS interfaces) ---


class TaskCreateReq(BaseModel):
    id: str
    title: str


class TaskItem(BaseModel):
    id: str
    title: str
    status: str
    progress: float


class ConfigUpdateReq(BaseModel):
    gain: Optional[float] = None
    mode: Optional[str] = None


class BurstReq(BaseModel):
    count: int = 50
    tick: int = 1
    mode: str = "delta"  # "delta" or "snapshot"


class NotifyReq(BaseModel):
    msg: str


# --- 2. Scattered in-memory state dicts ---


class AppState:
    def __init__(self, device_count: int = 500, fields: int = 10) -> None:
        self.status: str = "running"
        self.tick: int = 0
        self.config: Dict[str, Any] = {"gain": 1.0, "mode": "auto"}
        self.devices: Dict[str, Dict[str, Any]] = {}
        for i in range(device_count):
            dev_id = f"dev_{i:04d}"
            metrics = {f"m{f}": round(i * 0.1 + f, 3) for f in range(fields)}
            self.devices[dev_id] = {"name": f"device-{i}", "metrics": metrics}
        self.tasks: Dict[str, Dict[str, Any]] = {}
        self.catalog: Dict[str, Any] = {
            "version": "3.0.0",
            "models": {
                "arm6": {"dof": 6, "max_payload_kg": 10.5, "active": True},
                "arm7": {"dof": 7, "max_payload_kg": 15.0, "active": True},
            },
        }


# --- 3. Manual WebSocket connection manager & broadcast glue ---


class ConnectionManager:
    def __init__(self) -> None:
        self.active: Set[WebSocket] = set()
        self.toast_acks: Dict[str, asyncio.Future[Dict[str, Any]]] = {}

    async def connect(self, ws: WebSocket) -> None:
        await ws.accept()
        self.active.add(ws)

    def disconnect(self, ws: WebSocket) -> None:
        self.active.discard(ws)

    async def broadcast(self, payload: Dict[str, Any]) -> None:
        dead: List[WebSocket] = []
        for ws in list(self.active):
            try:
                await ws.send_json(payload)
            except Exception:
                dead.append(ws)
        for ws in dead:
            self.active.discard(ws)


state = AppState()
ws_mgr = ConnectionManager()

app = FastAPI(title="Traditional Telemetry Console")
app.add_middleware(
    CORSMiddleware,
    allow_origins=["*"],
    allow_methods=["*"],
    allow_headers=["*"],
)


# --- 4. Hand-written REST routes for every state slice & action ---


@app.get("/health")
async def health() -> Dict[str, Any]:
    return {"status": "ok", "kind": "traditional"}


@app.get("/api/snapshot")
async def get_snapshot() -> Dict[str, Any]:
    return {
        "status": state.status,
        "tick": state.tick,
        "config": state.config,
        "devices": state.devices,
        "tasks": state.tasks,
    }


@app.get("/api/catalog")
async def get_catalog() -> Dict[str, Any]:
    return state.catalog


@app.post("/api/tasks")
async def start_task(req: TaskCreateReq) -> Dict[str, Any]:
    task = {"id": req.id, "title": req.title, "status": "running", "progress": 0.0}
    state.tasks[req.id] = task
    await ws_mgr.broadcast({"type": "task_added", "task": task})
    return {"ok": True, "task": task}


@app.post("/api/tasks/{task_id}/cancel")
async def cancel_task(task_id: str) -> Dict[str, Any]:
    task = state.tasks.get(task_id)
    if not task:
        raise HTTPException(status_code=404, detail="task not found")
    task["status"] = "canceled"
    await ws_mgr.broadcast({"type": "task_updated", "task": task})
    return {"ok": True, "id": task_id}


@app.delete("/api/tasks/{task_id}")
async def remove_task(task_id: str) -> Dict[str, Any]:
    existed = state.tasks.pop(task_id, None) is not None
    if existed:
        await ws_mgr.broadcast({"type": "task_removed", "id": task_id})
    return {"ok": True, "removed": existed}


@app.put("/api/config")
async def update_config(req: ConfigUpdateReq) -> Dict[str, Any]:
    if req.gain is not None:
        state.config["gain"] = req.gain
    if req.mode is not None:
        state.config["mode"] = req.mode
    await ws_mgr.broadcast({"type": "config_updated", "config": state.config})
    return {"ok": True, "config": state.config}


@app.post("/api/sim/burst")
async def sim_burst(req: BurstReq) -> Dict[str, Any]:
    state.tick = req.tick
    changes: Dict[str, float] = {}
    for i in range(req.count):
        dev_id = f"dev_{i:04d}"
        val = float(req.tick * 100 + i)
        state.devices[dev_id]["metrics"]["m0"] = val
        changes[dev_id] = val

    if req.mode == "snapshot":
        await ws_mgr.broadcast(
            {
                "type": "full_snapshot",
                "tick": state.tick,
                "devices": state.devices,
            }
        )
    else:
        await ws_mgr.broadcast(
            {
                "type": "metrics_delta",
                "tick": state.tick,
                "changes": changes,
            }
        )
    return {"ok": True, "updated": req.count, "tick": req.tick}


@app.post("/api/sim/notify")
async def sim_notify(req: NotifyReq) -> Dict[str, Any]:
    req_id = f"toast_{id(req)}"
    fut: asyncio.Future[Dict[str, Any]] = asyncio.get_running_loop().create_future()
    ws_mgr.toast_acks[req_id] = fut
    await ws_mgr.broadcast({"type": "ui_toast", "req_id": req_id, "msg": req.msg})
    try:
        ack = await asyncio.wait_for(fut, timeout=5.0)
        return {"ok": True, "from_js": ack}
    except asyncio.TimeoutError:
        ws_mgr.toast_acks.pop(req_id, None)
        return {"ok": False, "error": "timeout"}


# --- 5. Custom WebSocket endpoint with hand-rolled message routing ---


@app.websocket("/ws")
async def ws_endpoint(ws: WebSocket) -> None:
    await ws_mgr.connect(ws)
    try:
        while True:
            msg = await ws.receive_json()
            msg_type = msg.get("type")
            if msg_type == "config_set":
                if "gain" in msg:
                    state.config["gain"] = msg["gain"]
                if "mode" in msg:
                    state.config["mode"] = msg["mode"]
                await ws_mgr.broadcast({"type": "config_updated", "config": state.config})
            elif msg_type == "ui_toast_ack":
                fut = ws_mgr.toast_acks.pop(msg.get("req_id", ""), None)
                if fut and not fut.done():
                    fut.set_result(msg.get("data", {}))
    except WebSocketDisconnect:
        ws_mgr.disconnect(ws)


async def main() -> None:
    port = int(sys.argv[1]) if len(sys.argv) > 1 else 12291
    devices = int(sys.argv[2]) if len(sys.argv) > 2 else 500
    global state
    state = AppState(devices, 10)
    print(f"READY port={port} kind=traditional devices={devices}", flush=True)
    config = uvicorn.Config(app, host="127.0.0.1", port=port, log_level="error")
    await uvicorn.Server(config).serve()


if __name__ == "__main__":
    asyncio.run(main())
