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

    # /health minimal fields (status + uptime_s) + extra tolerant fields
    health = client.get("/health").json()
    assert health["status"] == "ok"
    assert isinstance(health["uptime_s"], int) and health["uptime_s"] >= 0

    # /d (GET read-only, never creates) & /data (GET / PUT / POST / DELETE, supports `:` HTTP_KEY_SEP)
    assert client.get("/d/robot/mode").json() == "idle"
    assert client.get("/d/robot/nonexistent").status_code == 404
    assert d("robot/nonexistent", False) is None
    assert client.post("/d/robot/mode", json="bad").status_code == 405

    assert client.put("/data/robot/speed", json=1.5).status_code == 200
    assert d("robot/speed").get() == 1.5
    assert client.get("/data/robot/speed").json() == 1.5

    d("robot/items").append("tag").set("first")
    d("robot/items").append("tag").set("second")
    assert client.get("/d/robot/items/tag:0").json() == "first"
    assert client.get("/d/robot/items/tag:1").json() == "second"
    assert client.put("/data/robot/items/tag:1", json="second-updated").status_code == 200
    assert d("robot/items/tag#1").get() == "second-updated"

    assert client.post("/data/robot/tmp", json={"a": 1, "b": 2}).status_code == 200
    assert client.post("/data/robot/tmp", json={"a": 9}).status_code == 200
    assert d("robot/tmp/b", False) is None
    assert client.delete("/data/robot/tmp").status_code == 200
    assert client.get("/d/robot/tmp").status_code == 404

    # /cmd (GET read-only list & describe) & /command (GET + POST sync & ?async=1)
    assert any(c["name"] == "robot.set_mode" for c in client.get("/cmd").json()["data"]["commands"])
    assert client.get("/cmd/robot.set_mode").json()["data"]["name"] == "robot.set_mode"
    assert client.get("/cmd/nonexistent").status_code == 404
    assert client.post("/cmd/robot.set_mode", json={"mode": "auto"}).status_code == 405

    assert client.get("/command/robot.set_mode").json()["data"]["name"] == "robot.set_mode"
    res = client.post("/command/robot.set_mode", json={"mode": "auto"}).json()
    assert res["code"] == 0
    assert res["data"] == {"mode": "auto"}
    assert d("robot/mode").get() == "auto"

    async_http = client.post("/command/robot.set_mode?async=1", json={"mode": "manual"})
    assert async_http.status_code == 202
    assert async_http.json() == {"code": 0, "accepted": True}

    # /ve envelope: get, commands, children (item#0 + meta type), export (xml/md), flat batch, extra fields tolerated
    env = client.post(
        "/ve",
        json={"op": "get", "id": 1, "params": {"path": "robot/speed"}, "extra_unused": 123},
    ).json()
    assert env == {"id": 1, "code": 0, "data": {"value": 1.5}}

    cmds = client.post("/ve", json={"op": "commands", "id": 2}).json()
    assert any(c["name"] == "robot.set_mode" for c in cmds["data"]["commands"])

    ch_rep = client.post(
        "/ve",
        json={"op": "children", "id": 3, "params": {"path": "robot/items", "value": True, "meta": True}},
    ).json()
    assert ch_rep["data"]["children"] == [
        {"key": "tag#0", "value": "first", "type": "String", "count": 0},
        {"key": "tag#1", "value": "second-updated", "type": "String", "count": 0},
    ]

    xml_rep = client.post(
        "/ve",
        json={"op": "pull", "id": 4, "params": {"path": "robot/items", "format": "xml"}},
    ).json()
    assert xml_rep["code"] == 0
    assert xml_rep["data"]["format"] == "xml"
    assert "<tag>first</tag>" in xml_rep["data"]["text"]

    bin_err = client.post(
        "/ve",
        json={"op": "pull", "id": 5, "params": {"path": "robot", "format": "bin"}},
    ).json()
    assert bin_err["code"] < 0

    batch_rep = client.post(
        "/ve",
        json={
            "id": 6,
            "batch": [
                {"op": "get", "params": {"path": "robot/speed"}},
                {"op": "meta", "params": {"path": "robot/items"}},
            ],
        },
    ).json()
    assert batch_rep == {
        "id": 6,
        "code": 0,
        "data": [{"value": 1.5}, {"type": "Null", "count": 2}],
    }

    # /a (GET read-only JSON / ?format=bin) & /asset (GET default .bin / PUT / POST / DELETE)
    assert client.get("/a").json() == ["hw/arm"]
    assert client.get("/a/hw/arm").json() == {"name": "arm6", "dof": 6}
    assert client.get("/a/hw/arm/dof").json() == 6
    assert client.get("/a/hw/arm?format=bin").content[:4] == b"VEBN"
    assert client.post("/a/hw/arm", json={"x": 1}).status_code == 405

    raw = client.get("/asset/hw/arm").content
    assert raw[:4] == b"VEBN"
    reloaded = Asset.from_bytes(raw)
    assert reloaded.get("name") == "arm6"
    assert reloaded.get("dof") == 6
    assert client.get("/asset/hw/arm?format=json").json() == {"name": "arm6", "dof": 6}

    raw_gz = client.get("/asset/hw/arm?compress=true").content
    assert raw_gz[:2] == b"\x1f\x8b"
    reloaded_gz = Asset.from_bytes(raw_gz)
    assert reloaded_gz.get("name") == "arm6"
    assert reloaded_gz.get("dof") == 6

    # Upload new shard via PUT /asset/<mount> (both JSON and .bin) & DELETE /asset/<mount>
    assert client.put("/asset/hw/gripper", content=raw_gz).status_code == 200
    assert client.get("/a/hw/gripper/name").json() == "arm6"
    assert client.delete("/asset/hw/gripper").status_code == 200
    assert client.get("/a/hw/gripper").status_code == 404

    # WebSocket Envelope v2.2: exact-path subscribe (Option A) + data.changed + async two-stage reply
    with client.websocket_connect("/ws") as ws:
        ws.send_json({"op": "subscribe", "id": 10, "params": {"path": "robot/joints/#0/pos", "immediate": True}})
        sub_reply = ws.receive_json()
        assert sub_reply == {"id": 10, "code": 0, "data": 0.1}

        # Sibling mutation does NOT trigger robot/joints/#0/pos subscription (Option A exact-path!)
        d("robot/joints/#1/pos").set(1.23)
        d("robot/joints/#0/pos").set(0.99)

        push = ws.receive_json()
        assert push == {"event": "data.changed", "path": "robot/joints/#0/pos", "data": 0.99}

        # Async command over WS: immediate accepted frame followed by completion frame with same id
        ws.send_json({"cmd": "robot.set_mode", "id": 11, "async": True, "params": {"mode": "turbo"}})
        f1 = ws.receive_json()
        f2 = ws.receive_json()
        assert f1 == {"id": 11, "code": 0, "accepted": True}
        assert f2 == {"id": 11, "code": 0, "data": {"mode": "turbo"}}


def test_ve_system_tree_alignment_encapsulation_and_awaitable_once() -> None:
    import asyncio
    from ve import DATA_ADDED, Asset, Result, a, asset, cmd, d, data, version

    data.reset()
    cmd.clear()
    asset.unmount_all()

    # 1. C++-aligned ve/factory/cmd & ve/factory/version live on d("ve/...") (no _ve!)
    def ping(x: int = 1) -> int:
        return x

    cmd.reg("demo.ping", ping, desc="Ping command", usage="demo.ping [x]")
    assert d().ls() == ["ve"]
    assert d("_ve", False) is None
    assert d("ve/factory/cmd/demo/ping").get() == "local"
    assert d("ve/factory/cmd/demo/ping/instruction/description").get() == "Ping command"
    assert (
        d("ve/factory/cmd/demo/ping/instruction/input_schema/properties/x/type").get()
        == "integer"
    )

    # Live two-way truth: editing the Data node directly updates cmd.describe()!
    d("ve/factory/cmd/demo/ping/instruction/description").set("Updated in Python Data tree")
    assert cmd.describe("demo.ping")["description"] == "Updated in Python Data tree"

    version.reg("ve.core", 30000)
    assert d("ve/factory/version/ve/core").get() == 30000
    assert version.number("ve.core") == 30000
    assert version.check("ve.core", 30000) is True

    cmd.unreg("demo.ping")
    assert d("ve/factory/cmd/demo", False) is None

    # 2. Concise API surface (no mechanical at_key/at_path/find_key/reserve bloat) + root/parent(level)/cd
    assert Result.fail("not found", -3).code == -3
    assert Result.fail("not found", -3).message == "not found"
    assert Result.fail("bad", -5, {"k": 1}).data == {"k": 1}
    assert Result.accept("queued", 2).code == 2
    nav_shard = Asset.from_native({"a": 10, "b": {"sub": 25}, "c": 30}, "nav")
    assert nav_shard.first().name() == "a"
    assert nav_shard.last().name() == "c"
    assert nav_shard.first().next().name() == "b"
    assert nav_shard.last().prev().name() == "b"
    sub_asset = nav_shard.find("b/sub")
    assert sub_asset is not None
    assert sub_asset.root() is nav_shard
    assert sub_asset.parent(0) is sub_asset
    assert sub_asset.parent(1).name() == "b"
    assert sub_asset.parent() is sub_asset.parent(1)
    assert sub_asset.parent(2) is nav_shard
    assert sub_asset.parent(3) is None
    assert sub_asset.parent(-1) is None
    assert sub_asset.cd("..").name() == "b"
    assert sub_asset.cd("../..").cd("c").get() == 30
    assert sub_asset.cd("/a").get() == 10
    assert nav_shard.is_ancestor_of(sub_asset) is True
    assert not hasattr(nav_shard, "at_path")
    assert not hasattr(nav_shard, "at_key")
    assert not hasattr(nav_shard, "find_key")

    # 3. Internal wire / remote sync / C++-only shims are not exposed on public surfaces
    node = d("sensor/temp")
    assert node.root() is d()
    assert node.parent(0) is node
    assert node.parent(1) is d("sensor")
    assert node.parent(2) is d()
    assert node.cd("..") is d("sensor")
    assert node.cd("/sensor/temp") is node
    # `find` / `at` treat `..` as a literal child name
    dot_dot = d("sensor").at("..")
    assert dot_dot.name() == ".."
    assert d("sensor").find("..") is dot_dot
    d("sensor").rm(dot_dot)

    assert not hasattr(node, "at_path")
    assert not hasattr(node, "at_key")
    assert not hasattr(node, "find_key")
    assert not hasattr(node, "reserve")
    assert not hasattr(node, "to_wire_tree")
    assert not hasattr(Data, "from_wire_tree")
    assert not hasattr(node, "then")
    assert not hasattr(cmd, "reg_remote")
    assert not hasattr(cmd, "unreg_remote")
    assert not hasattr(cmd, "clear_remote_origin")
    assert not hasattr(cmd, "list")
    assert not hasattr(asset, "get_shard")

    # 3b. Batch insert, append(name, overlap), XML & Markdown schemas, search & cmd.batch
    list_root = Data("list_root")
    added_events = []
    list_root.on_added(lambda ev: added_events.append((ev.key, ev.overlap)))
    first_dup = list_root.append("item", 2)  # 1 + 2 = 3 items
    assert list_root.count("item") == 3
    assert list_root.child("item", 0) is first_dup
    assert list_root.key_of(first_dup) == "item#0"
    assert added_events == [("item#0", 2)]
    list_root.append(2)  # 1 + 2 = 3 anon items
    assert list_root.ls() == ["item#0", "item#1", "item#2", "#3", "#4", "#5"]
    assert list_root.count("") == 3
    assert list_root.count() == 6
    assert list_root.insert(Data("oob"), 99) is False
    assert list_root.insert(Data("oob"), -99) is False

    assert schema.formats() == ["bin", "json", "md", "xml"]
    xml_in = '<robot id="arm6"><joint name="j1">1.5</joint><joint name="j2">-0.5</joint></robot>'
    xml_node = Data("robot")
    assert schema.to_data("xml", xml_node, xml_in) is True
    assert xml_node.get("@id") == "arm6"
    assert xml_node.find("joint").get("@name") == "j1"
    assert xml_node.find("joint").get() == "1.5"
    assert xml_node.find("joint#1").get("@name") == "j2"
    xml_out = schema.from_data("xml", xml_node)
    xml_round = Data("robot")
    assert schema.to_data("xml", xml_round, xml_out) is True
    assert xml_round.find("joint#1").get() == "-0.5"

    html_node = Data("page")
    assert schema.to_data("xml", html_node, '<div><img src="a.png"><p>Hello</div>') is True
    assert html_node.find("img").get("@src") == "a.png"
    assert html_node.find("p").get() == "Hello"

    md_text = "\n".join(
        [
            "Preamble intro.",
            "",
            "# **Core** Engine",
            "Main body",
            "```",
            "# Not a heading",
            "```",
            "### Deep Jump",
            "Jumped body",
        ]
    )
    md_node = Data("doc")
    assert schema.to_data("md", md_node, md_text) is True
    assert md_node.get() == "Preamble intro."
    core_sec = md_node.child("Core Engine")
    assert core_sec is not None
    assert core_sec.get("_title") == "**Core** Engine"
    assert "# Not a heading" in core_sec.get()
    deep_sec = core_sec.child("Deep Jump")
    assert deep_sec is not None
    assert deep_sec.get("_level") == 3
    md_exported = schema.from_data("md", md_node)
    assert "# **Core** Engine" in md_exported
    assert "### Deep Jump" in md_exported

    d("cfg/http_port").set(8080)
    d("cfg/ws_port").set(12100)
    assert d().search("*_port", mode="glob") == ["cfg/http_port", "cfg/ws_port"]
    assert d().search("8080", target="value") == ["cfg/http_port"]
    assert nav_shard.search("sub", mode="exact") == ["b/sub"]

    cmd.reg("math.inc", lambda v=0: v + 1)
    batch_res = asyncio.run(
        cmd.batch(
            [
                ("math.inc", {"v": 10}),
                {"cmd": "search", "params": {"pattern": "*_port", "mode": "glob"}},
            ]
        )
    )
    assert batch_res[0].data == 11
    assert batch_res[1].data == {"matches": ["cfg/http_port", "cfg/ws_port"], "count": 2}
    cmd.unreg("math.inc")

    # 4. Virtual mount directories & awaitable once()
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

        from ve import DATA_REORDERED

        items.append("item2").set(8)
        fut_reord = items.once(DATA_REORDERED)
        asyncio.get_running_loop().call_soon(lambda: items.reorder(0, 1))
        reord_ev = await fut_reord
        assert reord_ev.signal == DATA_REORDERED
        assert reord_ev.op == "reorder"
        assert items.ls() == ["item2", "item1"]

    asyncio.run(_exercise_once())
    asset.unmount_all()


def test_sync_hub_reorder_op() -> None:
    import asyncio
    from ve import DATA_ADDED, DATA_REMOVED, DATA_REORDERED, Data
    from ve.sync import SyncHub

    root = Data("")
    lst = root.at("list")
    lst.append("a").set(1)
    lst.append("a").set(2)
    lst.append("b").set(3)
    lst.append("c").set(4)

    counts = {"add": 0, "rem": 0, "reord": 0}
    lst.on_added(lambda _: counts.__setitem__("add", counts["add"] + 1))
    lst.on_removed(lambda _: counts.__setitem__("rem", counts["rem"] + 1))
    lst.on_reordered(lambda _: counts.__setitem__("reord", counts["reord"] + 1))

    hub = SyncHub(root_getter=lambda: root)

    async def _run() -> None:
        r1 = await hub.handle_message(None, {"op": "reorder", "params": {"path": "list", "order": ["a#1", "a#0", "b", "c"]}})
        assert r1 == {"code": 0, "data": {"path": "list", "changed": True}}
        assert lst.get("a#0") == 2 and lst.get("a#1") == 1
        assert counts == {"add": 0, "rem": 0, "reord": 1}

        r2 = await hub.handle_message(None, {"op": "reorder", "params": {"path": "list", "from": 0, "to": -1}})
        assert r2 == {"code": 0, "data": {"path": "list", "changed": True}}
        assert lst.ls() == ["a#0", "b", "c", "a#1"]
        assert lst.get("a#1") == 2
        assert counts == {"add": 0, "rem": 0, "reord": 2}

        r_noop = await hub.handle_message(None, {"op": "reorder", "params": {"path": "list", "from": 1, "to": 1}})
        assert r_noop == {"code": 0, "data": {"path": "list", "changed": False}}
        assert counts["reord"] == 2

        r_oob = await hub.handle_message(None, {"op": "reorder", "params": {"path": "list", "from": 0, "to": 99}})
        assert r_oob["code"] == -2

        r_missing = await hub.handle_message(None, {"op": "reorder", "params": {"path": "nope", "from": 0, "to": 1}})
        assert r_missing["code"] == -3

    asyncio.run(_run())


def test_python_node_client_typed_returns_and_get_default() -> None:
    import asyncio
    import json
    from ve import Asset, CommandRegistry, Data, NodeClient
    from ve.sync import SyncHub

    # 1. Positional default on Data.get / Asset.get (preserving falsy values)
    local_root = Data("")
    local_root.at("cfg/zero").set(0)
    local_root.at("cfg/flag").set(False)
    local_root.at("cfg/empty").set("")
    assert local_root.get("cfg/zero", 99) == 0
    assert local_root.get("cfg/flag", True) is False
    assert local_root.get("cfg/empty", "fallback") == ""
    assert local_root.get("cfg/missing", 42) == 42
    assert local_root.at("cfg/unset").get("", "unset") == "unset"

    shard = Asset.from_native({"a": 0, "b": False}, "s")
    assert shard.get("a", 99) == 0
    assert shard.get("b", True) is False
    assert shard.get("missing", "def") == "def"

    # 2. NodeClient typed return values + export_tree/import_tree + connected/on_state_change
    server_root = Data("")
    server_root.at("robot/mode").set("idle")
    server_root.at("robot/items").append("a").set(1)
    server_root.at("robot/items").append("b").set(2)
    server_cmd = CommandRegistry(root_getter=lambda: server_root)
    hub = SyncHub(root_getter=lambda: server_root, registry=server_cmd)

    class _FakeWs:
        def __init__(self) -> None:
            self._q: asyncio.Queue[str] = asyncio.Queue()
            self._closed = False

        async def send(self, text: str) -> None:
            msg = json.loads(text)
            reply = await hub.handle_message(None, msg)
            if reply is not None:
                await self._q.put(json.dumps(reply))

        async def close(self) -> None:
            self._closed = True
            await self._q.put("")

        def __aiter__(self):
            return self

        async def __anext__(self) -> str:
            item = await self._q.get()
            if self._closed or item == "":
                raise StopAsyncIteration
            return item

    client_root = Data("")
    client_cmd = CommandRegistry(root_getter=lambda: client_root)

    async def _run() -> None:
        client = NodeClient(
            "ws://fake/ws",
            reconnect=False,
            root_getter=lambda: client_root,
            registry=client_cmd,
        )
        states = []
        unsub = client.on_state_change(states.append)

        async def _fake_open(_url: str):
            return _FakeWs()

        client._open_socket = _fake_open  # type: ignore[method-assign]
        assert client.connected is False
        await client.connect()
        assert client.connected is True
        assert states == [True]

        tree = await client.pull("robot")
        assert tree["mode"] == "idle"

        assert await client.set("robot/mode", "auto") is None
        assert await client.get("robot/mode") == "auto"
        assert await client.get("robot/missing", "fallback") == "fallback"

        meta = await client.meta("robot/items")
        assert meta == {"type": "Null", "count": 2}
        assert await client.meta("robot/does_not_exist") is None

        assert await client.reorder("robot/items", from_index=0, to_index=1) is True
        assert await client.reorder("robot/items", from_index=0, to_index=0) is False
        assert server_root.at("robot/items").ls() == ["b", "a"]

        assert await client.push("robot/extra", {"x": 7}) is None
        assert server_root.get("robot/extra/x") == 7

        assert await client.trigger("robot/mode") is True
        assert await client.erase("robot/extra") is True
        assert await client.erase("robot/extra") is False

        await client.close()
        assert client.connected is False
        assert states == [True, False]
        unsub()

    asyncio.run(_run())
