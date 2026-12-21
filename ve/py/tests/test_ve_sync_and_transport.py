"""Unit & integration tests for VE Python SyncHub, FastAPI adapter, Asset binary, and bubbling."""

from __future__ import annotations

from pathlib import Path
import sys

import pytest

PY_ROOT = Path(__file__).resolve().parents[1]
if str(PY_ROOT) not in sys.path:
    sys.path.insert(0, str(PY_ROOT))

from ve import Asset, asset, batch, cmd, create_app, d, data  # noqa: E402
from ve.sync import SyncHub  # noqa: E402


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

    # /asset binary endpoint roundtrip
    raw = client.get("/asset/hw/arm").content
    reloaded = Asset.from_bytes(raw)
    assert reloaded.get("name") == "arm6"
    assert reloaded.get("dof") == 6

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
