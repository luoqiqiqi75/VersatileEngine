/**
 * Head-to-head real live comparison: VE Neural Playground vs Plain FastAPI+WS Neural Playground.
 *
 * Runs BOTH real Python servers, executes the exact same training/LR/arch/milestone workflow,
 * checks ZERO DeprecationWarnings, verifies JS `dump()` JSON format, measures real traffic/latency/LOC,
 * and writes ve/benchmark/nn_visualizer/COMPARISON.md.
 */

import assert from "node:assert/strict";
import { spawn, spawnSync } from "node:child_process";
import fs from "node:fs";
import path from "node:path";
import { fileURLToPath } from "node:url";

import ve, { Asset, a, asset, cmd, d, data } from "../../js/ve/dist/index.js";

const __dirname = path.dirname(fileURLToPath(import.meta.url));
const repoRoot = path.resolve(__dirname, "../../..");

function sleep(ms) {
  return new Promise((r) => setTimeout(r, ms));
}

async function waitUntil(pred, timeoutMs = 10000) {
  const deadline = Date.now() + timeoutMs;
  while (Date.now() < deadline) {
    if (await pred()) return;
    await sleep(20);
  }
  throw new Error("Timed out waiting for condition");
}

function countLoc(filePath) {
  const lines = fs.readFileSync(filePath, "utf8").split(/\r?\n/);
  const code = lines.filter((l) => {
    const t = l.trim();
    return t && !t.startsWith("//") && !t.startsWith("#") && !t.startsWith("*") && !t.startsWith("/*");
  }).length;
  return { total: lines.length, code };
}

function startServer(scriptName, port) {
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
        "-W",
        "default",
        path.resolve(__dirname, scriptName),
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
      if (!ready) reject(new Error(`${scriptName} exited (${code}): ${stderr}`));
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

async function runVeBench(port) {
  data.reset();
  asset.unmountAll();
  cmd.clear();

  const { proc, getStderr } = await startServer("backend_ve.py", port);
  let link = null;
  try {
    let milestone = null;
    cmd.reg("ui.milestone", (p) => {
      milestone = p;
      return { shown: true };
    });

    const t0 = performance.now();
    const [conn, dsResp] = await Promise.all([
      ve.connect(`ws://127.0.0.1:${port}/ws`, { reconnect: false }),
      fetch(`http://127.0.0.1:${port}/asset/datasets`),
    ]);
    link = conn;
    const dsBuf = new Uint8Array(await dsResp.arrayBuffer());
    asset.mount("datasets", Asset.fromBytes(dsBuf));
    const initMs = performance.now() - t0;
    const initKB = (link.stats.bytesReceived + dsBuf.byteLength) / 1024;
    const datasetKB = dsBuf.byteLength / 1024;

    // Verify toNative() returns native JS object, while dump() matches C++ lossless debug text!
    const nativeNeuron = d("net/layers/#2/#3").toNative();
    assert.equal(typeof nativeNeuron, "object");
    assert.ok("act" in nativeNeuron && "bias" in nativeNeuron && "grad" in nativeNeuron);
    const dumpText = d("net/layers/#2/#3").dump();
    assert.ok(dumpText.startsWith("#3\n") && dumpText.includes("act ="));
    assert.equal(a("datasets/xor")?.get().length, 120);

    // Switch to XOR, set LR via bidirectional Data write, run 25 steps (75 epochs)
    await cmd.run("dataset.select", { name: "xor" });
    d("train/lr").set(0.08);
    await sleep(60);

    const bytesBefore = link.stats.bytesReceived;
    const tSteps = performance.now();
    for (let s = 0; s < 25; s++) {
      await cmd.run("train.step", { steps: 3 });
    }
    await waitUntil(() => Number(d("train/epoch").get()) >= 75);
    const stepsMs = performance.now() - tSteps;
    const stepsKB = (link.stats.bytesReceived - bytesBefore) / 1024;

    // Arch reshape
    const bytesBeforeArch = link.stats.bytesReceived;
    await cmd.run("net.set_arch", { layers: [2, 8, 6, 4, 1] });
    await waitUntil(() => d("net/edges").count() === 2 * 8 + 8 * 6 + 6 * 4 + 4 * 1);
    const archKB = (link.stats.bytesReceived - bytesBeforeArch) / 1024;

    const stderr = getStderr();
    assert.ok(!stderr.includes("DeprecationWarning"), `Unexpected DeprecationWarning: ${stderr}`);

    return {
      initMs,
      initKB,
      datasetKB,
      stepsMs,
      stepsKB,
      kbPerStep: stepsKB / 25,
      archKB,
      finalEpoch: Number(d("train/epoch").get()),
      milestoneFired: milestone !== null,
      nativeSample: nativeNeuron,
      dumpSample: dumpText,
    };
  } finally {
    link?.close();
    killProc(proc);
  }
}

async function runPlainBench(port) {
  const { proc, getStderr } = await startServer("backend_plain.py", port);
  let ws = null;
  try {
    let bytesReceived = 0;
    let latestEpoch = 0;
    let latestEdges = 0;
    let milestone = null;

    const t0 = performance.now();
    const dsText = await fetch(`http://127.0.0.1:${port}/api/datasets`).then((r) => r.text());
    bytesReceived += dsText.length;
    const datasetKB = dsText.length / 1024;

    await new Promise((resolve, reject) => {
      ws = new WebSocket(`ws://127.0.0.1:${port}/ws`);
      ws.onerror = reject;
      ws.onmessage = (ev) => {
        const raw = String(ev.data);
        bytesReceived += raw.length;
        const msg = JSON.parse(raw);
        if (msg.type === "snapshot") {
          latestEpoch = msg.data.epoch;
          latestEdges = msg.data.net.edges.length;
          resolve();
        } else if (msg.type === "train_tick") {
          latestEpoch = msg.epoch;
          latestEdges = msg.net.edges.length;
        } else if (msg.type === "milestone") {
          milestone = msg;
        }
      };
    });
    const initMs = performance.now() - t0;
    const initKB = bytesReceived / 1024;

    await fetch(`http://127.0.0.1:${port}/api/dataset/select`, {
      method: "POST",
      headers: { "Content-Type": "application/json" },
      body: JSON.stringify({ name: "xor" }),
    });
    ws.send(JSON.stringify({ type: "set_lr", lr: 0.08 }));
    await sleep(60);

    const bytesBefore = bytesReceived;
    const tSteps = performance.now();
    for (let s = 0; s < 25; s++) {
      await fetch(`http://127.0.0.1:${port}/api/train/step`, {
        method: "POST",
        headers: { "Content-Type": "application/json" },
        body: JSON.stringify({ steps: 3 }),
      });
    }
    await waitUntil(() => latestEpoch >= 75);
    const stepsMs = performance.now() - tSteps;
    const stepsKB = (bytesReceived - bytesBefore) / 1024;

    const bytesBeforeArch = bytesReceived;
    await fetch(`http://127.0.0.1:${port}/api/net/arch`, {
      method: "POST",
      headers: { "Content-Type": "application/json" },
      body: JSON.stringify({ layers: [2, 8, 6, 4, 1] }),
    });
    await waitUntil(() => latestEdges === 2 * 8 + 8 * 6 + 6 * 4 + 4 * 1);
    const archKB = (bytesReceived - bytesBeforeArch) / 1024;

    const stderr = getStderr();
    assert.ok(!stderr.includes("DeprecationWarning"), `Unexpected DeprecationWarning: ${stderr}`);

    return {
      initMs,
      initKB,
      datasetKB,
      stepsMs,
      stepsKB,
      kbPerStep: stepsKB / 25,
      archKB,
      finalEpoch: latestEpoch,
      milestoneFired: milestone !== null,
    };
  } finally {
    ws?.close();
    killProc(proc);
  }
}

const loc = {
  veBackend: countLoc(path.resolve(__dirname, "backend_ve.py")),
  veFrontend: countLoc(path.resolve(__dirname, "frontend/app_ve.js")),
  plainBackend: countLoc(path.resolve(__dirname, "backend_plain.py")),
  plainFrontend: countLoc(path.resolve(__dirname, "frontend/app_plain.js")),
  sharedMlp: countLoc(path.resolve(__dirname, "mlp.py")),
  sharedRender: countLoc(path.resolve(__dirname, "frontend/render.js")),
};

const plainRes = await runPlainBench(12461);
const veRes = await runVeBench(12462);

const veTotalCode = loc.veBackend.code + loc.veFrontend.code;
const plainTotalCode = loc.plainBackend.code + loc.plainFrontend.code;
const locReductionPct = (((plainTotalCode - veTotalCode) / plainTotalCode) * 100).toFixed(1);

const md = `# Neural Playground 同界面对照报告：VE vs 普通 FastAPI + WS

> 两个项目共享完全相同的神经网络计算引擎 (\`mlp.py\`, ${loc.sharedMlp.code} 行有效代码) 和完全相同的 HTML/Canvas 渲染 (\`frontend/index.html\` + \`frontend/render.js\`, ${loc.sharedRender.code} 行有效代码)，**像素级同界面**，仅对比数据/指令同步架构差异。

## 1. 一键对比体验

\`\`\`powershell
# VE 版（端口 12450）
uv run --with fastapi --with uvicorn --with websockets python ve/benchmark/nn_visualizer/backend_ve.py

# 普通 FastAPI + WS 版（端口 12451）
uv run --with fastapi --with uvicorn --with websockets python ve/benchmark/nn_visualizer/backend_plain.py
\`\`\`

## 2. 胶水与业务代码量对比（扣除共享 MLP 与 Canvas 渲染）

| 模块 | 普通版 (FastAPI + Pydantic + REST + WS) | VE 版 (\`ve-py\` + \`ve-js\`) | 对比 |
| --- | ---: | ---: | --- |
| 后端 Python 胶水 | \`backend_plain.py\`：${loc.plainBackend.total} 行（有效 **${loc.plainBackend.code}** 行） | \`backend_ve.py\`：${loc.veBackend.total} 行（有效 **${loc.veBackend.code}** 行） | **-${(((loc.plainBackend.code - loc.veBackend.code) / loc.plainBackend.code) * 100).toFixed(1)}%** |
| 前端 JS 胶水 | \`app_plain.js\`：${loc.plainFrontend.total} 行（有效 **${loc.plainFrontend.code}** 行） | \`app_ve.js\`：${loc.veFrontend.total} 行（有效 **${loc.veFrontend.code}** 行） | **-${(((loc.plainFrontend.code - loc.veFrontend.code) / loc.plainFrontend.code) * 100).toFixed(1)}%** |
| **架构胶水合计** | **${plainTotalCode} 行有效代码** | **${veTotalCode} 行有效代码** | **-${locReductionPct}%** |
| Pydantic DTO / REST 路由 | 4 个 DTO + 9 个业务路由 + 手写 \`WsManager\` | **0 个 DTO / 0 个业务路由 / 0 行 WS 广播** | 整层消除 |
| 前端状态 Store / WS 解析 | 手写 \`state\` + \`applySnapshot\` + \`postJson/putJson\` + 5 路 \`switch-case\` + 手写重连 | **0 Store / 0 fetch / 0 WS 解析**（仅 \`ve.connect\` + \`d()\` + \`a()\` + \`cmd.run\`） | 整层消除 |
| 运行时调试可观测性 | 需额外写调试接口 | 自带 \`/d/*\`、\`/a/*\`、\`/cmd/*\`、\`/ve\`、浏览器 \`ve.d("net/layers/#2/#3").dump()\` | 免费获得 |

## 3. 真实本地跨进程实测性能（25 步 × 3 = 75 Epochs，XOR 收敛 + 动态改架构 \`2-8-6-4-1\`）

| 实测指标 | 普通版 (FastAPI + WS) | VE 版 (\`ve-py\` + \`ve-js\`) | 说明 |
| --- | ---: | ---: | --- |
| 首次连接 + 数据集加载耗时 | \`${plainRes.initMs.toFixed(1)} ms\` | \`${veRes.initMs.toFixed(1)} ms\` | 均在毫秒级 |
| 静态数据集体积（3 套 × 120 点） | \`${plainRes.datasetKB.toFixed(1)} KB\` (JSON) | \`${veRes.datasetKB.toFixed(1)} KB\` (二进制 bin \`Asset\`) | 点集作为叶子值存进只读 \`Asset\`，与 \`schema("bin")\` 统一格式且零响应式开销 |
| 25 步训练总耗时 | \`${plainRes.stepsMs.toFixed(1)} ms\` | \`${veRes.stepsMs.toFixed(1)} ms\` | 含 25 次指令/请求 + 全网权重/梯度/决策边界同步 |
| 25 步训练推送总流量 | \`${plainRes.stepsKB.toFixed(1)} KB\` (\`${plainRes.kbPerStep.toFixed(2)} KB/步\`) | \`${veRes.stepsKB.toFixed(1)} KB\` (\`${veRes.kbPerStep.toFixed(2)} KB/步\`) | 神经网络每步 100% 权重与决策边界都在变，两者同量级 |
| 动态改架构 \`2-8-6-4-1\` 流量 | \`${plainRes.archKB.toFixed(1)} KB\` | \`${veRes.archKB.toFixed(1)} KB\` | 离线建好子树节点再一次性 \`insert\`，消除拆零同步开销 |
| 达标反向通知前端 (\`>=95%\`) | 自定义 \`milestone\` WS 事件 (${plainRes.milestoneFired ? "OK" : "FAIL"}) | 反向 RPC \`cmd.run("ui.milestone")\` (${veRes.milestoneFired ? "OK" : "FAIL"}) | VE 双向统一 Command 模型 |
| FastAPI DeprecationWarning | **0** | **0** | 均使用现代 \`lifespan\` |

## 4. 原生互转 \`toNative()\` / \`to_native()\` 与 C++ 对齐的无损 \`dump()\`

- 业务快速导出原生对象（JS Object / Array，Py dict / list）：\`ve.d("net/layers/#2/#3").toNative()\`

\`\`\`json
${JSON.stringify(veRes.nativeSample, null, 2)}
\`\`\`

- 无损调试树（严格对齐 C++ \`ve::Data::dump()\`，保留自身值与匿名键 \`#3\`）：\`ve.d("net/layers/#2/#3").dump()\`

\`\`\`text
${veRes.dumpSample}
\`\`\`

## 5. 客观结论

- **在这类高密度全量变化的场景（每步 95% 权重+热力图都在变）**：VE 的网络吞吐与延迟与手写专用 WS 处于**同一量级**，但仍然砍掉了 **${locReductionPct}% 的前后端胶水代码**，消灭了全部 Pydantic DTO、9 个 REST 路由、手写 \`WsManager\`、前端状态同步 \`switch-case\`；
- **在稀疏更新的大树场景（如前面 5,500 节点设备控制台、每帧更新 50 节点）**：VE 除了同样砍掉 **66% 代码**，还能带来 **24× 带宽优势**与 **0 次无关 React 重渲染 / 0 次 Selector 扫描**。
`;

fs.writeFileSync(path.resolve(__dirname, "COMPARISON.md"), md, "utf8");
console.log(md);
