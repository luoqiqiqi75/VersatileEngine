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
  DATA_ADDED,
  Data,
  Result,
  a,
  asset,
  cmd,
  d,
  data,
  schema,
  version,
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

test("unified bin schema <-> Asset interop + GZIP compression & checksum auto-detection", () => {
  const src = new ve_Data_helper();
  function ve_Data_helper() {
    data.reset();
    const r = d("unified");
    r.set("root-val");
    for (let i = 0; i < 20; i++) {
      const n = r.append(`node_${i}`);
      n.at("score").set(i * 3.5);
      n.at("title").set(`item_${i}`);
    }
    r.append("dup").set(100);
    r.append("dup").set(200);
    r.append("_hidden").set(999);
    r.at("meta/list").set([1, "two", true, { k: 2.5 }]);
    r.at("meta/bytes").set(new Uint8Array([0x00, 0x01, 0xfe, 0xff]));
    return r;
  }

  // 1. Uncompressed VEBN -> Asset.fromBytes directly
  const raw = schema.fromData("bin", src, { autoIgnore: true, compress: false, checksum: true });
  assert.equal(String.fromCharCode(raw[0], raw[1], raw[2], raw[3]), "VEBN");
  const aRaw = Asset.fromBytes(raw);
  assert.equal(aRaw.get(), "root-val");
  assert.equal(aRaw.find("_hidden"), null);
  assert.equal(aRaw.at("node_19/score").get(), 19 * 3.5);
  assert.equal(aRaw.at("dup#1").get(), 200);
  assert.deepEqual(aRaw.at("meta/list").get(), [1, "two", true, { k: 2.5 }]);
  assert.deepEqual(aRaw.at("meta/bytes").get(), new Uint8Array([0x00, 0x01, 0xfe, 0xff]));

  // 2. Compressed GZIP -> auto-detected by both Asset.fromBytes and schema.toData("bin")
  const gz = schema.fromData("bin", src, { autoIgnore: true, compress: true, checksum: true });
  assert.equal(gz[0], 0x1f);
  assert.equal(gz[1], 0x8b);
  assert.ok(gz.byteLength < raw.byteLength);

  const aGz = Asset.fromBytes(gz);
  assert.equal(aGz.at("node_15/title").get(), "item_15");

  const dst = d("dst");
  assert.equal(schema.toData("bin", dst, gz, COPY_STRICT), true);
  assert.equal(dst.get(), "root-val");
  assert.equal(dst.at("dup#1").get(), 200);

  // 3. Asset.toBytes({ compress: true, checksum: true }) -> schema.toData("bin")
  const repacked = aRaw.toBytes({ compress: true, checksum: true });
  assert.equal(repacked[0], 0x1f);
  const dst2 = d("dst2");
  assert.equal(schema.toData("bin", dst2, repacked, COPY_STRICT), true);
  assert.deepEqual(dst2.at("meta/list").get(), [1, "two", true, { k: 2.5 }]);

  // 4. Corrupted checksum rejected cleanly
  const bad = raw.slice();
  bad[bad.byteLength - 1] ^= 0xff;
  dst.at("marker").set(777);
  assert.equal(schema.toData("bin", dst, bad), false);
  assert.equal(dst.at("marker").get(), 777);
  assert.throws(() => Asset.fromBytes(bad));

  // 5. Virtual mount directories: a() root & intermediate prefix directories work like d()
  asset.unmountAll();
  assert.notEqual(a(), null);
  assert.deepEqual(a().ls(), []);
  assert.equal(a("knoledge"), null);

  const lawShard = Asset.fromNative({ 宪法: "1982" }, "法律知识库");
  const taxShard = Asset.fromNative({ 动物界: { 脊索动物门: "ok" } }, "动植物分类");
  asset.mount("knowledge/law", lawShard);
  asset.mount("knowledge/taxonomy", taxShard);

  assert.deepEqual(a().ls(), ["knowledge"]);
  assert.deepEqual(a("knowledge").ls(), ["law", "taxonomy"]);
  assert.equal(a("knowledge").child("law"), lawShard);
  assert.equal(a("knowledge").find("taxonomy/动物界/脊索动物门").get(), "ok");
  assert.equal(lawShard.parent(), null);
  assert.equal(lawShard.path(), "");
  assert.equal(a("knoledge"), null);
  asset.unmountAll();
});

test("C++ ve/... system tree alignment, Node<Asset>/Data parity, encapsulation & Promise once()", async () => {
  data.reset();
  cmd.clear();
  asset.unmountAll();

  // 1. C++-aligned ve/factory/cmd & ve/factory/version live on d("ve/...") (no _ve!)
  cmd.reg(
    "demo.ping",
    ({ x }) => x,
    {
      description: "Ping command",
      usage: "demo.ping [x]",
      input_schema: { type: "object", properties: { x: { type: "integer" } } },
    }
  );
  assert.deepEqual(d().ls(), ["ve"]);
  assert.equal(d("_ve", false), null);
  assert.equal(d("ve/factory/cmd/demo/ping")?.get(), "local");
  assert.equal(d("ve/factory/cmd/demo/ping/instruction/description")?.get(), "Ping command");
  assert.equal(
    d("ve/factory/cmd/demo/ping/instruction/input_schema/properties/x/type")?.get(),
    "integer"
  );

  // Live two-way truth: editing the Data node directly updates cmd.describe()!
  d("ve/factory/cmd/demo/ping/instruction/description").set("Updated via Data tree");
  assert.equal(cmd.describe("demo.ping")?.description, "Updated via Data tree");

  version.reg("ve.core", 30000);
  assert.equal(d("ve/factory/version/ve/core")?.get(), 30000);
  assert.equal(version.number("ve.core"), 30000);
  assert.equal(version.check("ve.core", 30000), true);
  assert.equal(version.check("ve.core", 40000), false);

  cmd.unreg("demo.ping");
  assert.equal(d("ve/factory/cmd/demo", false), null);

  // 2. Node<Asset> & Node<Data> parity + Result C++ (code, msg) overload
  assert.equal(Result.fail(-3, "not found").code, -3);
  assert.equal(Result.fail(-3, "not found").message, "not found");
  assert.equal(Result.fail("bad", -5).code, -5);

  const navShard = Asset.fromNative({ a: 10, b: 20, c: 30 }, "nav");
  assert.equal(navShard.first()?.name(), "a");
  assert.equal(navShard.last()?.name(), "c");
  assert.equal(navShard.first()?.next()?.name(), "b");
  assert.equal(navShard.last()?.prev()?.name(), "b");
  assert.equal(navShard.isAncestorOf(navShard.atPath("b")), true);
  assert.equal(navShard.atKey("c")?.get(), 30);

  // 3. Zero _private properties or internal methods on Data / Asset / CommandRegistry
  const node = d("sensor/temp");
  assert.equal(d().atPath("sensor/temp"), node);
  assert.deepEqual(Object.keys(node), []);
  for (const prop of Object.getOwnPropertyNames(Data.prototype)) {
    assert.equal(prop.startsWith("_"), false, `Leaked Data method: ${prop}`);
  }
  assert.equal("toWireTree" in node, false);
  assert.equal("fromWireTree" in Data, false);
  assert.equal("thenChanged" in node, false);
  assert.equal("then" in node, false);

  const shard = Asset.fromNative({ a: 1 }, "s");
  assert.deepEqual(Object.keys(shard), []);
  for (const prop of Object.getOwnPropertyNames(Asset.prototype)) {
    assert.equal(prop.startsWith("_"), false, `Leaked Asset method: ${prop}`);
  }
  for (const prop of Object.getOwnPropertyNames(Asset)) {
    assert.equal(prop.startsWith("_"), false, `Leaked static Asset member: ${prop}`);
  }
  for (const prop of Object.getOwnPropertyNames(cmd.constructor.prototype)) {
    assert.equal(prop.startsWith("_"), false, `Leaked CommandRegistry method: ${prop}`);
  }
  assert.equal("regRemote" in cmd, false);
  assert.equal("unregRemote" in cmd, false);
  assert.equal("clearRemoteOrigin" in cmd, false);

  // 4. Idiomatic Promise once() + callback once() + safe async return of Data (not Thenable!)
  const returnedNode = await (async () => node)();
  assert.equal(returnedNode, node);

  const pChanged = node.once();
  queueMicrotask(() => node.set(42.5));
  const ev = await pChanged;
  assert.equal(ev.value, 42.5);

  const listNode = d("items");
  const pAdded = listNode.once(DATA_ADDED);
  queueMicrotask(() => listNode.append("x").set(1));
  const addEv = await pAdded;
  assert.equal(addEv.key, "x");
});
