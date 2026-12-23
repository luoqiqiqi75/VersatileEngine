"""VE Python backend: Pure Data + Asset + Command (zero Pydantic DTOs, zero REST/WS boilerplate).

Implements the exact same Telemetry & Task Console as traditional/backend.py:
  - 500 devices x 10 metrics (5,500+ fields)
  - Dynamic task queue (start / progress / cancel / remove)
  - Editable system config (gain / mode)
  - Static read-only model catalog (Asset)
  - 50-leaf burst updates + reverse server->client toast notification
  - Bonus: full live HTTP/WS/curl observability (/d, /a, /cmd, /data, /asset, /command, /ve) for free
"""

from __future__ import annotations

import asyncio
from pathlib import Path
import sys

PY_ROOT = Path(__file__).resolve().parents[3] / "ve" / "py"
if str(PY_ROOT) not in sys.path:
    sys.path.insert(0, str(PY_ROOT))

import ve  # noqa: E402
from ve import Asset, asset, batch, cmd, d  # noqa: E402


def init_data(device_count: int = 500, fields: int = 10) -> None:
    with batch():
        d("system/status").set("running")
        d("system/tick").set(0)
        d("config/gain").set(1.0)
        d("config/mode").set("auto")
        devs = d("devices")
        for i in range(device_count):
            dev = devs.at(f"dev_{i:04d}")
            dev.set(f"device-{i}")
            for f in range(fields):
                dev.at(f"m{f}").set(round(i * 0.1 + f, 3))

    asset.mount(
        "catalog",
        Asset.from_native(
            {
                "version": "3.0.0",
                "models": {
                    "arm6": {"dof": 6, "max_payload_kg": 10.5, "active": True},
                    "arm7": {"dof": 7, "max_payload_kg": 15.0, "active": True},
                },
            },
            name="catalog",
        ),
    )


@cmd.reg("task.start", desc="Start a new task")
async def task_start(id: str, title: str) -> dict:
    with batch():
        t = d(f"tasks/{id}")
        t.set("running")
        t.set("title", title)
        t.set("progress", 0.0)
    return {"id": id}


@cmd.reg("task.cancel", desc="Cancel an active task")
async def task_cancel(id: str) -> dict:
    t = d(f"tasks/{id}", False)
    if t is None:
        return {"ok": False, "error": "task not found"}
    t.set("canceled")
    return {"id": id}


@cmd.reg("task.remove", desc="Remove a task")
async def task_remove(id: str) -> dict:
    return {"removed": d("tasks").remove(id)}


@cmd.reg("sim.burst", desc="Update K leaf metrics in one batched delta")
async def sim_burst(count: int = 50, tick: int = 1) -> dict:
    with batch():
        d("system/tick").set(tick)
        for i in range(count):
            d(f"devices/dev_{i:04d}/m0").set(float(tick * 100 + i))
    return {"updated": count, "tick": tick}


@cmd.reg("sim.notify", desc="Invoke frontend ui.toast command directly")
async def sim_notify(msg: str) -> dict:
    res = await cmd.run("ui.toast", {"msg": msg})
    return {"ok": res.is_success(), "from_js": res.data}


async def main() -> None:
    port = int(sys.argv[1]) if len(sys.argv) > 1 else 12292
    devices = int(sys.argv[2]) if len(sys.argv) > 2 else 500
    init_data(devices, 10)
    print(f"READY port={port} kind=ve devices={devices}", flush=True)
    await ve.serve(host="127.0.0.1", port=port, log_level="error")


if __name__ == "__main__":
    asyncio.run(main())
