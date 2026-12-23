"""Unified VE Benchmark & Comparison Suite Server.

Launches BOTH the VE runtime (WS /ws + /at + /cmd + /ve + /asset) AND the Plain
FastAPI+WS baseline (/plain/ws + /plain/*) in one process so the interactive
browser dashboard can run all 6 comparison suites with a single command.

Run:
    uv run --with fastapi --with uvicorn --with websockets python ve/benchmark/suite/server.py
Open: http://127.0.0.1:12480
"""

from __future__ import annotations

import asyncio
from contextlib import asynccontextmanager
from pathlib import Path
import random
import sys
import time
import tracemalloc
from typing import Any, Dict, List, Set

from fastapi import Request, Response, WebSocket, WebSocketDisconnect
from fastapi.responses import FileResponse, JSONResponse
from fastapi.staticfiles import StaticFiles

HERE = Path(__file__).resolve().parent
PY_ROOT = HERE.parents[1] / "py"
if str(PY_ROOT) not in sys.path:
    sys.path.insert(0, str(PY_ROOT))

from ve import Asset, CommandRegistry, Data, asset, batch, cmd, create_app, d, schema  # noqa: E402


# ============================================================================
# 1. Seed shared datasets for cross-process & lazy-subscription benchmarks
# ============================================================================

plain_devices: Dict[str, Dict[str, Any]] = {}
plain_ws_clients: Set[WebSocket] = set()


def seed_bench_trees() -> None:
    # 500 devices x 10 fields = 5,500+ nodes for Suite 3 (VE vs Plain high-freq sync)
    with batch():
        devs = d("bench/devices")
        devs.clear()
        for i in range(500):
            dev_id = f"dev_{i:04d}"
            dev_node = Data(dev_id, f"device-{i}")
            plain_m: Dict[str, float] = {}
            for f in range(10):
                val = round(i * 0.1 + f, 3)
                dev_node.at(f"m{f}").set(val)
                plain_m[f"m{f}"] = val
            devs.insert(dev_node)
            plain_devices[dev_id] = {"name": f"device-{i}", "metrics": plain_m}
        d("bench/tick").set(0)
        d("collab/val").set(0)
        d("reconnect/counter").set(0)

    # 10,000 nodes (100 groups x 100 items) for Suite 5a (Lazy subtree subscription)
    with batch():
        big = d("big")
        big.clear()
        for g in range(100):
            gn = Data(f"g{g:02d}")
            for j in range(100):
                gn.at(f"k{j:02d}").set(g * 100 + j)
            big.insert(gn)

    # Lossless cross-language BinS sample (value + children + overlap + anonymous + bytes)
    sample = Data("interop")
    sample.set("root-value")
    sample.at("temp").set(36.5)
    sample.append("item").set("first")
    sample.append("item").set("second")
    sample.append("").set("anon0")
    sample.at("raw").set(b"\x01\x02\x03\xfe\xff")
    d("interop_src").clear()
    d("interop_src").copy(sample)

    # Read-only Asset shard
    asset.mount("bench_catalog", Asset.from_native({"version": "3.0.0", "count": 500}))


# ============================================================================
# 2. VE Commands for Browser-Triggered Benchmarks
# ============================================================================


def _find_dict_path(d_obj: Dict[str, Any], path: str) -> Any:
    cur: Any = d_obj
    for seg in path.split("/"):
        if seg:
            cur = cur.get(seg)
            if cur is None:
                return None
    return cur


@cmd.reg("bench.py_data", desc="Python Data CRUD + Events + Memory: dict / ObservableDict vs ve.Data vs ve.Asset")
def cmd_py_data(node_count: int = 20000) -> Dict[str, Any]:
    n = max(2000, min(int(node_count), 60000))
    groups = max(10, int(n ** 0.5))
    per_group = n // groups
    actual_n = groups * per_group
    rng = random.Random(42)
    sample_pairs = [(f"g{rng.randrange(groups)}", f"k{rng.randrange(per_group)}") for _ in range(30000)]
    sample_paths = [f"{g}/{k}" for g, k in sample_pairs]

    # --- 1. Python native dict (Create / Read / Update / Delete) ---
    tracemalloc.start()
    t0 = time.perf_counter()
    py_dict: Dict[str, Dict[str, float]] = {}
    for g in range(groups):
        sub: Dict[str, float] = {}
        for k in range(per_group):
            sub[f"k{k}"] = float(g * per_group + k)
        py_dict[f"g{g}"] = sub
    dict_build_ms = (time.perf_counter() - t0) * 1000
    _cur, dict_mem_bytes = tracemalloc.get_traced_memory()
    tracemalloc.stop()

    t0 = time.perf_counter()
    acc = 0.0
    for g, k in sample_pairs:
        acc += py_dict[g][k]
    dict_direct_ms = (time.perf_counter() - t0) * 1000

    t0 = time.perf_counter()
    for p in sample_paths:
        acc += _find_dict_path(py_dict, p)
    dict_path_ms = (time.perf_counter() - t0) * 1000

    t0 = time.perf_counter()
    for i, (g, k) in enumerate(sample_pairs[:20000]):
        py_dict[g][k] = float(i)
    dict_write_ms = (time.perf_counter() - t0) * 1000

    # Hand-rolled Python ObservableTree (manual event bubbling on update)
    obs_hits = 0

    def obs_cb(_path: str, _val: float) -> None:
        nonlocal obs_hits
        obs_hits += 1

    obs_listeners = [obs_cb]
    t0 = time.perf_counter()
    for i, (g, k) in enumerate(sample_pairs[:20000]):
        nv = float(i + 100000)
        if py_dict[g][k] != nv:
            py_dict[g][k] = nv
            p_str = f"{g}/{k}"
            for fn in obs_listeners:
                fn(p_str, nv)
    dict_obs_write_ms = (time.perf_counter() - t0) * 1000

    # Insert & Delete 2,000 items on dict
    t0 = time.perf_counter()
    for i in range(2000):
        py_dict["g0"][f"tmp_{i}"] = float(i)
    dict_insert_ms = (time.perf_counter() - t0) * 1000

    t0 = time.perf_counter()
    for i in range(2000):
        del py_dict["g0"][f"tmp_{i}"]
    dict_delete_ms = (time.perf_counter() - t0) * 1000

    # --- 2. VE Data (Create / Read / Update / Events / Delete) ---
    tracemalloc.start()
    t0 = time.perf_counter()
    root = Data("")
    for g in range(groups):
        gn = Data(f"g{g}")
        for k in range(per_group):
            gn.insert(Data(f"k{k}", float(g * per_group + k)))
        root.insert(gn)
    ve_build_ms = (time.perf_counter() - t0) * 1000
    _cur, ve_mem_bytes = tracemalloc.get_traced_memory()
    tracemalloc.stop()

    t0 = time.perf_counter()
    acc2 = 0.0
    for g, k in sample_pairs:
        acc2 += root.child(g).child(k).get()
    ve_direct_ms = (time.perf_counter() - t0) * 1000

    t0 = time.perf_counter()
    for p in sample_paths:
        acc2 += root.find(p).get()
    ve_path_ms = (time.perf_counter() - t0) * 1000

    cached_leaves = [root.find(p) for p in sample_paths[:20000]]
    t0 = time.perf_counter()
    for i, leaf in enumerate(cached_leaves):
        leaf.update(float(i))
    ve_write_ms = (time.perf_counter() - t0) * 1000

    bubble_hits = 0

    def on_bubble(_ev) -> None:
        nonlocal bubble_hits
        bubble_hits += 1

    root.watch_all(True, 2)
    unsub = root.on_activated(on_bubble)
    t0 = time.perf_counter()
    for i, leaf in enumerate(cached_leaves):
        leaf.update(float(i + 100000))
    ve_bubble_ms = (time.perf_counter() - t0) * 1000
    unsub()
    root.watch_all(False, 2)

    # Dynamic Insert & Delete 2,000 nodes with on_added / on_removed
    g0 = root.child("g0")
    added_hits = 0
    removed_hits = 0
    u_add = g0.on_added(lambda _e: _inc_add())
    u_rem = g0.on_removed(lambda _e: _inc_rem())

    def _inc_add() -> None:
        nonlocal added_hits
        added_hits += 1

    def _inc_rem() -> None:
        nonlocal removed_hits
        removed_hits += 1

    tmp_nodes = [Data(f"tmp_{i}", float(i)) for i in range(2000)]
    t0 = time.perf_counter()
    for nd in tmp_nodes:
        g0.insert(nd)
    ve_insert_ms = (time.perf_counter() - t0) * 1000

    t0 = time.perf_counter()
    for nd in tmp_nodes:
        g0.remove(nd)
    ve_delete_ms = (time.perf_counter() - t0) * 1000
    u_add()
    u_rem()

    # Silent delete (no signal / no bubbling)
    tmp_nodes2 = [Data(f"tmp_{i}", float(i)) for i in range(2000)]
    g0.silent(True)
    for nd in tmp_nodes2:
        g0.insert(nd)
    t0 = time.perf_counter()
    for nd in reversed(tmp_nodes2):
        g0.remove(nd)
    ve_delete_silent_ms = (time.perf_counter() - t0) * 1000
    g0.silent(False)

    # --- 3. VE Asset (Read-only + Binary + Small-node 3000x6 verification) ---
    tracemalloc.start()
    t0 = time.perf_counter()
    shard = Asset.from_data(root)
    asset_build_ms = (time.perf_counter() - t0) * 1000
    _cur, asset_mem_bytes = tracemalloc.get_traced_memory()
    tracemalloc.stop()

    t0 = time.perf_counter()
    acc3 = 0.0
    for g, k in sample_pairs:
        acc3 += shard.child(g).child(k).get()
    asset_direct_ms = (time.perf_counter() - t0) * 1000

    t0 = time.perf_counter()
    for p in sample_paths:
        acc3 += shard.find(p).get()
    asset_path_ms = (time.perf_counter() - t0) * 1000

    t0 = time.perf_counter()
    raw = shard.to_bytes()
    reloaded = Asset.from_bytes(raw)
    asset_roundtrip_ms = (time.perf_counter() - t0) * 1000

    # Small-node realistic tree (3,000 devices x 6 fields = 21,001 nodes; <=12 zero-dict optimization)
    sm_fields = ("temp", "volt", "curr", "rpm", "load", "ok")
    tracemalloc.start()
    t0 = time.perf_counter()
    sm_dict = {f"d{i}": {f: float(i) for f in sm_fields} for i in range(3000)}
    sm_dict_build_ms = (time.perf_counter() - t0) * 1000
    _cur, sm_dict_mem = tracemalloc.get_traced_memory()
    tracemalloc.stop()

    tracemalloc.start()
    t0 = time.perf_counter()
    sm_asset = Asset(
        "",
        None,
        tuple(
            Asset(f"d{i}", None, tuple(Asset(f, float(i), ()) for f in sm_fields))
            for i in range(3000)
        ),
    )
    sm_asset_build_ms = (time.perf_counter() - t0) * 1000
    _cur, sm_asset_mem = tracemalloc.get_traced_memory()
    tracemalloc.stop()

    assert reloaded.find(sample_paths[0]) is not None
    assert sm_dict["d0"]["temp"] == 0.0 and sm_asset.find("d0/temp").get() == 0.0
    assert acc >= 0 and acc2 >= 0 and acc3 >= 0

    return {
        "nodes": actual_n,
        "lookups": len(sample_paths),
        "writes": len(cached_leaves),
        "crud_count": 2000,
        "dict": {
            "build_ms": round(dict_build_ms, 2),
            "insert_ms": round(dict_insert_ms, 2),
            "delete_ms": round(dict_delete_ms, 2),
            "direct_ms": round(dict_direct_ms, 2),
            "path_ms": round(dict_path_ms, 2),
            "write_ms": round(dict_write_ms, 2),
            "obs_write_ms": round(dict_obs_write_ms, 2),
            "obs_hits": obs_hits,
            "mem_mb": round(dict_mem_bytes / (1024 * 1024), 2),
        },
        "ve_data": {
            "build_ms": round(ve_build_ms, 2),
            "insert_ms": round(ve_insert_ms, 2),
            "delete_ms": round(ve_delete_ms, 2),
            "delete_silent_ms": round(ve_delete_silent_ms, 2),
            "added_hits": added_hits,
            "removed_hits": removed_hits,
            "direct_ms": round(ve_direct_ms, 2),
            "path_ms": round(ve_path_ms, 2),
            "write_cached_ms": round(ve_write_ms, 2),
            "write_bubble_ms": round(ve_bubble_ms, 2),
            "bubble_hits": bubble_hits,
            "mem_mb": round(ve_mem_bytes / (1024 * 1024), 2),
        },
        "ve_asset": {
            "build_ms": round(asset_build_ms, 2),
            "direct_ms": round(asset_direct_ms, 2),
            "path_ms": round(asset_path_ms, 2),
            "roundtrip_ms": round(asset_roundtrip_ms, 2),
            "bytes_kb": round(len(raw) / 1024, 1),
            "mem_mb": round(asset_mem_bytes / (1024 * 1024), 2),
        },
        "small_node_3000x6": {
            "dict_build_ms": round(sm_dict_build_ms, 2),
            "dict_mem_mb": round(sm_dict_mem / (1024 * 1024), 2),
            "asset_build_ms": round(sm_asset_build_ms, 2),
            "asset_mem_mb": round(sm_asset_mem / (1024 * 1024), 2),
        },
    }


@cmd.reg("bench.py_cmd", desc="Python Command CRUD & Execution benchmark: hand-rolled router vs ve.CommandRegistry")
async def cmd_py_cmd(cmd_count: int = 1000, calls: int = 20000) -> Dict[str, Any]:
    n_cmd = max(100, min(int(cmd_count), 5000))
    n_calls = max(1000, min(int(calls), 50000))

    # --- 1. Plain hand-written Python Command Router ---
    class PlainRouter:
        def __init__(self) -> None:
            self._handlers: Dict[str, Any] = {}
            self._descs: Dict[str, str] = {}

        def reg(self, name: str, fn: Any, desc: str = "") -> None:
            self._handlers[name] = fn
            self._descs[name] = desc

        def update(self, name: str, fn: Any, desc: str = "") -> bool:
            if name not in self._handlers:
                return False
            self._handlers[name] = fn
            if desc:
                self._descs[name] = desc
            return True

        def unreg(self, name: str) -> bool:
            self._descs.pop(name, None)
            return self._handlers.pop(name, None) is not None

        async def run(self, name: str, params: Dict[str, Any]) -> Dict[str, Any]:
            fn = self._handlers.get(name)
            if fn is None:
                return {"ok": False, "error": f"unknown: {name}"}
            try:
                res = fn(**params)
                if asyncio.iscoroutine(res):
                    res = await res
                return {"ok": True, "data": res}
            except Exception as exc:
                return {"ok": False, "error": str(exc)}

    pr = PlainRouter()
    t0 = time.perf_counter()
    for i in range(n_cmd):
        pr.reg(f"op.{i}", lambda a=0, b=0: a + b, f"op {i}")
    plain_reg_ms = (time.perf_counter() - t0) * 1000

    t0 = time.perf_counter()
    for i in range(n_cmd // 2):
        pr.update(f"op.{i}", lambda a=0, b=0: a * 2 + b, f"op v2 {i}")
    plain_upd_ms = (time.perf_counter() - t0) * 1000

    t0 = time.perf_counter()
    p_sum = 0
    for i in range(n_calls):
        r = await pr.run(f"op.{i % n_cmd}", {"a": i, "b": 1})
        p_sum += r["data"]
    plain_run_ms = (time.perf_counter() - t0) * 1000

    t0 = time.perf_counter()
    for i in range(n_cmd // 2):
        pr.unreg(f"op.{i}")
    plain_unreg_ms = (time.perf_counter() - t0) * 1000

    # --- 2. VE CommandRegistry ---
    local_root = Data("")
    vr = CommandRegistry(lambda: local_root)
    t0 = time.perf_counter()
    for i in range(n_cmd):
        vr.reg(f"op.{i}", lambda a=0, b=0: a + b, desc=f"op {i}")
    ve_reg_ms = (time.perf_counter() - t0) * 1000

    t0 = time.perf_counter()
    for i in range(n_cmd // 2):
        vr.update(f"op.{i}", lambda a=0, b=0: a * 2 + b, desc=f"op v2 {i}")
    ve_upd_ms = (time.perf_counter() - t0) * 1000

    t0 = time.perf_counter()
    v_sum = 0
    for i in range(n_calls):
        r = await vr.run(f"op.{i % n_cmd}", {"a": i, "b": 1})
        v_sum += r.data
    ve_run_ms = (time.perf_counter() - t0) * 1000

    # Error isolation check
    vr.reg("op.boom", lambda: (_ for _ in ()).throw(ValueError("bad input")))
    err_res = await vr.run("op.boom")
    err_isolated = (not err_res.is_success()) and ("bad input" in err_res.message)

    t0 = time.perf_counter()
    for i in range(n_cmd // 2):
        vr.unreg(f"op.{i}")
    ve_unreg_ms = (time.perf_counter() - t0) * 1000

    assert p_sum == v_sum and err_isolated
    return {
        "cmd_count": n_cmd,
        "calls": n_calls,
        "err_isolated": err_isolated,
        "plain": {
            "reg_ms": round(plain_reg_ms, 2),
            "update_ms": round(plain_upd_ms, 2),
            "run_ms": round(plain_run_ms, 2),
            "ops_per_sec": int(n_calls / max(0.0001, plain_run_ms / 1000)),
            "unreg_ms": round(plain_unreg_ms, 2),
        },
        "ve": {
            "reg_ms": round(ve_reg_ms, 2),
            "update_ms": round(ve_upd_ms, 2),
            "run_ms": round(ve_run_ms, 2),
            "ops_per_sec": int(n_calls / max(0.0001, ve_run_ms / 1000)),
            "unreg_ms": round(ve_unreg_ms, 2),
        },
    }


@cmd.reg("bench.rpc_echo", desc="Minimal RPC echo for JS->Py roundtrip latency comparison")
async def cmd_rpc_echo(seq: int = 0, payload: str = "ping") -> Dict[str, Any]:
    return {"seq": seq, "echo": payload}


@cmd.reg("bench.ve_burst", desc="Mutate K leaves in bench/devices via VE batched bubbling delta")
async def cmd_ve_burst(count: int = 50, tick: int = 1) -> Dict[str, Any]:
    with batch():
        d("bench/tick").set(tick)
        for i in range(count):
            d(f"bench/devices/dev_{i:04d}/m0").set(float(tick * 100 + i))
    return {"tick": tick, "updated": count}


@cmd.reg("bench.reconnect_bump", desc="Mutate reconnect/counter while a client is disconnected")
async def cmd_reconnect_bump(value: int = 1) -> Dict[str, Any]:
    d("reconnect/counter").set(value)
    return {"value": value}


@cmd.reg("bench.cmd_crud", desc="Dynamically reg/update/unreg a command to verify live sync")
async def cmd_crud(action: str, name: str = "bench.dyn_echo") -> Dict[str, Any]:
    if action == "reg":
        cmd.reg(name, lambda x=1: {"version": 1, "x": x}, desc="Dynamic v1")
    elif action == "update":
        cmd.update(name, lambda x=1: {"version": 2, "x": int(x) * 10}, desc="Dynamic v2")
    elif action == "unreg":
        cmd.unreg(name)
    return {"action": action, "name": name, "has": cmd.has(name)}


@cmd.reg("bench.reverse_rpc", desc="Python backend invokes frontend bench.client_ping command")
async def cmd_reverse_rpc(payload: str = "hello-from-python") -> Dict[str, Any]:
    res = await cmd.run("bench.client_ping", {"payload": payload})
    return {"ok": res.is_success(), "from_js": res.data, "message": res.message}


# ============================================================================
# 3. FastAPI App (VE endpoints + Plain FastAPI baseline on same port)
# ============================================================================


@asynccontextmanager
async def lifespan(_app):
    seed_bench_trees()
    yield


def build_app():
    app = create_app(lifespan=lifespan)

    @app.middleware("http")
    async def no_cache_static(request: Request, call_next):
        resp = await call_next(request)
        if request.url.path == "/" or request.url.path.startswith(("/static/", "/ve-js/")):
            resp.headers["Cache-Control"] = "no-store, no-cache, must-revalidate, max-age=0"
            resp.headers["Pragma"] = "no-cache"
        return resp

    app.mount("/ve-js", StaticFiles(directory=str(HERE.parents[1] / "js" / "ve" / "dist")), name="ve-js")
    app.mount("/static", StaticFiles(directory=str(HERE / "frontend")), name="static")

    @app.get("/")
    async def index():
        return FileResponse(str(HERE / "frontend" / "index.html"))

    # --- Cross-language BinS endpoint (C++ BinS-compatible MessagePack) ---
    @app.get("/bench/bins")
    async def bench_bins():
        raw = schema.from_data("bin", d("interop_src"))
        return Response(content=raw, media_type="application/octet-stream")

    # --- Plain FastAPI + WS baseline endpoints (for Suite 3 direct comparison) ---
    @app.get("/plain/snapshot")
    async def plain_snapshot():
        return JSONResponse({"tick": 0, "devices": plain_devices})

    @app.post("/plain/rpc_echo")
    async def plain_rpc_echo(req: Request):
        body = await req.json()
        return JSONResponse({"seq": int(body.get("seq", 0)), "echo": str(body.get("payload", "ping"))})

    @app.post("/plain/burst")
    async def plain_burst(req: Request):
        body = await req.json()
        count = int(body.get("count", 50))
        tick = int(body.get("tick", 1))
        mode = body.get("mode", "snapshot")
        changes: Dict[str, float] = {}
        for i in range(count):
            dev_id = f"dev_{i:04d}"
            val = float(tick * 100 + i)
            plain_devices[dev_id]["metrics"]["m0"] = val
            changes[dev_id] = val

        msg = (
            {"type": "snapshot", "tick": tick, "devices": plain_devices}
            if mode == "snapshot"
            else {"type": "delta", "tick": tick, "changes": changes}
        )
        dead: List[WebSocket] = []
        for ws in list(plain_ws_clients):
            try:
                await ws.send_json(msg)
            except Exception:
                dead.append(ws)
        for ws in dead:
            plain_ws_clients.discard(ws)
        return JSONResponse({"tick": tick, "updated": count})

    @app.websocket("/plain/ws")
    async def plain_ws(ws: WebSocket):
        await ws.accept()
        plain_ws_clients.add(ws)
        try:
            while True:
                await ws.receive_text()
        except WebSocketDisconnect:
            plain_ws_clients.discard(ws)

    return app


async def main() -> None:
    import uvicorn

    port = int(sys.argv[1]) if len(sys.argv) > 1 else 12480
    print(f"READY url=http://127.0.0.1:{port} ws=ws://127.0.0.1:{port}/ws", flush=True)
    await uvicorn.Server(uvicorn.Config(build_app(), host="127.0.0.1", port=port, log_level="warning")).serve()


if __name__ == "__main__":
    asyncio.run(main())
