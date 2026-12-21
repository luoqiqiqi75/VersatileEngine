import test from "node:test";
import assert from "node:assert/strict";
import fs from "node:fs";
import path from "node:path";
import { fileURLToPath } from "node:url";

import {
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
} from "../dist/index.js";

const __dirname = path.dirname(fileURLToPath(import.meta.url));
const specPath = path.resolve(__dirname, "../../../spec/data_conformance.json");
const spec = JSON.parse(fs.readFileSync(specPath, "utf8"));

const FLAG_MAP = {
  COPY_DEFAULT,
  COPY_STRICT,
  COPY_STRICT_UPDATE: COPY_STRICT | COPY_UPDATE,
};

for (const tc of spec.cases) {
  test(`conformance: ${tc.id}`, async () => {
    data.reset();
    asset.unmountAll();
    cmd.clear();

    const events = new Map();
    const refs = new Map();

    for (const step of tc.steps) {
      switch (step.op) {
        case "expect_find_null":
          assert.equal(d(step.path, false), null);
          break;
        case "expect_find_exists":
          assert.notEqual(d(step.path, false), null);
          break;
        case "expect_get":
          assert.deepEqual(data.root().get(step.path), step.expected);
          break;
        case "expect_count": {
          const node = d(step.path, false);
          assert.notEqual(node, null);
          assert.equal(node.count(), step.expected);
          break;
        }
        case "at":
          d(step.path);
          break;
        case "set":
          d(step.path).set(step.value);
          break;
        case "update": {
          const changed = data.root().update(step.path, step.value);
          assert.equal(changed, step.expect_changed);
          break;
        }
        case "append": {
          const ch = d(step.path).append(step.name);
          ch.set(step.value);
          break;
        }
        case "expect_keys": {
          const keys = d(step.path, false).childEntries().map((e) => e.key);
          assert.deepEqual(keys, step.expected);
          break;
        }
        case "expect_child_names":
          assert.deepEqual(d(step.path, false).childNames(), step.expected);
          break;
        case "listen_changed": {
          events.set(step.tag, []);
          d(step.path).onChanged((ev) => events.get(step.tag).push(ev));
          break;
        }
        case "listen_activated": {
          events.set(step.tag, []);
          d(step.path).onActivated((ev) => events.get(step.tag).push(ev));
          break;
        }
        case "watch":
          d(step.path).watch(step.on);
          break;
        case "silent":
          d(step.path).silent(step.on);
          break;
        case "expect_event_count":
          assert.equal(events.get(step.tag).length, step.expected);
          break;
        case "expect_event_count_gte":
          assert.ok(events.get(step.tag).length >= step.expected);
          break;
        case "clear_events":
          events.get(step.tag).length = 0;
          break;
        case "mark_ref":
          refs.set(step.ref, d(step.path, false));
          break;
        case "expect_same_ref":
          assert.equal(d(step.path, false), refs.get(step.ref));
          break;
        case "copy":
          d(step.to).copy(d(step.from, false), FLAG_MAP[step.flags]);
          break;
        case "asset_from_data_roundtrip_mount": {
          const shard = Asset.fromData(d(step.source, false));
          const raw = shard.toBytes();
          const reloaded = Asset.fromBytes(raw);
          asset.mount(step.mount, reloaded);
          break;
        }
        case "expect_asset_get": {
          const node = a(step.path);
          assert.notEqual(node, null);
          assert.deepEqual(node.get(), step.expected);
          break;
        }
        case "expect_asset_null":
          assert.equal(a(step.path), null);
          break;
        case "data_from_asset": {
          const node = a(step.asset_path);
          assert.notEqual(node, null);
          d(step.data_path).fromAsset(node);
          break;
        }
        case "asset_unmount":
          assert.equal(asset.unmount(step.mount), true);
          break;
        case "cmd_reg_echo": {
          const mul = step.multiplier;
          cmd.reg(step.name, ({ x }) => ({ value: Number(x) * mul }), step.desc);
          break;
        }
        case "cmd_update_echo": {
          const mul = step.multiplier;
          cmd.update(step.name, ({ x }) => ({ value: Number(x) * mul }), step.desc);
          break;
        }
        case "cmd_unreg":
          assert.equal(cmd.unreg(step.name), true);
          break;
        case "cmd_expect_has":
          assert.equal(cmd.has(step.name), step.expected);
          break;
        case "cmd_run": {
          const res = await cmd.run(step.name, step.params);
          assert.equal(res.isSuccess(), step.expect_ok);
          if (step.expect_ok) {
            assert.equal(res.data.value, step.expect_value);
          }
          break;
        }
        case "from_native":
          d(step.path).fromNative(step.value);
          break;
        case "expect_to_native": {
          const node = d(step.path, false);
          assert.notEqual(node, null);
          assert.deepEqual(node.toNative(), step.expected);
          break;
        }
        case "expect_dump_contains": {
          const node = d(step.path, false);
          assert.notEqual(node, null);
          const text = node.dump();
          for (const sub of step.substrings) {
            assert.ok(text.includes(sub), `Expected ${sub} in:\n${text}`);
          }
          break;
        }
        case "schema_bin_roundtrip": {
          const raw = schema.fromData("bin", d(step.from, false));
          assert.equal(schema.toData("bin", d(step.to), raw), true);
          break;
        }
        case "schema_json_roundtrip": {
          const raw = schema.fromData("json", d(step.from, false));
          assert.equal(schema.toData("json", d(step.to), raw), true);
          break;
        }
        default:
          throw new Error(`Unknown conformance op: ${step.op}`);
      }
    }
  });
}
