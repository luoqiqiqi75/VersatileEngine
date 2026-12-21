"""Plain Neural Playground Backend — Standard FastAPI + Pydantic + REST + WebSocket.

Implements the EXACT same features and serves the EXACT same UI as backend_ve.py,
using standard open-source FastAPI + WebSocket patterns (for apples-to-apples comparison).

Run:
    uv run --with fastapi --with uvicorn --with websockets python ve/benchmark/nn_visualizer/backend_plain.py
Open: http://127.0.0.1:12451
"""

from __future__ import annotations

import asyncio
from contextlib import asynccontextmanager
from pathlib import Path
import random
import sys
from typing import Any, Dict, List, Set

from fastapi import FastAPI, HTTPException, WebSocket, WebSocketDisconnect
from fastapi.middleware.cors import CORSMiddleware
from fastapi.responses import FileResponse
from fastapi.staticfiles import StaticFiles
from pydantic import BaseModel

HERE = Path(__file__).resolve().parent
if str(HERE) not in sys.path:
    sys.path.insert(0, str(HERE))

from mlp import TinyMLP, make_datasets  # noqa: E402


# --- 1. Pydantic request DTOs ---


class StepReq(BaseModel):
    steps: int = 3


class LrReq(BaseModel):
    lr: float


class ArchReq(BaseModel):
    layers: List[int]


class DatasetReq(BaseModel):
    name: str


# --- 2. Manual WebSocket connection manager ---


class WsManager:
    def __init__(self) -> None:
        self.clients: Set[WebSocket] = set()
        self.milestone_acks: Dict[str, asyncio.Future[Dict[str, Any]]] = {}

    async def connect(self, ws: WebSocket) -> None:
        await ws.accept()
        self.clients.add(ws)

    def disconnect(self, ws: WebSocket) -> None:
        self.clients.discard(ws)

    async def broadcast(self, msg: Dict[str, Any]) -> None:
        dead: List[WebSocket] = []
        for ws in list(self.clients):
            try:
                await ws.send_json(msg)
            except Exception:
                dead.append(ws)
        for ws in dead:
            self.clients.discard(ws)


# --- 3. Application state + manual serialization ---


class PlainTrainer:
    def __init__(self) -> None:
        self.datasets = make_datasets()
        self.status = "paused"
        self.dataset = "spiral"
        self.lr = 0.04
        self.epoch = 0
        self.loss = 0.693
        self.accuracy = 0.5
        self.history: List[List[float]] = []
        self.milestone_sent = False
        self.mlp = TinyMLP([2, 6, 6, 1])
        self.boundary = self.mlp.boundary_grid()

    def serialize_net(self) -> Dict[str, Any]:
        layers = []
        for l_idx, n_cnt in enumerate(self.mlp.arch):
            neurons = []
            for n_idx in range(n_cnt):
                bias = 0.0 if l_idx == 0 else self.mlp.biases[l_idx - 1][n_idx]
                grad = 0.0 if l_idx == 0 else self.mlp.last_b_grads[l_idx - 1][n_idx]
                neurons.append(
                    {
                        "act": round(self.mlp.last_acts[l_idx][n_idx], 3),
                        "bias": round(bias, 3),
                        "grad": round(grad, 4),
                    }
                )
            layers.append(neurons)

        edges = []
        for l_idx, W in enumerate(self.mlp.weights):
            for j, row in enumerate(W):
                for i, w in enumerate(row):
                    edges.append(
                        {
                            "from_l": l_idx,
                            "from_n": i,
                            "to_l": l_idx + 1,
                            "to_n": j,
                            "w": round(w, 4),
                            "grad": round(self.mlp.last_w_grads[l_idx][j][i], 4),
                        }
                    )
        return {"layers": layers, "edges": edges}

    def snapshot(self) -> Dict[str, Any]:
        return {
            "status": self.status,
            "epoch": self.epoch,
            "loss": self.loss,
            "accuracy": self.accuracy,
            "lr": self.lr,
            "dataset": self.dataset,
            "arch": list(self.mlp.arch),
            "history": list(self.history),
            "boundary": self.boundary,
            "net": self.serialize_net(),
        }

    async def step(self, steps: int = 3) -> Dict[str, Any]:
        loss, acc = 0.0, 0.0
        for _ in range(steps):
            loss, acc = self.mlp.step(self.datasets[self.dataset], self.lr)
        self.epoch += steps
        self.loss = round(loss, 4)
        self.accuracy = round(acc, 4)
        self.history = (self.history + [[self.epoch, self.loss, self.accuracy]])[-160:]
        self.boundary = self.mlp.boundary_grid()

        await ws_mgr.broadcast(
            {
                "type": "train_tick",
                "epoch": self.epoch,
                "loss": self.loss,
                "accuracy": self.accuracy,
                "history": self.history,
                "boundary": self.boundary,
                "net": self.serialize_net(),
            }
        )

        if acc >= 0.95 and not self.milestone_sent and ws_mgr.clients:
            self.milestone_sent = True
            await ws_mgr.broadcast(
                {
                    "type": "milestone",
                    "epoch": self.epoch,
                    "accuracy": self.accuracy,
                    "dataset": self.dataset,
                }
            )
        return {"epoch": self.epoch, "loss": self.loss, "accuracy": self.accuracy}

    async def reset(self, arch: List[int] | None = None, dataset: str | None = None) -> None:
        if dataset is not None:
            self.dataset = dataset
        self.mlp = TinyMLP(arch or self.mlp.arch, seed=random.randint(1, 9999))
        self.epoch = 0
        self.loss = 0.693
        self.accuracy = 0.5
        self.history = []
        self.milestone_sent = False
        self.boundary = self.mlp.boundary_grid()
        await ws_mgr.broadcast({"type": "snapshot", "data": self.snapshot()})


trainer = PlainTrainer()
ws_mgr = WsManager()


async def training_loop() -> None:
    while True:
        if trainer.status == "running":
            await trainer.step(3)
        await asyncio.sleep(0.05)


@asynccontextmanager
async def lifespan(_app: FastAPI):
    task = asyncio.create_task(training_loop())
    try:
        yield
    finally:
        task.cancel()


app = FastAPI(title="Plain Neural Playground", lifespan=lifespan)
app.add_middleware(CORSMiddleware, allow_origins=["*"], allow_methods=["*"], allow_headers=["*"])
app.mount("/static", StaticFiles(directory=str(HERE / "frontend")), name="static")


# --- 4. Hand-written REST routes for every state read & action ---


@app.get("/health")
async def health():
    return {"status": "ok", "kind": "plain"}


@app.get("/")
async def index():
    return FileResponse(str(HERE / "frontend" / "index.html"))


@app.get("/app.js")
async def app_js():
    return FileResponse(str(HERE / "frontend" / "app_plain.js"), media_type="application/javascript")


@app.get("/api/snapshot")
async def get_snapshot():
    return trainer.snapshot()


@app.get("/api/datasets")
async def get_datasets():
    return trainer.datasets


@app.post("/api/train/start")
async def api_start():
    trainer.status = "running"
    await ws_mgr.broadcast({"type": "status", "status": "running"})
    return {"status": "running"}


@app.post("/api/train/pause")
async def api_pause():
    trainer.status = "paused"
    await ws_mgr.broadcast({"type": "status", "status": "paused"})
    return {"status": "paused"}


@app.post("/api/train/step")
async def api_step(req: StepReq):
    return await trainer.step(max(1, min(req.steps, 50)))


@app.post("/api/train/reset")
async def api_reset():
    await trainer.reset()
    return {"epoch": 0, "arch": trainer.mlp.arch}


@app.put("/api/train/lr")
async def api_lr(req: LrReq):
    trainer.lr = req.lr
    await ws_mgr.broadcast({"type": "lr", "lr": trainer.lr})
    return {"lr": trainer.lr}


@app.post("/api/net/arch")
async def api_arch(req: ArchReq):
    cleaned = [2] + [max(1, min(12, int(n))) for n in req.layers[1:-1]] + [1]
    await trainer.reset(arch=cleaned if len(cleaned) >= 3 else [2, 6, 1])
    return {"arch": trainer.mlp.arch}


@app.post("/api/dataset/select")
async def api_dataset(req: DatasetReq):
    if req.name not in trainer.datasets:
        raise HTTPException(status_code=400, detail=f"unknown dataset: {req.name}")
    await trainer.reset(dataset=req.name)
    return {"dataset": req.name}


# --- 5. Custom WebSocket handler ---


@app.websocket("/ws")
async def ws_endpoint(ws: WebSocket):
    await ws_mgr.connect(ws)
    try:
        await ws.send_json({"type": "snapshot", "data": trainer.snapshot()})
        while True:
            msg = await ws.receive_json()
            if msg.get("type") == "set_lr":
                trainer.lr = float(msg["lr"])
                await ws_mgr.broadcast({"type": "lr", "lr": trainer.lr})
    except WebSocketDisconnect:
        ws_mgr.disconnect(ws)


async def main() -> None:
    import uvicorn

    port = int(sys.argv[1]) if len(sys.argv) > 1 else 12451
    print(f"READY kind=plain url=http://127.0.0.1:{port} ws=ws://127.0.0.1:{port}/ws", flush=True)
    await uvicorn.Server(uvicorn.Config(app, host="127.0.0.1", port=port, log_level="warning")).serve()


if __name__ == "__main__":
    asyncio.run(main())
