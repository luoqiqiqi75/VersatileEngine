"""Python VE proof server: 5,000+ Data nodes, read-only Asset shard, and Envelope v2.1 Commands."""

from __future__ import annotations

import asyncio
from pathlib import Path
import sys

PY_ROOT = Path(__file__).resolve().parents[2] / "ve" / "py"
if str(PY_ROOT) not in sys.path:
    sys.path.insert(0, str(PY_ROOT))

import ve  # noqa: E402
from ve import Asset, asset, batch, cmd, d  # noqa: E402


def seed_large_tree(device_count: int = 500, fields_per_device: int = 10) -> int:
    """Populate a large realistic nested Data tree (~5,500+ nodes)."""
    with batch():
        d("system/status").set("running")
        d("system/tick").set(0)
        d("config/gain").set(1.0)
        d("tasks")
        devs = d("devices")
        for i in range(device_count):
            dev = devs.at(f"dev_{i:04d}")
            dev.set(f"device-{i}")
            for f in range(fields_per_device):
                dev.at(f"m{f}").set(round(i * 0.1 + f, 3))
    return device_count * (fields_per_device + 1) + 5


def seed_readonly_asset() -> None:
    """Mount a read-only Asset shard served via /asset/catalog as unified VE bin."""
    shard = Asset.from_native(
        {
            "version": "3.0.0",
            "models": {
                "arm6": {"dof": 6, "max_payload_kg": 10.5, "active": True},
                "arm7": {"dof": 7, "max_payload_kg": 15.0, "active": True},
            },
        },
        name="catalog",
    )
    asset.mount("catalog", shard)


def register_commands() -> None:
    @cmd.reg("bench.burst", desc="Batch update K leaf nodes")
    async def bench_burst(count: int = 50, tick: int = 1) -> dict:
        with batch():
            for i in range(count):
                d(f"devices/dev_{i:04d}/m0").set(tick * 100 + i)
            d("system/tick").set(tick)
        return {"updated": count, "tick": tick}

    @cmd.reg("task.add", desc="Add a task entry and explicitly trigger tasks container")
    async def task_add(id: str, title: str) -> dict:
        with batch():
            t = d(f"tasks/{id}")
            t.set("running")
            t.set("title", title)
            t.set("progress", 0.0)
            d("tasks").trigger()
        return {"id": id}

    @cmd.reg("task.remove", desc="Remove a task entry and explicitly trigger tasks container")
    async def task_remove(id: str) -> dict:
        ok = d("tasks").remove(id)
        if ok:
            d("tasks").trigger()
        return {"removed": ok}

    @cmd.reg("cmd.demo_mutate", desc="Dynamically add/update/remove a runtime command")
    async def demo_mutate(action: str, name: str = "dynamic.ping") -> dict:
        if action == "reg":
            cmd.reg(name, lambda: {"v": 1}, desc="dynamic v1")
        elif action == "update":
            cmd.update(name, lambda: {"v": 2}, desc="dynamic v2")
        elif action == "unreg":
            cmd.unreg(name)
        return {"action": action, "name": name, "has": cmd.has(name)}

    @cmd.reg("job.compute", desc="Async background job demonstrating Envelope v2.1 async: true")
    async def job_compute(x: int = 21) -> dict:
        await asyncio.sleep(0.03)
        return {"result": x * 2}


async def main() -> None:
    port = int(sys.argv[1]) if len(sys.argv) > 1 else 12199
    devices = int(sys.argv[2]) if len(sys.argv) > 2 else 500
    total_nodes = seed_large_tree(devices, 10)
    seed_readonly_asset()
    register_commands()
    print(f"READY port={port} nodes={total_nodes}", flush=True)
    await ve.serve(host="127.0.0.1", port=port, log_level="error")


if __name__ == "__main__":
    asyncio.run(main())
