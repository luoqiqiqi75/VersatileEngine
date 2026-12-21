/**
 * Apples-to-apples Real React 19 + Real FastAPI/WS Head-to-Head Benchmark:
 *   1. Traditional (AI Typical): FastAPI + Snapshot push + Coarse Zustand store
 *   2. Traditional (Hand-Tuned): FastAPI + Hand-written Delta WS + Per-Leaf Zustand selectors
 *   3. VE (ve-py + ve-js + ve/react): Pure Data/Asset/Command + Bubbling Delta + useData/useChildren
 */

import assert from "node:assert/strict";
import { spawn, spawnSync } from "node:child_process";
import fs from "node:fs";
import path from "node:path";
import { fileURLToPath } from "node:url";

import { Window } from "happy-dom";

// Install DOM globals BEFORE importing react-dom/client
const win = new Window({ url: "http://localhost/" });
globalThis.window = win;
globalThis.document = win.document;
globalThis.HTMLElement = win.HTMLElement;
globalThis.Node = win.Node;
globalThis.MutationObserver = win.MutationObserver;
globalThis.IS_REACT_ACT_ENVIRONMENT = true;

const React = (await import("react")).default;
const { act } = await import("react");
const { createRoot } = await import("react-dom/client");

const {
  TraditionalConsole,
  createTraditionalStats,
  createTraditionalStore,
} = await import("./dist/traditional/frontend.js");

const {
  VeConsole,
  connectVeConsole,
  createVeStats,
} = await import("./dist/ve_app/frontend.js");

const { asset, cmd, d, data } = await import("ve");

const __dirname = path.dirname(fileURLToPath(import.meta.url));
const repoRoot = path.resolve(__dirname, "../../..");

const DEVICES = 500; // 500 devices x 10 metrics = 5,500+ nodes
const MOUNTED_ROWS = 200; // 200 real React 19 DeviceRow components mounted
const TICKS = 50; // 50 ticks x 50 leaves = 2,500 live updates
const BURST_LEAVES = 50;

function sleep(ms) {
  return new Promise((r) => setTimeout(r, ms));
}

async function waitUntil(pred, timeoutMs = 8000) {
  const deadline = Date.now() + timeoutMs;
  while (Date.now() < deadline) {
    if (await pred()) return;
    await sleep(10);
  }
  throw new Error("Timed out waiting for condition");
}

function countLoc(filePath) {
  const lines = fs.readFileSync(filePath, "utf8").split(/\r?\n/);
  const total = lines.length;
  const code = lines.filter((l) => {
    const t = l.trim();
    return t && !t.startsWith("//") && !t.startsWith("#") && !t.startsWith("*") && !t.startsWith("/*");
  }).length;
  return { total, code };
}

function startPyServer(scriptRelPath, port) {
  const fullPath = path.resolve(__dirname, scriptRelPath);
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
        "--with",
        "pydantic",
        "python",
        fullPath,
        String(port),
        String(DEVICES),
      ],
      { cwd: repoRoot, stdio: ["ignore", "pipe", "pipe"] }
    );
    let stderr = "";
    let ready = false;
    proc.stdout.on("data", (chunk) => {
      const text = chunk.toString();
      if (!ready && text.includes("READY")) {
        ready = true;
        waitUntil(async () => {
          try {
            const r = await fetch(`http://127.0.0.1:${port}/health`);
            return r.ok;
          } catch {
            return false;
          }
        }, 10000)
          .then(() => resolve(proc))
          .catch(reject);
      }
    });
    proc.stderr.on("data", (c) => (stderr += c.toString()));
    proc.on("exit", (code) => {
      if (!ready) reject(new Error(`Server ${scriptRelPath} exited (${code}): ${stderr}`));
    });
  });
}

function killProc(proc) {
  if (!proc) return;
  if (process.platform === "win32" && proc.pid) {
    spawnSync("taskkill", ["/F", "/T", "/PID", String(proc.pid)], { stdio: "ignore" });
  } else {
    proc.kill();
  }
}

async function benchTraditional({ port, mode, coarse, label }) {
  const proc = await startPyServer("traditional/backend.py", port);
  const container = document.createElement("div");
  document.body.appendChild(container);
  const root = createRoot(container);
  const useStore = createTraditionalStore();
  const stats = createTraditionalStats();

  try {
    const httpBase = `http://127.0.0.1:${port}`;
    const wsUrl = `ws://127.0.0.1:${port}/ws`;

    const t0 = performance.now();
    await useStore.getState().connect(httpBase, wsUrl, stats);
    const syncMs = performance.now() - t0;
    const initBytes = stats.wsBytesReceived;

    await act(async () => {
      root.render(
        React.createElement(TraditionalConsole, {
          useStore,
          stats,
          renderCount: MOUNTED_ROWS,
          coarse,
        })
      );
    });

    assert.equal(container.querySelector("#cat")?.textContent, "6");

    // Reset counters after initial mount so we measure live update cost purely
    stats.selectorCalls = 0;
    stats.listRenders = 0;
    stats.targetRowRenders = 0;
    stats.unrelatedRowRenders = 0;
    stats.totalRowRenders = 0;
    stats.taskListRenders = 0;
    stats.configRenders = 0;
    const bytesBeforeBurst = stats.wsBytesReceived;

    const burstStart = performance.now();
    for (let tick = 1; tick <= TICKS; tick++) {
      await act(async () => {
        await useStore.getState().triggerBurst(BURST_LEAVES, tick, mode);
        await waitUntil(() => useStore.getState().tick === tick);
      });
    }
    const burstMs = performance.now() - burstStart;
    const burstBytes = stats.wsBytesReceived - bytesBeforeBurst;

    // Verify rendered DOM reflects latest value
    assert.ok(container.querySelector("#devs")?.textContent?.includes(`dev_0010:${TICKS * 100 + 10}`));

    // Capture burst-only render metrics before functional tests
    const burstMetrics = {
      label,
      syncMs,
      initKB: initBytes / 1024,
      burstMs,
      burstKB: burstBytes / 1024,
      bytesPerUpdate: burstBytes / (TICKS * BURST_LEAVES),
      totalRowRenders: stats.totalRowRenders,
      targetRowRenders: stats.targetRowRenders,
      unrelatedRowRenders: stats.unrelatedRowRenders,
      listRenders: stats.listRenders,
      taskListRenders: stats.taskListRenders,
      configRenders: stats.configRenders,
      selectorCalls: stats.selectorCalls,
    };

    // Functional parity checks: task CRUD + config update + reverse toast
    await act(async () => {
      await useStore.getState().startTask("t1", "Pick");
      await waitUntil(() => Boolean(useStore.getState().tasks.t1));
      await useStore.getState().cancelTask("t1");
      await waitUntil(() => useStore.getState().tasks.t1?.status === "canceled");
      await useStore.getState().removeTask("t1");
      await waitUntil(() => !useStore.getState().tasks.t1);
      await useStore.getState().setGain(2.75);
      await waitUntil(() => useStore.getState().config.gain === 2.75);
      const notifyRes = await useStore.getState().triggerNotify("Alert!");
      assert.equal(notifyRes.ok, true);
      assert.equal(notifyRes.from_js.displayed, true);
    });
    assert.equal(container.querySelector("#cfg")?.textContent, "auto:2.75");
    assert.equal(container.querySelector("#toasts")?.textContent, "1");

    return burstMetrics;
  } finally {
    await act(async () => root.unmount());
    useStore.getState().disconnect();
    container.remove();
    killProc(proc);
  }
}

async function benchVe({ port, label }) {
  data.reset();
  asset.unmountAll();
  cmd.clear();

  const proc = await startPyServer("ve_app/backend.py", port);
  const container = document.createElement("div");
  document.body.appendChild(container);
  const root = createRoot(container);
  const stats = createVeStats();
  let link = null;

  try {
    const httpBase = `http://127.0.0.1:${port}`;
    const wsUrl = `ws://127.0.0.1:${port}/ws`;

    const t0 = performance.now();
    link = await connectVeConsole(httpBase, wsUrl);
    const syncMs = performance.now() - t0;
    const initBytes = link.stats.bytesReceived;

    await act(async () => {
      root.render(React.createElement(VeConsole, { renderCount: MOUNTED_ROWS, stats }));
    });

    assert.equal(container.querySelector("#cat")?.textContent, "6");

    // Reset counters after initial mount
    stats.listRenders = 0;
    stats.targetRowRenders = 0;
    stats.unrelatedRowRenders = 0;
    stats.totalRowRenders = 0;
    stats.taskListRenders = 0;
    stats.configRenders = 0;
    const bytesBeforeBurst = link.stats.bytesReceived;

    const burstStart = performance.now();
    for (let tick = 1; tick <= TICKS; tick++) {
      await act(async () => {
        const res = await cmd.run("sim.burst", { count: BURST_LEAVES, tick });
        assert.equal(res.isSuccess(), true);
        await waitUntil(() => d("system/tick").get() === tick);
      });
    }
    const burstMs = performance.now() - burstStart;
    const burstBytes = link.stats.bytesReceived - bytesBeforeBurst;

    assert.ok(container.querySelector("#devs")?.textContent?.includes(`dev_0010:${TICKS * 100 + 10}`));

    const burstMetrics = {
      label,
      syncMs,
      initKB: initBytes / 1024,
      burstMs,
      burstKB: burstBytes / 1024,
      bytesPerUpdate: burstBytes / (TICKS * BURST_LEAVES),
      totalRowRenders: stats.totalRowRenders,
      targetRowRenders: stats.targetRowRenders,
      unrelatedRowRenders: stats.unrelatedRowRenders,
      listRenders: stats.listRenders,
      taskListRenders: stats.taskListRenders,
      configRenders: stats.configRenders,
      selectorCalls: 0, // VE subscribes directly to the exact Data node — O(1), zero selector scan!
    };

    // Functional parity checks: task CRUD + direct bidirectional Data write-back + reverse RPC ui.toast
    await act(async () => {
      await cmd.run("task.start", { id: "t1", title: "Pick" });
      await waitUntil(() => d("tasks/t1", false) !== null);
      await cmd.run("task.cancel", { id: "t1" });
      await waitUntil(() => d("tasks/t1").get() === "canceled");
      await cmd.run("task.remove", { id: "t1" });
      await waitUntil(() => d("tasks/t1", false) === null);
      d("config/gain").set(2.75);
      await sleep(80);
      const notifyRes = await cmd.run("sim.notify", { msg: "Alert!" });
      assert.equal(notifyRes.isSuccess(), true);
      assert.equal(notifyRes.data.ok, true);
      assert.equal(notifyRes.data.from_js.displayed, true);
    });
    assert.equal(container.querySelector("#cfg")?.textContent, "auto:2.75");
    assert.equal(container.querySelector("#toasts")?.textContent, "1");
    // Bonus: zero-code HTTP observability on VE Python backend
    const liveGain = await fetch(`${httpBase}/at/config/gain`).then((r) => r.json());
    assert.equal(liveGain, 2.75);

    return burstMetrics;
  } finally {
    await act(async () => root.unmount());
    link?.close();
    container.remove();
    killProc(proc);
  }
}

// --- Run all 3 benchmarks ---

const tradPyLoc = countLoc(path.resolve(__dirname, "traditional/backend.py"));
const tradTsLoc = countLoc(path.resolve(__dirname, "traditional/frontend.tsx"));
const vePyLoc = countLoc(path.resolve(__dirname, "ve_app/backend.py"));
const veTsLoc = countLoc(path.resolve(__dirname, "ve_app/frontend.tsx"));

const r1 = await benchTraditional({
  port: 12311,
  mode: "snapshot",
  coarse: true,
  label: "Traditional (AI Typical: Snapshot + Coarse Store)",
});

const r2 = await benchTraditional({
  port: 12312,
  mode: "delta",
  coarse: false,
  label: "Traditional (Hand-Tuned: Delta WS + Leaf Selectors)",
});

const r3 = await benchVe({
  port: 12313,
  label: "VE (ve-py + ve-js + ve/react)",
});

const report = {
  workload: {
    devices: DEVICES,
    totalNodes: DEVICES * 11 + 4,
    mountedReactRows: MOUNTED_ROWS,
    ticks: TICKS,
    mutatedLeavesPerTick: BURST_LEAVES,
    totalUpdates: TICKS * BURST_LEAVES,
  },
  loc: {
    traditional: {
      backend: tradPyLoc,
      frontend: tradTsLoc,
      totalCode: tradPyLoc.code + tradTsLoc.code,
      totalLines: tradPyLoc.total + tradTsLoc.total,
    },
    ve: {
      backend: vePyLoc,
      frontend: veTsLoc,
      totalCode: vePyLoc.code + veTsLoc.code,
      totalLines: vePyLoc.total + veTsLoc.total,
    },
  },
  results: [r1, r2, r3],
};

console.log("\n=== BENCHMARK_JSON_START ===");
console.log(JSON.stringify(report, null, 2));
console.log("=== BENCHMARK_JSON_END ===");
