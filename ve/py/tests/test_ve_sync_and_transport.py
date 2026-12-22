"""Unit & integration tests for VE Python SyncHub, FastAPI adapter, Asset binary, and bubbling."""

from __future__ import annotations

from pathlib import Path
import sys

import pytest

PY_ROOT = Path(__file__).resolve().parents[1]
if str(PY_ROOT) not in sys.path:
    sys.path.insert(0, str(PY_ROOT))

from ve import Asset, COPY_STRICT, Data, asset, batch, cmd, create_app, d, data, schema  # noqa: E402
from ve.sync import SyncHub  # noqa: E402


def test_unified_bin_schema_and_asset_with_gzip_and_checksum() -> None:
    src = Data("unified", "root-val")
    for i in range(20):
        n = src.append(f"node_{i}")
        n.at("score").set(i * 3.5)
        n.at("title").set(f"item_{i}")
    src.append("dup").set(100)
    src.append("dup").set(200)
    src.append("_hidden").set(999)
    src.at("meta/list").set([1, "two", True, {"k": 2.5}])
    src.at("meta/bytes").set(b"\x00\x01\xfe\xff")

    # 1. Uncompressed schema("bin") -> magic "VEBN" -> directly readable by Asset.from_bytes!
    raw = schema.from_data("bin", src, auto_ignore=True, compress=False, checksum=True)
    assert raw[:4] == b"VEBN"
    a_raw = Asset.from_bytes(raw)
    assert a_raw.get() == "root-val"
    assert a_raw.find("_hidden") is None
    assert a_raw.at("node_19/score").get() == 19 * 3.5
    assert a_raw.at("dup#1").get() == 200
    assert a_raw.at("meta/list").get() == [1, "two", True, {"k": 2.5}]
    assert a_raw.at("meta/bytes").get() == b"\x00\x01\xfe\xff"

    # 2. Compressed schema("bin", compress=True) -> GZIP magic (1F 8B) -> auto-detected by both Asset and schema!
    gz = schema.from_data("bin", src, auto_ignore=True, compress=True, checksum=True)
    assert gz[:2] == b"\x1f\x8b"
    assert len(gz) < len(raw)

    a_gz = Asset.from_bytes(gz)
    assert a_gz.at("node_15/title").get() == "item_15"

    dst = Data("dst")
    assert schema.to_data("bin", dst, gz, COPY_STRICT) is True
    assert dst.get() == "root-val"
    assert dst.at("dup#1").get() == 200

    # 3. Asset.to_bytes(compress=True) -> schema.to_data("bin")
    a_repacked_gz = a_raw.to_bytes(compress=True, checksum=True)
    assert a_repacked_gz[:2] == b"\x1f\x8b"
    dst2 = Data("dst2")
    assert schema.to_data("bin", dst2, a_repacked_gz, COPY_STRICT) is True
    assert dst2.at("meta/list").get() == [1, "two", True, {"k": 2.5}]

    # 4. Corrupted checksum is rejected cleanly without mutating target Data
    corrupted = bytearray(raw)
    corrupted[-1] ^= 0xFF
    dst.at("marker").set(777)
    assert schema.to_data("bin", dst, bytes(corrupted)) is False
    assert dst.at("marker").get() == 777
    with pytest.raises(ValueError):
        Asset.from_bytes(bytes(corrupted))


def test_fastapi_http_and_ws_adapter() -> None:
    from fastapi.testclient import TestClient

    data.reset()
    asset.unmount_all()
    cmd.clear()

    d("robot/mode").set("idle")
    d("robot/joints").from_native([{"pos": 0.1}, {"pos": 0.2}])

    @cmd.reg("robot.set_mode", desc="Switch robot mode")
    def set_mode(mode: str) -> dict:
        d("robot/mode").set(mode)
        return {"mode": mode}

    shard = Asset.from_native({"name": "arm6", "dof": 6})
    asset.mount("hw/arm", shard)

    hub = SyncHub()
    app = create_app(hub)
    client = TestClient(app)

    # /health
    assert client.get("/health").json()["status"] == "ok"

    # /at read & write
    assert client.get("/at/robot/mode").json() == "idle"
    assert client.put("/at/robot/speed", json=1.5).status_code == 200
    assert d("robot/speed").get() == 1.5

    # /cmd/<name>
    res = client.post("/cmd/robot.set_mode", json={"mode": "auto"}).json()
    assert res["code"] == 0
    assert res["data"] == {"mode": "auto"}
    assert d("robot/mode").get() == "auto"

    # /ve envelope
    env = client.post("/ve", json={"op": "get", "id": 1, "params": {"path": "robot/mode"}}).json()
    assert env == {"id": 1, "code": 0, "data": {"value": "auto"}}

    cmds = client.post("/ve", json={"op": "commands", "id": 2}).json()
    assert any(c["name"] == "robot.set_mode" for c in cmds["data"]["commands"])

    # /asset binary endpoint roundtrip (raw VEBN + ?compress=true GZIP auto-detect)
    raw = client.get("/asset/hw/arm").content
    assert raw[:4] == b"VEBN"
    reloaded = Asset.from_bytes(raw)
    assert reloaded.get("name") == "arm6"
    assert reloaded.get("dof") == 6

    raw_gz = client.get("/asset/hw/arm?compress=true").content
    assert raw_gz[:2] == b"\x1f\x8b"
    reloaded_gz = Asset.from_bytes(raw_gz)
    assert reloaded_gz.get("name") == "arm6"
    assert reloaded_gz.get("dof") == 6

    # WebSocket subscribe + live delta push via Data bubbling
    with client.websocket_connect("/ws") as ws:
        # First message is cmd.sync
        first = ws.receive_json()
        assert first["event"] == "cmd.sync"
        assert any(c["name"] == "robot.set_mode" for c in first["commands"])

        ws.send_json({"op": "subscribe", "id": 10, "params": {"path": "robot", "immediate": True}})
        sub_reply = ws.receive_json()
        assert sub_reply["id"] == 10
        assert sub_reply["code"] == 0
        assert "wire" in sub_reply["data"]

        # Mutate in batch -> expect a single coalesced data.batch push
        with batch():
            d("robot/joints/#0/pos").set(0.99)
            d("robot/joints/#1/pos").set(1.23)

        push = ws.receive_json()
        assert push["event"] == "data.batch"
        assert len(push["ops"]) == 2
        assert push["ops"][0]["path"] == "robot/joints/#0/pos"
        assert push["ops"][0]["value"] == 0.99


def test_encapsulation_and_awaitable_once() -> None:
    import asyncio
    from ve import DATA_ADDED, Asset, a, asset, cmd, d, data

    data.reset()
    cmd.clear()
    asset.unmount_all()

    # 1. Command registration does not pollute d().ls() with '_ve'
    cmd.reg("demo.ping", lambda: "pong", desc="Ping")
    assert d().ls() == []
    assert cmd.list() == ["demo.ping"]

    # 2. Internal wire / remote sync methods are not exposed on public surfaces
    node = d("sensor/temp")
    assert not hasattr(node, "to_wire_tree")
    assert not hasattr(Data, "from_wire_tree")
    assert not hasattr(node, "then")
    assert not hasattr(cmd, "reg_remote")
    assert not hasattr(cmd, "unreg_remote")
    assert not hasattr(cmd, "clear_remote_origin")
    assert not hasattr(asset, "get_shard")

    # 3. Virtual mount directories & awaitable once()
    asset.mount("knowledge/law", Asset.from_native({"宪法": "1982"}, "法律"))
    asset.mount("knowledge/taxonomy", Asset.from_native({"动物界": 1}, "分类"))
    assert a().ls() == ["knowledge"]
    assert a("knowledge").ls() == ["law", "taxonomy"]
    assert a("knoledge") is None

    async def _exercise_once() -> None:
        fut_chg = node.once()
        asyncio.get_running_loop().call_soon(lambda: node.set(36.8))
        ev = await fut_chg
        assert ev.value == 36.8

        items = d("items")
        fut_add = items.once(DATA_ADDED)
        asyncio.get_running_loop().call_soon(lambda: items.append("item1").set(7))
        add_ev = await fut_add
        assert add_ev.key == "item1"

    asyncio.run(_exercise_once())
    asset.unmount_all()
