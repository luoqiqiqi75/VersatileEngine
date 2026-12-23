"""VE Neural Playground Backend — Pure Data / Asset / Command (Zero DTOs, Zero REST/WS glue).

Run:
    uv run --with fastapi --with uvicorn --with websockets python example/nn_visualizer/backend_ve.py
Open: http://127.0.0.1:12450
"""

from __future__ import annotations

import asyncio
from contextlib import asynccontextmanager
from pathlib import Path
import random
import sys
from typing import Dict, List

HERE = Path(__file__).resolve().parent
REPO_ROOT = HERE.parents[1]
PY_ROOT = REPO_ROOT / "ve" / "py"
for p in (str(HERE), str(PY_ROOT)):
    if p not in sys.path:
        sys.path.insert(0, p)

from mlp import TinyMLP, make_datasets  # noqa: E402
from ve import Asset, Data, asset, batch, cmd, create_app, d  # noqa: E402


class Trainer:
    def __init__(self) -> None:
        self.datasets = make_datasets()
        ds_root = Data("datasets")
        for name, pts in self.datasets.items():
            ds_root.at(name).set(pts)
        asset.mount("datasets", Asset.from_data(ds_root))
        self.mlp = TinyMLP([2, 6, 6, 1])
        self.history: List[List[float]] = []
        self.milestone_sent = False
        self.reset(arch=[2, 6, 6, 1], dataset="spiral")
        d("train/status").set("paused")
        d("train/lr").set(0.04)

    def _rebuild_net(self) -> None:
        layers = d("net/layers")
        layers.clear()
        for l_idx, n_cnt in enumerate(self.mlp.arch):
            l_node = Data("", n_cnt)
            for n_idx in range(n_cnt):
                bias = 0.0 if l_idx == 0 else self.mlp.biases[l_idx - 1][n_idx]
                n_node = Data("")
                n_node.set("act", 0.0).set("bias", round(bias, 3)).set("grad", 0.0)
                l_node.insert(n_node)
            layers.insert(l_node)

        edges = d("net/edges")
        edges.clear()
        for l_idx, W in enumerate(self.mlp.weights):
            for j, row in enumerate(W):
                for i, w in enumerate(row):
                    e = Data("")
                    e.set("from_l", l_idx).set("from_n", i).set("to_l", l_idx + 1).set("to_n", j).set(
                        "w", round(w, 4)
                    ).set("grad", 0.0)
                    edges.insert(e)

    def _sync_net(self) -> None:
        layers = d("net/layers")
        for l_idx, n_cnt in enumerate(self.mlp.arch):
            l_node = layers.child(l_idx)
            for n_idx in range(n_cnt):
                n_node = l_node.child(n_idx)
                bias = 0.0 if l_idx == 0 else self.mlp.biases[l_idx - 1][n_idx]
                grad = 0.0 if l_idx == 0 else self.mlp.last_b_grads[l_idx - 1][n_idx]
                n_node.update("act", round(self.mlp.last_acts[l_idx][n_idx], 3))
                n_node.update("bias", round(bias, 3))
                n_node.update("grad", round(grad, 4))

        edges = d("net/edges")
        idx = 0
        for l_idx, W in enumerate(self.mlp.weights):
            for j, row in enumerate(W):
                for i, w in enumerate(row):
                    e = edges.child(idx)
                    e.update("w", round(w, 4))
                    e.update("grad", round(self.mlp.last_w_grads[l_idx][j][i], 4))
                    idx += 1

    async def step(self, steps: int = 3) -> Dict[str, float]:
        ds = str(d("train/dataset").get() or "spiral")
        lr = float(d("train/lr").get() or 0.04)
        loss, acc = 0.0, 0.0
        for _ in range(steps):
            loss, acc = self.mlp.step(self.datasets[ds], lr)

        epoch = int(d("train/epoch").get() or 0) + steps
        self.history = (self.history + [[epoch, round(loss, 4), round(acc, 4)]])[-160:]

        with batch():
            d("train/epoch").set(epoch)
            d("train/loss").set(round(loss, 4))
            d("train/accuracy").set(round(acc, 4))
            d("train/history").set(list(self.history))
            self._sync_net()
            d("net").trigger()
            d("train/boundary").set(self.mlp.boundary_grid())
            if acc >= 0.95 and not self.milestone_sent:
                self.milestone_sent = True
                d("train/milestone").set({"epoch": epoch, "accuracy": round(acc, 4), "dataset": ds})

        return {"epoch": epoch, "loss": round(loss, 4), "accuracy": round(acc, 4)}

    def reset(self, arch: List[int] | None = None, dataset: str | None = None) -> None:
        self.mlp = TinyMLP(arch or self.mlp.arch, seed=random.randint(1, 9999))
        self.history = []
        self.milestone_sent = False
        with batch():
            if dataset is not None:
                d("train/dataset").set(dataset)
            d("train/epoch").set(0)
            d("train/loss").set(0.693)
            d("train/accuracy").set(0.5)
            d("train/arch").set(list(self.mlp.arch))
            d("train/history").set([])
            d("train/milestone").set(None)
            self._rebuild_net()
            d("net").trigger()
            d("train/boundary").set(self.mlp.boundary_grid())


trainer = Trainer()

cmd.reg("train.start", lambda: (d("train/status").set("running"), {"status": "running"})[1], desc="Start training")
cmd.reg("train.pause", lambda: (d("train/status").set("paused"), {"status": "paused"})[1], desc="Pause training")
cmd.reg("train.step", lambda steps=3: trainer.step(max(1, min(int(steps), 50))), desc="Run N epochs")
cmd.reg("train.reset", lambda: (trainer.reset(), {"epoch": 0, "arch": trainer.mlp.arch})[1], desc="Reset weights")


@cmd.reg("net.set_arch", desc="Reshape hidden layers")
def cmd_set_arch(layers: List[int]) -> dict:
    cleaned = [2] + [max(1, min(12, int(n))) for n in layers[1:-1]] + [1]
    trainer.reset(arch=cleaned if len(cleaned) >= 3 else [2, 6, 1])
    return {"arch": trainer.mlp.arch}


@cmd.reg("dataset.select", desc="Switch dataset: spiral | circle | xor")
def cmd_dataset(name: str) -> dict:
    if name not in trainer.datasets:
        return {"ok": False, "error": f"unknown dataset: {name}"}
    trainer.reset(dataset=name)
    return {"dataset": name}


async def training_loop() -> None:
    while True:
        if d("train/status").get() == "running":
            await trainer.step(3)
        await asyncio.sleep(0.05)


@asynccontextmanager
async def lifespan(_app):
    task = asyncio.create_task(training_loop())
    try:
        yield
    finally:
        task.cancel()


def build_app():
    from fastapi.responses import FileResponse
    from fastapi.staticfiles import StaticFiles

    app = create_app(lifespan=lifespan)
    app.mount("/ve-js", StaticFiles(directory=str(REPO_ROOT / "ve" / "js" / "ve" / "dist")), name="ve-js")
    app.mount("/static", StaticFiles(directory=str(HERE / "frontend")), name="static")

    @app.get("/")
    async def index():
        return FileResponse(str(HERE / "frontend" / "index.html"))

    @app.get("/app.js")
    async def app_js():
        return FileResponse(str(HERE / "frontend" / "app_ve.js"), media_type="application/javascript")

    return app


async def main() -> None:
    import uvicorn

    port = int(sys.argv[1]) if len(sys.argv) > 1 else 12450
    print(f"READY kind=ve url=http://127.0.0.1:{port} ws=ws://127.0.0.1:{port}/ws", flush=True)
    await uvicorn.Server(uvicorn.Config(build_app(), host="127.0.0.1", port=port, log_level="warning")).serve()


if __name__ == "__main__":
    asyncio.run(main())
