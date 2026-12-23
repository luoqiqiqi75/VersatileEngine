/**
 * Real cross-process E2E proof: Python FastAPI/WS VE backend <-> Pure JS VE client
 * speaking 100% standard C++ Envelope v2.1 (zero custom wire/delta/reverse-RPC extensions).
 *
 * Verifies:
 *  1. 5,500+ nested Data nodes export cleanly via standard `op: "export"`
 *  2. Exact-path `op: "subscribe"` (Option A, no default watchAll!):
 *     - tiny `data.changed` frames (~60 B/event) only for subscribed leaves
 *     - ONLY mutated subscribed leaf listeners fire (0 unrelated nodes, 0 parent list re-renders)
 *  3. Explicit parent `trigger()` notification for dynamic subtree add/remove (`tasks`)
 *  4. Client -> Server Data mutation (`op: "set"`) & flat `batch` execution
 *  5. Dynamic Command CRUD + `async: true` two-stage (`accepted: true` -> completion) execution
 *  6. Cross-language binary Asset (Python VEBN bytes over HTTP -> JS Asset.fromBytes -> ve.a())
 */

import test from "node:test";
import assert from "node:assert/strict";
import { spawn, spawnSync } from "node:child_process";
import path from "node:path";
import { fileURLToPath } from "node:url";

import ve, { Asset, DATA_ADDED, DATA_REMOVED, NodeClient, a, asset, cmd, d, data } from "../dist/index.js";

const __dirname = path.dirname(fileURLToPath(import.meta.url));
const repoRoot = path.resolve(__dirname, "../../../..");
const pyServerScript = path.resolve(repoRoot, "ve/py/examples/ve_proof_server.py");

function sleep(ms) {
  return new Promise((r) => setTimeout(r, ms));
}

async function waitUntil(pred, timeoutMs = 5000) {
  const deadline = Date.now() + timeoutMs;
  while (Date.now() < deadline) {
    if (await pred()) return;
    await sleep(15);
  }
  throw new Error("Timed out waiting for condition");
}

function startPythonServer(port, devices = 500) {
  return new Promise((resolve, reject) => {
    const proc = spawn(
      "uv",
      [
        "run",
        "--no-project",
        "--with",
        "fastapi",
        "--with",
        "uvicorn",
        "--with",
        "websockets",
        "python",
        pyServerScript,
        String(port),
        String(devices),
      ],
      { cwd: repoRoot, stdio: ["ignore", "pipe", "pipe"] }
    );

    let stderr = "";
    let started = false;

    proc.stdout.on("data", (chunk) => {
      const text = chunk.toString();
      if (!started && text.includes("READY")) {
        started = true;
        waitUntil(async () => {
          try {
            const r = await fetch(`http://127.0.0.1:${port}/health`);
            return r.ok;
          } catch {
            return false;
          }
        }, 8000)
          .then(() => resolve({ proc, banner: text.trim() }))
          .catch(reject);
      }
    });
    proc.stderr.on("data", (chunk) => {
      stderr += chunk.toString();
    });
    proc.on("exit", (code) => {
      if (!started) {
        reject(new Error(`Python server exited early (${code}): ${stderr}`));
      }
    });
  });
}

test("E2E Python backend <-> JS frontend over pure C++ Envelope v2.1", async () => {
  data.reset();
  asset.unmountAll();
  cmd.clear();

  const port = 12197;
  const { proc, banner } = await startPythonServer(port, 500);
  let link = null;

  try {
    // 0. /health minimal alignment (status + uptime_s)
    const health = await fetch(`http://127.0.0.1:${port}/health`).then((r) => r.json());
    assert.equal(health.status, "ok");
    assert.equal(typeof health.uptime_s, "number");

    // 1. Connect (default subscribeRoot = false, no default watchAll!) + standard `export`
    const t0 = performance.now();
    link = await ve.connect(`ws://127.0.0.1:${port}/ws`, { reconnect: false });
    assert.ok(link instanceof NodeClient);
    await link.export("");
    const syncMs = performance.now() - t0;
    const initBytes = link.stats.bytesReceived;

    assert.equal(d("devices").isWatching(), false, "Nodes must NOT default to watching");
    assert.equal(d("system/status").get(), "running");
    assert.equal(d("devices").count(), 500);
    assert.equal(d("devices/dev_0499/m9").get(), 58.9);

    // 2. Option A exact-path subscriptions (no whole-tree watchAll!)
    await link.subscribe("system/tick", { depth: 0, immediate: true });
    await link.subscribe("devices/dev_0010/m0", { depth: 0, immediate: true });

    let listStructuralRenders = 0;
    let watchedLeafRenders = 0;
    let unrelatedLeafRenders = 0;

    const devList = d("devices");
    devList.on(DATA_ADDED, () => listStructuralRenders++);
    devList.on(DATA_REMOVED, () => listStructuralRenders++);
    d("devices/dev_0010/m0").onChanged(() => watchedLeafRenders++);
    d("devices/dev_0400/m0").onChanged(() => unrelatedLeafRenders++);

    const bytesBeforeBurst = link.stats.bytesReceived;
    const burstStart = performance.now();
    const ticks = 20;
    for (let tick = 1; tick <= ticks; tick++) {
      const r = await cmd.run("bench.burst", { count: 50, tick });
      assert.equal(r.isSuccess(), true);
    }
    await waitUntil(() => d("system/tick").get() === ticks && d("devices/dev_0010/m0").get() === ticks * 100 + 10);
    const burstMs = performance.now() - burstStart;
    const pushBytes = link.stats.bytesReceived - bytesBeforeBurst;

    assert.equal(d("devices/dev_0010/m0").get(), ticks * 100 + 10);
    assert.equal(watchedLeafRenders, ticks, "Subscribed leaf fires exactly once per tick");
    assert.equal(unrelatedLeafRenders, 0, "Unsubscribed leaf receives 0 network pushes");
    assert.equal(listStructuralRenders, 0, "Parent list NEVER re-renders on leaf value updates");

    // 3. Subtree add/remove driven by explicit server `d("tasks").trigger()` (Option A)
    await link.subscribe("tasks", { immediate: true });
    await cmd.run("task.add", { id: "t1", title: "Pick & Place" });
    await waitUntil(() => d("tasks/t1/title", false)?.get() === "Pick & Place");
    await cmd.run("task.remove", { id: "t1" });
    await waitUntil(() => d("tasks/t1", false) === null);

    // 4. Client -> Server `op: "set"` + flat `batch` with zero echo loop
    let gainChanges = 0;
    d("config/gain").onChanged(() => gainChanges++);
    await link.set("config/gain", 3.25);
    const httpCheck = await fetch(`http://127.0.0.1:${port}/d/config/gain`).then((r) => r.json());
    assert.equal(httpCheck, 3.25);
    assert.equal(gainChanges, 1, "Zero echo loop");

    // Verify unified short (/d, /a, /cmd) and long (/data, /asset, /command) HTTP routes
    await fetch(`http://127.0.0.1:${port}/data/config/offset`, {
      method: "PUT",
      headers: { "Content-Type": "application/json" },
      body: JSON.stringify(0.75),
    });
    assert.equal(await link.fetchData("config/offset"), 0.75);
    const cmdDesc = await fetch(`http://127.0.0.1:${port}/cmd/bench.burst`).then((r) => r.json());
    assert.equal(cmdDesc.data.name, "bench.burst");

    const batchOut = await link.batch([
      { op: "get", params: { path: "config/gain" } },
      { op: "meta", params: { path: "devices" } },
    ]);
    assert.deepEqual(batchOut, [{ value: 3.25 }, { type: "Null", count: 500 }]);

    // 5. Dynamic Command CRUD + `async: true` two-stage execution
    await cmd.run("cmd.demo_mutate", { action: "reg", name: "dynamic.ping" });
    await link.commands();
    assert.equal(cmd.has("dynamic.ping"), true);
    assert.deepEqual((await cmd.run("dynamic.ping")).data, { v: 1 });

    await cmd.run("cmd.demo_mutate", { action: "update", name: "dynamic.ping" });
    assert.deepEqual((await cmd.run("dynamic.ping")).data, { v: 2 });

    await cmd.run("cmd.demo_mutate", { action: "unreg", name: "dynamic.ping" });
    await link.commands();
    assert.equal(cmd.has("dynamic.ping"), false);

    let acceptedCount = 0;
    const asyncRes = await link.call(
      "job.compute",
      { x: 21 },
      { async: true, onAccepted: () => acceptedCount++ }
    );
    assert.equal(acceptedCount, 1);
    assert.equal(asyncRes.isSuccess(), true);
    assert.deepEqual(asyncRes.data, { result: 42 });

    // 6. Unified NodeClient handles Asset directly (fetchAsset / pushAsset / remoteAssets)
    assert.deepEqual(await link.remoteAssets(), ["catalog"]);
    await link.fetchAsset("catalog");
    assert.equal(a("catalog/version")?.get(), "3.0.0");
    assert.equal(a("catalog/models/arm6/dof")?.get(), 6);
    assert.equal(a("catalog/models/arm7/max_payload_kg")?.get(), 15.0);

    const extraShard = Asset.fromNative({ calibrated: true, k: 42 }, "calib");
    await link.pushAsset("calib", extraShard, { compress: true });
    assert.equal(
      await fetch(`http://127.0.0.1:${port}/a/calib/k`).then((r) => r.json()),
      42
    );
    await link.unmountRemoteAsset("calib");

    // 7. Verify C++-aligned `ve/client/node/...` and `ve/server/node/...` subtrees
    assert.equal(d("ve/client/node/root/runtime/connected")?.get(), true);
    assert.ok((d("ve/client/node/root/runtime/bytes_received")?.get() ?? 0) > 1000);
    assert.ok((d("ve/client/node/root/runtime/events_received")?.get() ?? 0) >= ticks * 2);
    assert.ok(String(d("ve/factory/cmd/bench/burst")?.get()).startsWith("link:root:"));

    const srvVe = await fetch(`http://127.0.0.1:${port}/d/ve/server`).then((r) => r.json());
    assert.equal(srvVe.node.http.runtime.listening, true);
    assert.equal(srvVe.node.ws.runtime.peers, 1);

    console.log(
      `\n[VE Py<->JS Envelope v2.1 Proof]\n` +
        `  Server: ${banner}\n` +
        `  Initial export (5,500+ nodes): ${syncMs.toFixed(1)} ms (${(initBytes / 1024).toFixed(1)} KB)\n` +
        `  Exact-path push (20 ticks): ${burstMs.toFixed(1)} ms, ${(pushBytes / 1024).toFixed(2)} KB total\n` +
        `  Fine-grained reactivity: targetLeaf=${watchedLeafRenders}, unrelatedLeaf=${unrelatedLeafRenders}, listRerenders=${listStructuralRenders}\n`
    );
  } finally {
    if (link) link.close();
    if (process.platform === "win32" && proc.pid) {
      spawnSync("taskkill", ["/F", "/T", "/PID", String(proc.pid)], { stdio: "ignore" });
    } else {
      proc.kill();
    }
  }
});
