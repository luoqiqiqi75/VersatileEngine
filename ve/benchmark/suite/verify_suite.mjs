/**
 * Headless smoke verifier for ve/benchmark/suite/server.py.
 * Launches the unified suite server and verifies every backend endpoint, VE command,
 * BinS interop, lazy subscription, Plain WS baseline, and HTML page serving.
 */

import assert from "node:assert/strict";
import { spawn, spawnSync } from "node:child_process";
import path from "node:path";
import { fileURLToPath } from "node:url";

import ve, { Data, VeLink, cmd, schema } from "../../js/ve/dist/index.js";

const __dirname = path.dirname(fileURLToPath(import.meta.url));
const repoRoot = path.resolve(__dirname, "../../..");
const port = 12485;

function sleep(ms) {
  return new Promise((r) => setTimeout(r, ms));
}

async function waitUntil(pred, timeoutMs = 10000) {
  const deadline = Date.now() + timeoutMs;
  while (Date.now() < deadline) {
    if (await pred()) return;
    await sleep(20);
  }
  throw new Error("Timed out");
}

function startServer() {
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
        "-W",
        "default",
        path.resolve(__dirname, "server.py"),
        String(port),
      ],
      { cwd: repoRoot, stdio: ["ignore", "pipe", "pipe"] }
    );
    let stderr = "";
    let ready = false;
    proc.stdout.on("data", (c) => {
      const t = c.toString();
      if (!ready && t.includes("READY")) {
        ready = true;
        waitUntil(async () => {
          try {
            return (await fetch(`http://127.0.0.1:${port}/health`)).ok;
          } catch {
            return false;
          }
        }, 10000)
          .then(() => resolve({ proc, getStderr: () => stderr }))
          .catch(reject);
      }
    });
    proc.stderr.on("data", (c) => (stderr += c.toString()));
    proc.on("exit", (code) => {
      if (!ready) reject(new Error(`Server exited (${code}): ${stderr}`));
    });
  });
}

const { proc, getStderr } = await startServer();
let link = null;

try {
  // 1. Page & static assets (including snippets.js & app.js)
  const html = await fetch(`http://127.0.0.1:${port}/`).then((r) => r.text());
  assert.ok(html.includes("Data / Command"));
  assert.ok(html.includes("data-js") && html.includes("cmd-mix"));
  const snipResp = await fetch(`http://127.0.0.1:${port}/static/snippets.js`);
  assert.equal(snipResp.ok, true);

  // 2. Connect VE link (no root subscribe, like dashboard boot)
  const wsUrl = `ws://127.0.0.1:${port}/ws`;
  link = await ve.connect(wsUrl, { subscribeRoot: false, reconnect: false });

  // 3. Page 2: bench.py_data (Python Data CRUD + Events + Memory + small-node 3000x6)
  const pyData = await cmd.run("bench.py_data", { node_count: 20000 });
  assert.equal(pyData.isSuccess(), true);
  assert.ok(pyData.data.nodes >= 19800);
  assert.equal(pyData.data.ve_data.added_hits, 2000);
  assert.equal(pyData.data.ve_data.removed_hits, 2000);
  assert.ok(pyData.data.small_node_3000x6.asset_mem_mb > 0);
  console.log("[Page 2: Python Data CRUD/Events/Mem]", JSON.stringify(pyData.data));

  // 4. Page 5: bench.py_cmd (Python Command CRUD & Execution)
  const pyCmd = await cmd.run("bench.py_cmd", { cmd_count: 500, calls: 10000 });
  assert.equal(pyCmd.isSuccess(), true);
  assert.equal(pyCmd.data.err_isolated, true);
  assert.ok(pyCmd.data.ve.ops_per_sec > 10000);
  console.log("[Page 5: Python Command CRUD/Exec]", JSON.stringify(pyCmd.data));

  // 5. Page 6: Forward RPC (VE WS vs Plain HTTP) + Reverse RPC + Dynamic CRUD
  const httpEcho = await fetch(`http://127.0.0.1:${port}/plain/rpc_echo`, {
    method: "POST",
    headers: { "Content-Type": "application/json" },
    body: JSON.stringify({ seq: 7, payload: "hi" }),
  }).then((r) => r.json());
  assert.equal(httpEcho.seq, 7);
  const veEcho = await cmd.run("bench.rpc_echo", { seq: 7, payload: "hi" });
  assert.equal(veEcho.isSuccess(), true);
  assert.equal(veEcho.data.seq, 7);

  // 6. Page 3: lazy subscription + 5-client fan-out + zero echo + reconnect
  const lazyRoot = new Data("");
  const lazyLink = new VeLink(wsUrl, "", {
    subscribeRoot: false,
    subscribePaths: ["big/g00"],
    reconnect: false,
    rootGetter: () => lazyRoot,
  });
  await lazyLink.connect();
  assert.equal(lazyRoot.at("big/g00").count(), 100);
  lazyLink.close();

  const clients = [];
  for (let i = 0; i < 5; i++) {
    const r = new Data("");
    const l = new VeLink(wsUrl, "", {
      subscribeRoot: false,
      subscribePaths: [{ path: "collab/val", depth: 0 }],
      reconnect: false,
      rootGetter: () => r,
    });
    await l.connect();
    const item = { root: r, link: l, events: 0 };
    clients.push(item);
    r.at("collab/val").onChanged(() => item.events++);
  }
  await clients[0].link.set("collab/val", 55555);
  await waitUntil(() => clients.every((c) => c.root.get("collab/val") === 55555));
  await sleep(60);
  assert.deepEqual(
    clients.map((c) => c.events),
    [1, 1, 1, 1, 1],
    "All 5 clients receive exactly 1 event with 0 echo"
  );
  for (const c of clients) c.link.close();

  // 5. Suite 6a cross-language BinS (Python -> JS)
  const binBuf = new Uint8Array(await fetch(`http://127.0.0.1:${port}/bench/bins`).then((r) => r.arrayBuffer()));
  const decoded = new Data("interop");
  assert.equal(schema.toData("bin", decoded, binBuf), true);
  assert.equal(decoded.get(), "root-value");
  assert.equal(decoded.get("item#1"), "second");
  assert.equal(decoded.get("#3"), "anon0");
  assert.equal(decoded.get("raw")[4], 0xff);

  // 6. Suite 6c Envelope v2.1 `async: true` + flat `batch`
  let accepted = false;
  const asyncJob = await link.call(
    "bench.async_job",
    { payload: "smoke" },
    { async: true, onAccepted: () => (accepted = true) }
  );
  assert.equal(accepted, true);
  assert.equal(asyncJob.isSuccess(), true);
  assert.equal(asyncJob.data.upper, "SMOKE");
  const flatBatch = await link.batch([
    { cmd: "bench.rpc_echo", params: { seq: 1, payload: "a" } },
    { cmd: "bench.rpc_echo", params: { seq: 2, payload: "b" } },
  ]);
  assert.equal(flatBatch.length, 2);
  assert.equal(flatBatch[0].seq, 1);
  assert.equal(flatBatch[1].seq, 2);

  // 7. Plain WS endpoint smoke check
  const pws = new WebSocket(`ws://127.0.0.1:${port}/plain/ws`);
  await new Promise((r, j) => {
    pws.onopen = r;
    pws.onerror = j;
  });
  const gotPlain = new Promise((r) => (pws.onmessage = (e) => r(JSON.parse(String(e.data)))));
  await fetch(`http://127.0.0.1:${port}/plain/burst`, {
    method: "POST",
    headers: { "Content-Type": "application/json" },
    body: JSON.stringify({ count: 10, tick: 1, mode: "delta" }),
  });
  const plainMsg = await gotPlain;
  assert.equal(plainMsg.tick, 1);
  pws.close();

  assert.ok(!getStderr().includes("DeprecationWarning"), `Unexpected warning: ${getStderr()}`);
  console.log("ALL 6 BENCHMARK SUITE BACKEND & PROTOCOL CHECKS PASSED!");
} finally {
  link?.close();
  if (process.platform === "win32" && proc.pid) {
    spawnSync("taskkill", ["/F", "/T", "/PID", String(proc.pid)], { stdio: "ignore" });
  } else {
    proc.kill();
  }
}
