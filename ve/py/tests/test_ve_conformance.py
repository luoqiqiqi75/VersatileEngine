"""Python conformance runner executing ve/spec/data_conformance.json."""

from __future__ import annotations

import asyncio
import json
from pathlib import Path
import sys

import pytest

# Ensure ve/py is importable
PY_ROOT = Path(__file__).resolve().parents[1]
if str(PY_ROOT) not in sys.path:
    sys.path.insert(0, str(PY_ROOT))

import ve  # noqa: E402
from ve import (  # noqa: E402
    Asset,
    COPY_DEFAULT,
    COPY_STRICT,
    COPY_UPDATE,
    a,
    asset,
    cmd,
    d,
    data,
    schema,
)

SPEC_PATH = Path(__file__).resolve().parents[2] / "spec" / "data_conformance.json"
SPEC = json.loads(SPEC_PATH.read_text(encoding="utf-8"))

FLAG_MAP = {
    "COPY_DEFAULT": int(COPY_DEFAULT),
    "COPY_STRICT": int(COPY_STRICT),
    "COPY_STRICT_UPDATE": int(COPY_STRICT | COPY_UPDATE),
}


@pytest.mark.parametrize("case", SPEC["cases"], ids=lambda c: c["id"])
def test_conformance_case(case: dict) -> None:
    data.reset()
    asset.unmount_all()
    cmd.clear()

    events: dict[str, list] = {}
    refs: dict[str, object] = {}

    for step in case["steps"]:
        op = step["op"]
        if op == "expect_find_null":
            assert d(step["path"], False) is None
        elif op == "expect_find_exists":
            assert d(step["path"], False) is not None
        elif op == "expect_get":
            assert data.root().get(step["path"]) == step["expected"]
        elif op == "expect_count":
            node = d(step["path"], False)
            assert node is not None
            assert node.count() == step["expected"]
        elif op == "at":
            d(step["path"])
        elif op == "set":
            d(step["path"]).set(step["value"])
        elif op == "update":
            changed = data.root().update(step["path"], step["value"])
            assert changed is step["expect_changed"]
        elif op == "append":
            ch = d(step["path"]).append(step["name"])
            ch.set(step["value"])
        elif op == "expect_keys":
            keys = [k for k, _ in d(step["path"], False).child_entries()]
            assert keys == step["expected"]
        elif op == "expect_child_names":
            assert d(step["path"], False).child_names() == step["expected"]
        elif op == "listen_changed":
            tag = step["tag"]
            events[tag] = []
            d(step["path"]).on_changed(lambda ev, t=tag: events[t].append(ev))
        elif op == "listen_added":
            tag = step["tag"]
            events[tag] = []
            d(step["path"]).on_added(lambda ev, t=tag: events[t].append(ev))
        elif op == "listen_removed":
            tag = step["tag"]
            events[tag] = []
            d(step["path"]).on_removed(lambda ev, t=tag: events[t].append(ev))
        elif op == "listen_reordered":
            tag = step["tag"]
            events[tag] = []
            d(step["path"]).on_reordered(lambda ev, t=tag: events[t].append(ev))
        elif op == "listen_activated":
            tag = step["tag"]
            events[tag] = []
            d(step["path"]).on_activated(lambda ev, t=tag: events[t].append(ev))
        elif op == "reorder_move":
            changed = d(step["path"], False).reorder(step["from"], step["to"])
            assert changed is step["expect_changed"]
        elif op == "reorder_list":
            changed = d(step["path"], False).reorder(step["order"])
            assert changed is step["expect_changed"]
        elif op == "watch":
            d(step["path"]).watch(step["on"])
        elif op == "watch_all":
            d(step["path"]).watch_all(step["on"], step.get("depth", -1))
        elif op == "silent":
            d(step["path"]).silent(step["on"])
        elif op == "expect_event_count":
            assert len(events[step["tag"]]) == step["expected"]
        elif op == "expect_event_count_gte":
            assert len(events[step["tag"]]) >= step["expected"]
        elif op == "clear_events":
            events[step["tag"]].clear()
        elif op == "mark_ref":
            refs[step["ref"]] = d(step["path"], False)
        elif op == "expect_same_ref":
            assert d(step["path"], False) is refs[step["ref"]]
        elif op == "copy":
            flags = FLAG_MAP[step["flags"]]
            d(step["to"]).copy(d(step["from"], False), flags)
        elif op == "asset_from_data_roundtrip_mount":
            shard = Asset.from_data(d(step["source"], False))
            raw = shard.to_bytes()
            reloaded = Asset.from_bytes(raw)
            asset.mount(step["mount"], reloaded)
        elif op == "expect_asset_get":
            node = a(step["path"])
            assert node is not None
            assert node.get() == step["expected"]
        elif op == "expect_asset_null":
            assert a(step["path"]) is None
        elif op == "data_from_asset":
            node = a(step["asset_path"])
            assert node is not None
            d(step["data_path"]).from_asset(node)
        elif op == "asset_unmount":
            assert asset.unmount(step["mount"]) is True
        elif op == "cmd_reg_echo":
            mul = step["multiplier"]
            cmd.reg(step["name"], lambda x, m=mul: {"value": x * m}, desc=step["desc"])
        elif op == "cmd_update_echo":
            mul = step["multiplier"]
            cmd.update(step["name"], lambda x, m=mul: {"value": x * m}, desc=step["desc"])
        elif op == "cmd_unreg":
            assert cmd.unreg(step["name"]) is True
        elif op == "cmd_expect_has":
            assert cmd.has(step["name"]) is step["expected"]
        elif op == "cmd_run":
            res = asyncio.run(cmd.run(step["name"], step["params"]))
            assert res.is_success() is step["expect_ok"]
            if step["expect_ok"]:
                assert res.data["value"] == step["expect_value"]
        elif op == "from_native":
            d(step["path"]).from_native(step["value"])
        elif op == "expect_to_native":
            node = d(step["path"], False)
            assert node is not None
            assert node.to_native() == step["expected"]
        elif op == "expect_dump_contains":
            node = d(step["path"], False)
            assert node is not None
            text = node.dump()
            for sub in step["substrings"]:
                assert sub in text
        elif op == "schema_bin_roundtrip":
            raw = schema.from_data("bin", d(step["from"], False))
            assert schema.to_data("bin", d(step["to"]), raw) is True
        elif op == "schema_json_roundtrip":
            raw = schema.from_data("json", d(step["from"], False))
            assert schema.to_data("json", d(step["to"]), raw) is True
        else:
            raise AssertionError(f"Unknown conformance op: {op}")
