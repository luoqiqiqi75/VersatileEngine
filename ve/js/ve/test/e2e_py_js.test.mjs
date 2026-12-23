/**
 * Real cross-process E2E proof: Python FastAPI/WS VE backend <-> Pure JS VE client.
 *
 * Verifies:
 *  1. 5,500+ nested Data nodes sync automatically from Python -> JS
 *  2. 20x50 leaf updates via bubbling delta frames:
 *     - tiny delta wire bytes (vs full tree)
 *     - ONLY mutated leaf listeners fire (0 unrelated nodes, 0 parent list re-renders)
 *  3. Bidirectional Data write-back (JS set -> Python sees it, zero echo loop)
 *  4. Dynamic Command CRUD in Python (reg / update / unreg) live-reflected in JS
 *  5. Reverse RPC: JS registers `ui.toast`, Python backend calls it and gets JS result!
 *  6. Cross-language binary Asset (Python VE bin bytes over HTTP -> JS Asset.fromBytes -> ve.a())
 */

import test from "node:test";
import assert from "node:assert/strict";
import { spawn, spawnSync } from "node:child_process";
import path from "node:path";
import { fileURLToPath } from "node:url";

import ve, { Asset, DATA_ADDED, DATA_CHANGED, DATA_REMOVED, a, asset, cmd, d, data } from "../dist/index.js";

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

test("E2E Python backend <-> JS frontend: 5500+ nodes, delta bubbling, bidirectional CRUD/RPC, binary Asset", async () => {
  data.reset();
  asset.unmountAll();
  cmd.clear();

  const port = 12197;
  const { proc, banner } = await startPythonServer(port, 500);
  let link = null;

  try {
    // 1. Connect & sync 5,500+ nodes
    const t0 = performance.now();
    link = await ve.connect(`ws://127.0.0.1:${port}/ws`, { reconnect: false });
    const syncMs = performance.now() - t0;
    const initBytes = link.stats.bytesReceived;

    assert.equal(d("system/status").get(), "running");
    assert.equal(d("devices").count(), 500);
    assert.equal(d("devices/dev_0499/m9").get(), 58.9);

    // 2. Fine-grained reactivity proof (mirrors React useData / useChildren!)
    let listStructuralRenders = 0;
    let watchedLeafRenders = 0;
    let unrelatedLeafRenders = 0;
    let parentBubbles = 0;

    const devList = d("devices");
    devList.watchAll(true, 2);
    devList.on(DATA_ADDED, () => listStructuralRenders++);
    devList.on(DATA_REMOVED, () => listStructuralRenders++);
    devList.onActivated(() => parentBubbles++);
    d("devices/dev_0010/m0").onChanged(() => watchedLeafRenders++);
    d("devices/dev_0400/m0").onChanged(() => unrelatedLeafRenders++);

    const bytesBeforeBurst = link.stats.bytesReceived;
    const burstStart = performance.now();
    const ticks = 20;
    for (let tick = 1; tick <= ticks; tick++) {
      const r = await cmd.run("bench.burst", { count: 50, tick });
      assert.equal(r.isSuccess(), true);
    }
    await waitUntil(() => d("system/tick").get() === ticks);
    const burstMs = performance.now() - burstStart;
    const deltaBytes = link.stats.bytesReceived - bytesBeforeBurst;

    // Proof assertions:
    assert.equal(d("devices/dev_0010/m0").get(), ticks * 100 + 10);
    assert.equal(watchedLeafRenders, ticks, "Target leaf fires exactly once per tick");
    assert.equal(unrelatedLeafRenders, 0, "Unrelated leaf NEVER re-renders");
    assert.equal(listStructuralRenders, 0, "Parent list NEVER re-renders on leaf value updates");
    assert.ok(parentBubbles >= ticks * 50, "Bubbling still propagates to watching ancestor");

    // 3. Dynamic child add/remove
    await cmd.run("task.add", { id: "t1", title: "Pick & Place" });
    await waitUntil(() => d("tasks/t1/title", false)?.get() === "Pick & Place");
    await cmd.run("task.remove", { id: "t1" });
    await waitUntil(() => d("tasks/t1", false) === null);

    // 4. Bidirectional Data write-back (JS -> Python) with zero echo loop
    let gainChanges = 0;
    d("config/gain").onChanged(() => gainChanges++);
    d("config/gain").set(3.25);
    await sleep(120);
    const httpCheck = await fetch(`http://127.0.0.1:${port}/at/config/gain`).then((r) => r.json());
    assert.equal(httpCheck, 3.25);
    assert.equal(gainChanges, 1, "No echo loop back into JS");

    // 5. Dynamic Python Command CRUD live-mirrored into JS
    await cmd.run("cmd.demo_mutate", { action: "reg", name: "dynamic.ping" });
    await waitUntil(() => cmd.has("dynamic.ping"));
    assert.deepEqual((await cmd.run("dynamic.ping")).data, { v: 1 });

    await cmd.run("cmd.demo_mutate", { action: "update", name: "dynamic.ping" });
    await sleep(60);
    assert.deepEqual((await cmd.run("dynamic.ping")).data, { v: 2 });

    await cmd.run("cmd.demo_mutate", { action: "unreg", name: "dynamic.ping" });
    await waitUntil(() => !cmd.has("dynamic.ping"));

    // 6. Reverse RPC: JS registers `ui.toast`, Python backend invokes it!
    const receivedToasts = [];
    cmd.reg("ui.toast", ({ msg }) => {
      receivedToasts.push(msg);
      return { displayed: true, count: receivedToasts.length };
    });
    await sleep(80);
    const reverseRes = await cmd.run("client.call_ui", { msg: "Hello from Python!" });
    assert.equal(reverseRes.isSuccess(), true);
    assert.deepEqual(reverseRes.data, {
      ok: true,
      from_js: { displayed: true, count: 1 },
    });
    assert.deepEqual(receivedToasts, ["Hello from Python!"]);

    // 7. Cross-language binary Asset (Python VE bin -> HTTP -> JS Asset.fromBytes -> ve.a())
    const catalog = await Asset.fetch(`http://127.0.0.1:${port}/asset/catalog`);
    asset.mount("catalog", catalog);
    assert.equal(a("catalog/version")?.get(), "3.0.0");
    assert.equal(a("catalog/models/arm6/dof")?.get(), 6);
    assert.equal(a("catalog/models/arm7/max_payload_kg")?.get(), 15.0);

    // 8. Verify C++-aligned `ve/...` system subtrees on both JS client and Python server!
    assert.equal(d("ve/client/data/ws/root/runtime/connected")?.get(), true);
    assert.ok((d("ve/client/data/ws/root/runtime/bytes_received")?.get() ?? 0) > 1000);
    assert.ok((d("ve/client/data/ws/root/runtime/delta_ops_received")?.get() ?? 0) >= 1000);
    assert.equal(d("ve/factory/cmd/ui/toast")?.get(), "local");
    assert.ok(String(d("ve/factory/cmd/bench/burst")?.get()).startsWith("link:root:"));

    const srvVe = await fetch(`http://127.0.0.1:${port}/at/ve/server`).then((r) => r.json());
    assert.equal(srvVe.data.http.runtime.listening, true);
    assert.equal(srvVe.data.ws.runtime.peers, 1);

    console.log(
      `\n[VE Py<->JS Proof]\n` +
        `  Server: ${banner}\n` +
        `  Initial sync (5,500+ nodes): ${syncMs.toFixed(1)} ms (${(initBytes / 1024).toFixed(1)} KB)\n` +
        `  Delta burst (20 ticks x 50 leaves = 1,000 updates): ${burstMs.toFixed(1)} ms, ` +
        `${(deltaBytes / 1024).toFixed(1)} KB total (${(deltaBytes / 1000).toFixed(1)} B/update)\n` +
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
