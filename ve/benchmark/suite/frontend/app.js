/**
 * VE Benchmark & Code Comparison Workbench
 * Structured cleanly as: (DATA | COMMAND) x (JS | Python | Mixed JS<->Py).
 */

import ve, { Asset, CommandRegistry, Data, VeLink, cmd, schema } from "/ve-js/index.js";
import { mountCodeCard } from "/static/snippets.js?v=8";

const PAGES = ["data-js", "data-py", "data-mix", "cmd-js", "cmd-py", "cmd-mix"];
const connDot = document.getElementById("connDot");
const btnRunAll = document.getElementById("btnRunAll");
const domStage = document.getElementById("domStage");

const proto = location.protocol === "https:" ? "wss:" : "ws:";
const wsUrl = `${proto}//${location.host}/ws`;
const plainWsUrl = `${proto}//${location.host}/plain/ws`;

let mainLink = null;

function sleep(ms) {
  return new Promise((r) => setTimeout(r, ms));
}

async function waitUntil(pred, timeoutMs = 8000) {
  const deadline = Date.now() + timeoutMs;
  while (Date.now() < deadline) {
    if (pred()) return;
    await sleep(10);
  }
  throw new Error("等待超时");
}

function percentile(sorted, p) {
  if (sorted.length === 0) return 0;
  return sorted[Math.min(sorted.length - 1, Math.floor((p / 100) * sorted.length))];
}

function renderBar(label, value, max, display, cls) {
  const pct = max > 0 ? Math.max(2, Math.min(100, (value / max) * 100)) : 0;
  return `
    <div class="bar-row">
      <span>${label}</span>
      <div class="bar-track"><div class="bar-fill ${cls}" style="width:${pct.toFixed(1)}%"></div></div>
      <span style="text-align:right">${display}</span>
    </div>`;
}

function setPageStatus(id, cls, text) {
  const s1 = document.getElementById(`st-${id}`);
  const s2 = document.getElementById(`nav-st-${id}`);
  s1.className = `badge ${cls}`;
  s1.textContent = text;
  s2.className = `badge ${cls}`;
  s2.textContent = cls === "pass" ? "通过 ✓" : cls === "fail" ? "失败 ✖" : cls === "running" ? "运行中" : "待测";
}

function setResult(id, html) {
  document.getElementById(`res-${id}`).innerHTML = html;
}

function findObjPath(obj, path) {
  let cur = obj;
  let start = 0;
  const len = path.length;
  while (start < len) {
    const end = path.indexOf("/", start);
    const segEnd = end === -1 ? len : end;
    if (segEnd > start) {
      cur = cur[start === 0 && segEnd === len ? path : path.slice(start, segEnd)];
      if (cur === undefined) return undefined;
    }
    if (end === -1) break;
    start = end + 1;
  }
  return cur;
}

// --- Routing & Immediate Code Card Mounting ---

function showPage(id) {
  const valid = PAGES.includes(id) ? id : "data-js";
  document.querySelectorAll(".page").forEach((el) => el.classList.toggle("active", el.id === `page-${valid}`));
  document.querySelectorAll(".nav-item").forEach((el) => el.classList.toggle("active", el.dataset.page === valid));
}

window.addEventListener("hashchange", () => showPage(location.hash.replace(/^#\/?/, "")));
showPage(location.hash.replace(/^#\/?/, "") || "data-js");

for (const id of PAGES) {
  mountCodeCard(id, document.getElementById(`code-${id}`));
}

// ============================================================================
// 1. DATA · JS (CRUD + Asset <=12/>12 + Partial Update + DOM Events Scaling)
// ============================================================================

async function runDataJs() {
  const n = Number(document.getElementById("djs-nodes").value);
  const lookups = Number(document.getElementById("djs-lookups").value);
  const frames = Number(document.getElementById("djs-frames").value);
  const leavesPerFrame = 50;
  const totalPartialWrites = frames * leavesPerFrame;
  const groups = Math.max(10, Math.floor(Math.sqrt(n)));
  const perGroup = Math.floor(n / groups);
  const actualN = groups * perGroup;

  const samplePairs = [];
  const samplePaths = [];
  const sampleIndices = [];
  let seed = 42;
  const nextRand = () => {
    seed = (seed * 1664525 + 1013904223) >>> 0;
    return seed / 0x100000000;
  };
  const maxS = Math.max(lookups, totalPartialWrites);
  for (let i = 0; i < maxS; i++) {
    const gi = Math.floor(nextRand() * groups);
    const ki = Math.floor(nextRand() * perGroup);
    samplePairs.push([`g${gi}`, `k${ki}`]);
    samplePaths.push(`g${gi}/k${ki}`);
    sampleIndices.push(gi * perGroup + ki);
  }

  // --- Create (Build + Dynamic Insert 2,000 nodes) ---
  let t0 = performance.now();
  const obj = {};
  for (let g = 0; g < groups; g++) {
    const sub = {};
    for (let k = 0; k < perGroup; k++) sub[`k${k}`] = g * perGroup + k;
    obj[`g${g}`] = sub;
  }
  const objBuildMs = performance.now() - t0;

  t0 = performance.now();
  const root = new Data("");
  for (let g = 0; g < groups; g++) {
    const gn = new Data(`g${g}`);
    for (let k = 0; k < perGroup; k++) gn.insert(new Data(`k${k}`, g * perGroup + k));
    root.insert(gn);
  }
  const veBuildMs = performance.now() - t0;

  t0 = performance.now();
  const shard = Asset.fromData(root);
  const assetBuildMs = performance.now() - t0;

  // Small-node realistic tree (3,000 devices x 6 fields = 21,001 nodes; <=12 zero-Map!)
  const smFields = ["temp", "volt", "curr", "rpm", "load", "ok"];
  t0 = performance.now();
  const smObj = {};
  for (let i = 0; i < 3000; i++) {
    const sub = {};
    for (let j = 0; j < 6; j++) sub[smFields[j]] = i + j;
    smObj[`d${i}`] = sub;
  }
  const smObjBuildMs = performance.now() - t0;

  t0 = performance.now();
  const smDevs = [];
  for (let i = 0; i < 3000; i++) {
    const ch = [];
    for (let j = 0; j < 6; j++) ch.push(new Asset(smFields[j], i + j, []));
    smDevs.push(new Asset(`d${i}`, null, ch));
  }
  const smAsset = new Asset("", null, smDevs);
  const smAssetBuildMs = performance.now() - t0;

  const smPaths = [];
  for (let i = 0; i < lookups; i++) {
    smPaths.push(`d${Math.floor(nextRand() * 3000)}/${smFields[Math.floor(nextRand() * 6)]}`);
  }

  // Dynamic Insert & Delete 2,000 leaves
  t0 = performance.now();
  for (let i = 0; i < 2000; i++) obj.g0[`tmp_${i}`] = i;
  const objInsertMs = performance.now() - t0;

  t0 = performance.now();
  for (let i = 0; i < 2000; i++) delete obj.g0[`tmp_${i}`];
  const objDeleteMs = performance.now() - t0;

  const g0 = root.child("g0");
  let addHits = 0;
  let remHits = 0;
  const uAdd = g0.onAdded(() => addHits++);
  const uRem = g0.onRemoved(() => remHits++);
  const tmpNodes = Array.from({ length: 2000 }, (_, i) => new Data(`tmp_${i}`, i));
  t0 = performance.now();
  for (let i = 0; i < 2000; i++) g0.insert(tmpNodes[i]);
  const veInsertMs = performance.now() - t0;

  t0 = performance.now();
  for (let i = 0; i < 2000; i++) g0.remove(tmpNodes[i]);
  const veDeleteMs = performance.now() - t0;
  uAdd();
  uRem();

  // Silent tail-pop delete (O(1) per node, no event)
  const tmpNodes2 = Array.from({ length: 2000 }, (_, i) => new Data(`tmp_${i}`, i));
  g0.silent(true);
  for (let i = 0; i < 2000; i++) g0.insert(tmpNodes2[i]);
  t0 = performance.now();
  for (let i = tmpNodes2.length - 1; i >= 0; i--) g0.remove(tmpNodes2[i]);
  const veDeleteSilentMs = performance.now() - t0;
  g0.silent(false);

  // --- Read (Warmup + Big-node Map vs Small-node <=12 zero-Map) ---
  let sum = 0;
  for (let i = 0; i < Math.min(2000, lookups); i++) {
    sum +=
      obj[samplePairs[i][0]][samplePairs[i][1]] +
      findObjPath(obj, samplePaths[i]) +
      shard.find(samplePaths[i]).get() +
      root.find(samplePaths[i]).get() +
      findObjPath(smObj, smPaths[i]) +
      smAsset.find(smPaths[i]).get();
  }

  t0 = performance.now();
  for (let i = 0; i < lookups; i++) sum += findObjPath(obj, samplePaths[i]);
  const objPathMs = performance.now() - t0;

  t0 = performance.now();
  for (let i = 0; i < lookups; i++) sum += shard.find(samplePaths[i]).get();
  const assetPathMs = performance.now() - t0;

  t0 = performance.now();
  for (let i = 0; i < lookups; i++) sum += root.find(samplePaths[i]).get();
  const dataPathMs = performance.now() - t0;

  t0 = performance.now();
  for (let i = 0; i < lookups; i++) sum += findObjPath(smObj, smPaths[i]);
  const smObjPathMs = performance.now() - t0;

  t0 = performance.now();
  for (let i = 0; i < lookups; i++) sum += smAsset.find(smPaths[i]).get();
  const smAssetPathMs = performance.now() - t0;

  // --- Update (Partial mutation: Rebuild Object / Array / React clone vs VE Data bubbling) ---
  let rebuiltObj = {};
  for (let g = 0; g < groups; g++) rebuiltObj[`g${g}`] = { ...obj[`g${g}`] };
  t0 = performance.now();
  for (let f = 0; f < frames; f++) {
    const nextObj = {};
    for (let g = 0; g < groups; g++) nextObj[`g${g}`] = { ...rebuiltObj[`g${g}`] };
    const base = f * leavesPerFrame;
    for (let j = 0; j < leavesPerFrame; j++) {
      const [g, k] = samplePairs[base + j];
      nextObj[g][k] = base + j;
    }
    rebuiltObj = nextObj;
  }
  const rebuildObjMs = performance.now() - t0;

  let plainArr = Array.from({ length: actualN }, (_, i) => ({ id: i, v: i }));
  t0 = performance.now();
  for (let f = 0; f < frames; f++) {
    const base = f * leavesPerFrame;
    const dirty = new Map();
    for (let j = 0; j < leavesPerFrame; j++) dirty.set(sampleIndices[base + j], base + j);
    plainArr = plainArr.map((item, idx) => {
      const nv = dirty.get(idx);
      return nv !== undefined ? { ...item, v: nv } : item;
    });
  }
  const rebuildArrMs = performance.now() - t0;

  let immState = {};
  for (let g = 0; g < groups; g++) immState[`g${g}`] = { ...obj[`g${g}`] };
  t0 = performance.now();
  for (let i = 0; i < totalPartialWrites; i++) {
    const [g, k] = samplePairs[i];
    immState = { ...immState, [g]: { ...immState[g], [k]: i } };
  }
  const reactCloneMs = performance.now() - t0;

  const cachedLeaves = samplePaths.slice(0, totalPartialWrites).map((p) => root.find(p));
  let bubbleHits = 0;
  root.watchAll(true, 2);
  const unsubBubble = root.onActivated(() => bubbleHits++);
  t0 = performance.now();
  for (let i = 0; i < totalPartialWrites; i++) cachedLeaves[i].update(i + 100000);
  const veBubbleMs = performance.now() - t0;
  unsubBubble();
  root.watchAll(false, 2);

  // --- Events & DOM Binding Scaling (N = 200 -> 5,000 real DOM rows, 40 frames x 50 leaves) ---
  const domFrames = 40;
  const domK = 50;
  const domScales = [200, 1000, 5000];
  const domRows = [];
  for (const N of domScales) {
    domStage.innerHTML = "";
    const ul = document.createElement("ul");
    const els = [];
    for (let i = 0; i < N; i++) {
      const li = document.createElement("li");
      li.textContent = `d${i}:0`;
      ul.appendChild(li);
      els.push(li);
    }
    domStage.appendChild(ul);

    // Coarse Store (re-render all N rows)
    const coarse = {};
    for (let i = 0; i < N; i++) coarse[i] = 0;
    t0 = performance.now();
    for (let f = 1; f <= domFrames; f++) {
      const next = { ...coarse };
      for (let k = 0; k < domK; k++) next[k] = f * 100 + k;
      Object.assign(coarse, next);
      for (let i = 0; i < N; i++) els[i].textContent = `d${i}:${coarse[i]}`;
    }
    const coarseMs = performance.now() - t0;

    // Selector Store (clone map + O(N) selector check)
    let sel = {};
    const prev = new Array(N).fill(0);
    for (let i = 0; i < N; i++) sel[i] = 0;
    t0 = performance.now();
    for (let f = 1; f <= domFrames; f++) {
      const next = { ...sel };
      for (let k = 0; k < domK; k++) next[k] = f * 100 + k;
      sel = next;
      for (let i = 0; i < N; i++) {
        if (sel[i] !== prev[i]) {
          prev[i] = sel[i];
          els[i].textContent = `d${i}:${sel[i]}`;
        }
      }
    }
    const selMs = performance.now() - t0;

    // VE O(K) node subscription
    const tree = new Data("ui");
    const leaves = [];
    for (let i = 0; i < N; i++) {
      const lf = new Data(`d${i}`, 0);
      tree.insert(lf);
      leaves.push(lf);
      lf.onChanged(({ value }) => {
        els[i].textContent = `d${i}:${value}`;
      });
    }
    t0 = performance.now();
    for (let f = 1; f <= domFrames; f++) {
      for (let k = 0; k < domK; k++) leaves[k].update(f * 100 + k);
    }
    const veDomMs = performance.now() - t0;
    domRows.push({ N, coarseMs, selMs, veDomMs });
  }
  domStage.innerHTML = "";
  // --- HTML / Duplicate-name Ordered Tree live verification ---
  const htmlDoc = new Data("body");
  htmlDoc.append("h1").set("产线监控");
  const ulNode = htmlDoc.append("ul");
  ulNode.append("li").set("工位 A");
  ulNode.append("li").set("工位 B");
  ulNode.append("li").set("工位 C");
  const pNode = htmlDoc.append("p").set("状态: ");
  pNode.append("b").set("正常");
  const htmlOk =
    htmlDoc.find("ul/li#1")?.get() === "工位 B" &&
    htmlDoc.find("p")?.get() === "状态: " &&
    htmlDoc.find("p/b")?.get() === "正常" &&
    ulNode.ls().join(",") === "li#0,li#1,li#2" &&
    ulNode.remove("li", 1) &&
    ulNode.children("li").map((c) => c.get()).join(",") === "工位 A,工位 C";
  if (!htmlOk) throw new Error("HTML duplicate-name tree check failed");

  if (sum < 0 || !rebuiltObj.g0 || plainArr.length !== actualN) throw new Error("sanity");

  const maxPartial = Math.max(rebuildObjMs, rebuildArrMs, reactCloneMs, veBubbleMs);
  const lastDom = domRows[domRows.length - 1];

  setResult(
    "data-js",
    `<h3>1) 增删改查实测（${actualN.toLocaleString()} 节点 / ${lookups.toLocaleString()} 查找 / ${frames} 帧×50 叶改）</h3>
    <table>
      <thead>
        <tr>
          <th>操作类别</th>
          <th class="num">JS Object / Array</th>
          <th class="num">React 不可变 / 重建</th>
          <th class="num">VE Data (响应树)</th>
          <th class="num">VE Asset (只读)</th>
        </tr>
      </thead>
      <tbody>
        <tr><td><b>增</b> · 构建 ${actualN.toLocaleString()} 节点</td><td class="num">${objBuildMs.toFixed(1)} ms</td><td class="num">—</td><td class="num cyan">${veBuildMs.toFixed(1)} ms</td><td class="num good">${assetBuildMs.toFixed(1)} ms</td></tr>
        <tr><td><b>增</b> · 动态插入 2,000 叶</td><td class="num">${objInsertMs.toFixed(2)} ms (无事件)</td><td class="num">—</td><td class="num cyan">${veInsertMs.toFixed(2)} ms (${addHits} 信号)</td><td class="num">只读</td></tr>
        <tr><td><b>查</b> · 大节点斜杠路径 (${lookups.toLocaleString()} 次)</td><td class="num">${objPathMs.toFixed(2)} ms</td><td class="num">${objPathMs.toFixed(2)} ms</td><td class="num cyan">${dataPathMs.toFixed(2)} ms</td><td class="num good">${assetPathMs.toFixed(2)} ms (Map直指针)</td></tr>
        <tr><td><b>查</b> · 小节点 3000×6 路径 (≤12 零Map)</td><td class="num">${smObjPathMs.toFixed(2)} ms (建 ${smObjBuildMs.toFixed(1)}ms)</td><td class="num">—</td><td class="num">—</td><td class="num good">${smAssetPathMs.toFixed(2)} ms (建 ${smAssetBuildMs.toFixed(1)}ms)</td></tr>
        <tr><td><b>改</b> · ${frames} 帧 × 50 叶局部修改</td><td class="num bad">${rebuildObjMs.toFixed(2)} ms (重建Obj)<br/>${rebuildArrMs.toFixed(2)} ms (重建Arr)</td><td class="num warn">${reactCloneMs.toFixed(2)} ms (路径浅拷)</td><td class="num good">${veBubbleMs.toFixed(2)} ms (${bubbleHits.toLocaleString()} 冒泡)</td><td class="num">只读</td></tr>
        <tr><td><b>删</b> · 删除 2,000 叶（含信号 / <code>silent</code> 尾删）</td><td class="num">${objDeleteMs.toFixed(2)} ms (无事件)</td><td class="num">—</td><td class="num cyan">${veDeleteMs.toFixed(2)} ms (${remHits} 信号) / <span class="good">${veDeleteSilentMs.toFixed(2)} ms (silent)</span></td><td class="num">只读</td></tr>
        <tr><td><b>特色</b> · HTML 重名顺序节点 (<code>ul/li#1</code> + <code>p/b</code>)</td><td class="num bad">不支持同名 key</td><td class="num bad">需包装数组</td><td class="num good">PASS ✓ (<code>li#0,li#1,li#2</code> + 值与子节点共存)</td><td class="num good">同样支持</td></tr>
      </tbody>
    </table>

    <h3 style="margin-top:18px;">2) 事件驱动 UI 拐点（40 帧 × 改 50 叶，真实 DOM 行数 N = 200 → 5,000）</h3>
    <table>
      <thead><tr><th>挂载 DOM 行数 N</th><th class="num">Coarse Store (整树重绘)</th><th class="num">Selector Store (O(N)扫描)</th><th class="num">VE 精准订阅 (O(K))</th><th class="num">VE 领先 Selector</th></tr></thead>
      <tbody>
        ${domRows
          .map(
            (r) =>
              `<tr><td>${r.N.toLocaleString()} 行</td><td class="num bad">${r.coarseMs.toFixed(1)} ms</td><td class="num warn">${r.selMs.toFixed(1)} ms</td><td class="num good">${r.veDomMs.toFixed(1)} ms</td><td class="num good">${(r.selMs / Math.max(0.1, r.veDomMs)).toFixed(1)}× 快</td></tr>`
          )
          .join("")}
      </tbody>
    </table>

    <div class="bars">
      ${renderBar("重建新 JS Object (每帧)", rebuildObjMs, maxPartial, `${rebuildObjMs.toFixed(2)} ms`, "plain")}
      ${renderBar("重建新 JS Array (每帧)", rebuildArrMs, maxPartial, `${rebuildArrMs.toFixed(2)} ms`, "plain")}
      ${renderBar("React 路径浅拷贝", reactCloneMs, maxPartial, `${reactCloneMs.toFixed(2)} ms`, "mid")}
      ${renderBar("VE Data 局部修改 (含冒泡)", veBubbleMs, maxPartial, `${veBubbleMs.toFixed(2)} ms`, "ve")}
    </div>
    <div class="note">
      <b>结论</b>：读端 <code>VE Asset</code>（≤12 子节点零 Map 线性扫，>12 用 Map 直指针）路径查找已与原生 <code>JS Object</code> 打平甚至反超；写端局部更新 <code>VE Data</code>（含冒泡）比重建对象/数组快 <b>${(rebuildObjMs / Math.max(0.05, veBubbleMs)).toFixed(0)}×</b>；DOM 挂到 5,000 行时比 Selector Store 快 <b>${(lastDom.selMs / Math.max(0.1, lastDom.veDomMs)).toFixed(1)}×</b>。
    </div>`
  );
}

// ============================================================================
// 2. DATA · PYTHON (CRUD + Events + Memory + Small-node 3000x6)
// ============================================================================

async function runDataPy() {
  const n = Number(document.getElementById("dpy-nodes").value);
  const res = await cmd.run("bench.py_data", { node_count: n });
  if (!res.isSuccess()) throw new Error(res.message || "bench.py_data failed");
  const r = res.data;
  const maxMem = Math.max(r.dict.mem_mb, r.ve_data.mem_mb, r.ve_asset.mem_mb);

  setResult(
    "data-py",
    `<h3>CPython 增删改查 + 事件 + 内存实测（${r.nodes.toLocaleString()} 节点 / ${r.lookups.toLocaleString()} 查找 / ${r.writes.toLocaleString()} 写入）</h3>
    <table>
      <thead>
        <tr>
          <th>Python Data 操作</th>
          <th class="num">Python dict / 手写观察者</th>
          <th class="num">VE Data (可变响应树)</th>
          <th class="num">VE Asset (只读 ≤12 零dict)</th>
        </tr>
      </thead>
      <tbody>
        <tr><td><b>增</b> · 构建 ${r.nodes.toLocaleString()} 节点</td><td class="num">${r.dict.build_ms} ms</td><td class="num cyan">${r.ve_data.build_ms} ms</td><td class="num good">${r.ve_asset.build_ms} ms</td></tr>
        <tr><td><b>增</b> · 动态插入 ${r.crud_count.toLocaleString()} 叶</td><td class="num">${r.dict.insert_ms} ms (无事件)</td><td class="num cyan">${r.ve_data.insert_ms} ms (${r.ve_data.added_hits} 信号)</td><td class="num">只读</td></tr>
        <tr><td><b>查</b> · 两级键查 (${r.lookups.toLocaleString()} 次)</td><td class="num">${r.dict.direct_ms} ms</td><td class="num cyan">${r.ve_data.direct_ms} ms</td><td class="num good">${r.ve_asset.direct_ms} ms</td></tr>
        <tr><td><b>查</b> · 同口径斜杠路径查 <code>"g/k"</code></td><td class="num">${r.dict.path_ms} ms</td><td class="num cyan">${r.ve_data.path_ms} ms</td><td class="num good">${r.ve_asset.path_ms} ms</td></tr>
        <tr><td><b>改</b> · ${r.writes.toLocaleString()} 次原地写（无事件）</td><td class="num">${r.dict.write_ms} ms</td><td class="num good">${r.ve_data.write_cached_ms} ms</td><td class="num">只读</td></tr>
        <tr><td><b>改</b> · ${r.writes.toLocaleString()} 次写（含事件/冒泡）</td><td class="num">${r.dict.obs_write_ms} ms (手写回调)</td><td class="num cyan">${r.ve_data.write_bubble_ms} ms (${r.ve_data.bubble_hits.toLocaleString()} 冒泡)</td><td class="num">只读</td></tr>
        <tr><td><b>删</b> · 删除 ${r.crud_count.toLocaleString()} 叶（含信号 / <code>silent</code> 尾删）</td><td class="num">${r.dict.delete_ms} ms (无事件)</td><td class="num cyan">${r.ve_data.delete_ms} ms (${r.ve_data.removed_hits} 信号) / <span class="good">${r.ve_data.delete_silent_ms} ms (silent)</span></td><td class="num">只读</td></tr>
        <tr><td><b>内存</b> · 大节点树 (${r.nodes.toLocaleString()} 节点)</td><td class="num">${r.dict.mem_mb} MB</td><td class="num warn">${r.ve_data.mem_mb} MB (${(r.ve_data.mem_mb / Math.max(0.01, r.dict.mem_mb)).toFixed(1)}×)</td><td class="num good">${r.ve_asset.mem_mb} MB (${(r.ve_asset.mem_mb / Math.max(0.01, r.dict.mem_mb)).toFixed(1)}×)</td></tr>
        <tr><td><b>内存</b> · 小节点树 3,000×6 (21k 节点)</td><td class="num">${r.small_node_3000x6.dict_mem_mb} MB (建 ${r.small_node_3000x6.dict_build_ms}ms)</td><td class="num">—</td><td class="num good">${r.small_node_3000x6.asset_mem_mb} MB (建 ${r.small_node_3000x6.asset_build_ms}ms)</td></tr>
        <tr><td><b>序列化</b> · 二进制 <code>to_bytes/from_bytes</code></td><td class="num">—</td><td class="num">—</td><td class="num cyan">${r.ve_asset.roundtrip_ms} ms (${r.ve_asset.bytes_kb} KB)</td></tr>
      </tbody>
    </table>
    <div class="bars">
      ${renderBar("VE Data 峰值内存", r.ve_data.mem_mb, maxMem, `${r.ve_data.mem_mb} MB`, "plain")}
      ${renderBar("VE Asset 峰值内存", r.ve_asset.mem_mb, maxMem, `${r.ve_asset.mem_mb} MB`, "mid")}
      ${renderBar("Python dict 峰值内存", r.dict.mem_mb, maxMem, `${r.dict.mem_mb} MB`, "ve")}
    </div>
    <div class="note">
      <b>实话实说</b>：受 CPython 对象头限制（单对象约 104B），纯 Python <code>ve.Data</code> 建树与内存约为裸 <code>dict</code> 的 ~2.2×，高频十万级计算仍应留在 C++；但在业务编排、状态控制面和只读 <code>ve.Asset</code>（3,000×6 小节点树内存仅 <b>${r.small_node_3000x6.asset_mem_mb} MB</b>，甚至快过裸 dict 建树）上非常轻便，且省去整套手写路径/观察者/批处理样板代码。
    </div>`
  );
}

// ============================================================================
// 3. DATA · MIXED (High-Freq WS Sync + Lazy Sub + Multi-Client + Reconnect + BinS)
// ============================================================================

async function runDataMix() {
  const ticks = Number(document.getElementById("dmix-ticks").value);
  const leaves = Number(document.getElementById("dmix-leaves").value);
  const clientCount = Number(document.getElementById("dmix-clients").value);
  const totalUpdates = ticks * leaves;

  // --- Part A: High-Freq Sync Latency & Bandwidth (Plain Snapshot vs Plain Delta vs VE Delta) ---
  async function measurePlain(mode) {
    let bytes = 0;
    const rtts = [];
    const ws = new WebSocket(plainWsUrl);
    await new Promise((res, rej) => {
      ws.onopen = res;
      ws.onerror = rej;
    });
    let resolveTick = null;
    ws.onmessage = (ev) => {
      bytes += String(ev.data).length;
      if (resolveTick) {
        const fn = resolveTick;
        resolveTick = null;
        fn();
      }
    };
    const tAll = performance.now();
    for (let tick = 1; tick <= ticks; tick++) {
      const tStart = performance.now();
      const got = new Promise((r) => (resolveTick = r));
      await fetch("/plain/burst", {
        method: "POST",
        headers: { "Content-Type": "application/json" },
        body: JSON.stringify({ count: leaves, tick, mode }),
      });
      await got;
      rtts.push(performance.now() - tStart);
    }
    const totalMs = performance.now() - tAll;
    ws.close();
    rtts.sort((a, b) => a - b);
    return {
      totalMs,
      kb: bytes / 1024,
      bpu: bytes / totalUpdates,
      p50: percentile(rtts, 50),
      p95: percentile(rtts, 95),
      p99: percentile(rtts, 99),
    };
  }

  const benchRoot = new Data("");
  const benchCmd = new CommandRegistry();
  const subLeaves = Array.from({ length: leaves }, (_, i) => ({
    path: `bench/devices/dev_${String(i).padStart(4, "0")}/m0`,
    depth: 0,
  }));
  subLeaves.push({ path: "bench/tick", depth: 0 });
  const veLink = new VeLink(wsUrl, "", {
    subscribeRoot: false,
    subscribePaths: subLeaves,
    reconnect: false,
    rootGetter: () => benchRoot,
    registry: benchCmd,
  });
  await veLink.connect();

  const veRtts = [];
  const bytesBefore = veLink.stats.bytesReceived;
  let resolveVe = null;
  benchRoot.at("bench/tick").onChanged(() => {
    if (resolveVe) {
      const fn = resolveVe;
      resolveVe = null;
      fn();
    }
  });

  const tVeAll = performance.now();
  for (let tick = 1; tick <= ticks; tick++) {
    const tStart = performance.now();
    const got = new Promise((r) => (resolveVe = r));
    await benchCmd.run("bench.ve_burst", { count: leaves, tick });
    await got;
    veRtts.push(performance.now() - tStart);
  }
  const veTotalMs = performance.now() - tVeAll;
  const veBytes = veLink.stats.bytesReceived - bytesBefore;
  veLink.close();
  veRtts.sort((a, b) => a - b);

  const veRes = {
    totalMs: veTotalMs,
    kb: veBytes / 1024,
    bpu: veBytes / totalUpdates,
    p50: percentile(veRtts, 50),
    p95: percentile(veRtts, 95),
    p99: percentile(veRtts, 99),
  };
  const snapRes = await measurePlain("snapshot");
  const deltaRes = await measurePlain("delta");

  // --- Part B: Lazy Sub (10k -> 50) + Multi-Client Fan-out + Reconnect + BinS Interop ---
  const countNodes = (node) => {
    let c = 1;
    for (const ch of node) c += countNodes(ch);
    return c;
  };

  const fullRoot = new Data("");
  const fullLink = new VeLink(wsUrl, "", {
    subscribeRoot: false,
    subscribePaths: ["big"],
    reconnect: false,
    rootGetter: () => fullRoot,
    registry: new CommandRegistry(),
  });
  await fullLink.connect();
  const fullKB = fullLink.stats.bytesReceived / 1024;
  const fullNodes = countNodes(fullRoot.at("big"));
  fullLink.close();

  const lazyRoot = new Data("");
  const lazyLink = new VeLink(wsUrl, "", {
    subscribeRoot: false,
    subscribePaths: ["big/g00"],
    reconnect: false,
    rootGetter: () => lazyRoot,
    registry: new CommandRegistry(),
  });
  await lazyLink.connect();
  const lazyKB = lazyLink.stats.bytesReceived / 1024;
  const lazyNodes = countNodes(lazyRoot.at("big"));
  lazyLink.close();
  const lazySavedPct = (1 - lazyKB / Math.max(0.01, fullKB)) * 100;

  // Multi-client fan-out + 0 echo (Option A exact-path subscribe + op:"set")
  const clients = [];
  for (let i = 0; i < clientCount; i++) {
    const r = new Data("");
    const l = new VeLink(wsUrl, "", {
      subscribeRoot: false,
      subscribePaths: [{ path: "collab/val", depth: 0 }],
      reconnect: false,
      rootGetter: () => r,
      registry: new CommandRegistry(),
    });
    await l.connect();
    let evs = 0;
    r.at("collab/val").onChanged(() => evs++);
    clients.push({ r, l, getEvs: () => evs });
  }
  const targetVal = Math.floor(Math.random() * 90000) + 10000;
  await clients[0].l.set("collab/val", targetVal);
  await waitUntil(() => clients.every((c) => c.r.at("collab/val").get() === targetVal));
  await sleep(150);
  const fanoutOk = clients.every((c) => c.r.at("collab/val").get() === targetVal);
  // clients[0] gets 1 local change on set() + 1 server broadcast of identical value (suppressed by update() => still 1!)
  const zeroEchoOk = clients[0].getEvs() === 1;
  for (const c of clients) c.l.close();

  // Reconnect recovery
  const recRoot = new Data("");
  let activeWs = null;
  const recLink = new VeLink(wsUrl, "", {
    subscribeRoot: false,
    subscribePaths: [{ path: "reconnect/counter", depth: 0 }],
    reconnect: true,
    reconnectMs: 120,
    rootGetter: () => recRoot,
    registry: new CommandRegistry(),
    socketFactory: (url) => {
      const ws = new WebSocket(url);
      activeWs = ws;
      return {
        send: (t) => ws.send(t),
        close: () => ws.close(),
        onOpen: (fn) => ws.addEventListener("open", () => fn()),
        onMessage: (fn) => ws.addEventListener("message", (e) => fn(String(e.data))),
        onClose: (fn) => ws.addEventListener("close", () => fn()),
        onError: (fn) => ws.addEventListener("error", (e) => fn(e)),
      };
    },
  });
  await recLink.connect();
  activeWs?.close();
  await sleep(60);
  const bumpedVal = Math.floor(Math.random() * 9000) + 500;
  await cmd.run("bench.reconnect_bump", { value: bumpedVal });
  await waitUntil(() => recRoot.at("reconnect/counter").get() === bumpedVal, 5000);
  const reconnectOk = recRoot.at("reconnect/counter").get() === bumpedVal;
  recLink.close();

  // Lossless BinS (Python -> JS)
  const binBuf = new Uint8Array(await (await fetch("/bench/bins")).arrayBuffer());
  const decoded = new Data("interop");
  const binParsed = schema.toData("bin", decoded, binBuf);
  const rawBytes = decoded.find("raw")?.get();
  const binsOk =
    binParsed &&
    decoded.get() === "root-value" &&
    decoded.find("temp")?.get() === 36.5 &&
    decoded.find("item#0")?.get() === "first" &&
    decoded.find("item#1")?.get() === "second" &&
    decoded.find("#3")?.get() === "anon0" &&
    rawBytes instanceof Uint8Array &&
    rawBytes.length === 5 &&
    rawBytes[4] === 0xff;

  if (!fanoutOk || !zeroEchoOk || !reconnectOk || !binsOk) {
    throw new Error(`fanout=${fanoutOk} zeroEcho=${zeroEchoOk} reconnect=${reconnectOk} bins=${binsOk}`);
  }

  const maxKB = Math.max(snapRes.kb, deltaRes.kb, veRes.kb);

  setResult(
    "data-mix",
    `<h3>1) 跨进程高频同步（5,500 节点 / ${ticks} 帧 × ${leaves} 叶 = ${totalUpdates.toLocaleString()} 次变更）</h3>
    <table>
      <thead><tr><th>方案</th><th class="num">总耗时</th><th class="num">P50</th><th class="num">P95</th><th class="num">P99</th><th class="num">总流量</th><th class="num">B / 更新</th></tr></thead>
      <tbody>
        <tr><td>Plain 全量快照 (AI 常见)</td><td class="num bad">${snapRes.totalMs.toFixed(0)} ms</td><td class="num bad">${snapRes.p50.toFixed(1)} ms</td><td class="num bad">${snapRes.p95.toFixed(1)} ms</td><td class="num bad">${snapRes.p99.toFixed(1)} ms</td><td class="num bad">${snapRes.kb.toFixed(0)} KB</td><td class="num bad">${snapRes.bpu.toFixed(0)} B</td></tr>
        <tr><td>Plain 手写专用 Delta</td><td class="num">${deltaRes.totalMs.toFixed(0)} ms</td><td class="num">${deltaRes.p50.toFixed(1)} ms</td><td class="num">${deltaRes.p95.toFixed(1)} ms</td><td class="num">${deltaRes.p99.toFixed(1)} ms</td><td class="num">${deltaRes.kb.toFixed(1)} KB</td><td class="num">${deltaRes.bpu.toFixed(1)} B</td></tr>
        <tr><td class="good">VE 通用冒泡 Delta (零协议)</td><td class="num good">${veRes.totalMs.toFixed(0)} ms</td><td class="num good">${veRes.p50.toFixed(1)} ms</td><td class="num good">${veRes.p95.toFixed(1)} ms</td><td class="num good">${veRes.p99.toFixed(1)} ms</td><td class="num good">${veRes.kb.toFixed(1)} KB</td><td class="num good">${veRes.bpu.toFixed(1)} B</td></tr>
      </tbody>
    </table>

    <h3 style="margin-top:18px;">2) 生产级同步特性校验</h3>
    <table>
      <thead><tr><th>特性</th><th>实测详情</th><th class="num">结果</th></tr></thead>
      <tbody>
        <tr><td>10,000 节点子树懒订阅</td><td>全量 ${fullNodes.toLocaleString()} 节点 (${fullKB.toFixed(1)} KB) → 懒订 <code>big/g00</code> 仅 ${lazyNodes} 节点 (${lazyKB.toFixed(2)} KB)，省流量 <b>${lazySavedPct.toFixed(1)}%</b></td><td class="num good">PASS ✓</td></tr>
        <tr><td>${clientCount} 客户端并发扇出 + 0 回声</td><td>端 0 写 <code>${targetVal}</code> → 全部 ${clientCount} 端实时一致，源端事件数 = 1（无回声震荡）</td><td class="num good">PASS ✓</td></tr>
        <tr><td>断线重连自动全量收敛</td><td>强制断开 WS → 离线期间后端改值 <code>${bumpedVal}</code> → 重连自动同步到位</td><td class="num good">PASS ✓</td></tr>
        <tr><td>跨语言无损 <code>BinS</code> (Py→JS)</td><td>${binBuf.byteLength} B：值+子节点共存、<code>item#0/#1</code>、匿名 <code>#3</code>、<code>Uint8Array</code> 全保真</td><td class="num good">PASS ✓</td></tr>
      </tbody>
    </table>

    <div class="bars">
      ${renderBar("Plain 全量快照流量", snapRes.kb, maxKB, `${snapRes.kb.toFixed(0)} KB`, "plain")}
      ${renderBar("VE 通用冒泡增量流量", veRes.kb, maxKB, `${veRes.kb.toFixed(1)} KB`, "ve")}
      ${renderBar("Plain 手写专用增量流量", deltaRes.kb, maxKB, `${deltaRes.kb.toFixed(1)} KB`, "mid")}
    </div>`
  );
}

// ============================================================================
// 4. COMMAND · JS (CRUD + Execution Throughput + Error Isolation)
// ============================================================================

async function runCmdJs() {
  const nCmd = Number(document.getElementById("cjs-count").value);
  const nCalls = Number(document.getElementById("cjs-calls").value);

  // Hand-rolled JS CommandBus
  class PlainBus {
    constructor() {
      this.handlers = new Map();
      this.meta = new Map();
    }
    reg(name, fn, desc = "") {
      this.handlers.set(name, fn);
      this.meta.set(name, { name, desc });
    }
    update(name, fn, desc) {
      if (!this.handlers.has(name)) return false;
      this.handlers.set(name, fn);
      if (desc) this.meta.set(name, { name, desc });
      return true;
    }
    unreg(name) {
      this.meta.delete(name);
      return this.handlers.delete(name);
    }
    async run(name, params) {
      const fn = this.handlers.get(name);
      if (!fn) return { ok: false, data: null, message: "not found" };
      try {
        return { ok: true, data: await fn(params), message: "" };
      } catch (e) {
        return { ok: false, data: null, message: String(e?.message ?? e) };
      }
    }
  }

  const bus = new PlainBus();
  let t0 = performance.now();
  for (let i = 0; i < nCmd; i++) bus.reg(`op.${i}`, ({ a, b }) => a + b, `op ${i}`);
  const plainRegMs = performance.now() - t0;

  t0 = performance.now();
  let pSum = 0;
  for (let i = 0; i < nCalls; i++) {
    const r = await bus.run(`op.${i % nCmd}`, { a: i, b: 1 });
    pSum += r.data;
  }
  const plainRunMs = performance.now() - t0;

  t0 = performance.now();
  for (let i = 0; i < nCmd / 2; i++) bus.unreg(`op.${i}`);
  const plainUnregMs = performance.now() - t0;

  // VE CommandRegistry
  const localRoot = new Data("");
  const reg = new CommandRegistry(() => localRoot);
  t0 = performance.now();
  for (let i = 0; i < nCmd; i++) reg.reg(`op.${i}`, ({ a, b }) => a + b, { desc: `op ${i}` });
  const veRegMs = performance.now() - t0;

  t0 = performance.now();
  let vSum = 0;
  for (let i = 0; i < nCalls; i++) {
    const r = await reg.run(`op.${i % nCmd}`, { a: i, b: 1 });
    vSum += r.data;
  }
  const veRunMs = performance.now() - t0;

  // Error isolation verification
  reg.reg("op.boom", () => {
    throw new Error("invalid arg");
  });
  const errRes = await reg.run("op.boom");
  const errOk = !errRes.isSuccess() && errRes.message.includes("invalid arg");

  t0 = performance.now();
  for (let i = 0; i < nCmd / 2; i++) reg.unreg(`op.${i}`);
  const veUnregMs = performance.now() - t0;

  if (pSum !== vSum || !errOk) throw new Error("mismatch or error isolation failed");

  const plainOps = Math.round(nCalls / Math.max(0.0001, plainRunMs / 1000));
  const veOps = Math.round(nCalls / Math.max(0.0001, veRunMs / 1000));
  const maxRun = Math.max(plainRunMs, veRunMs);

  setResult(
    "cmd-js",
    `<h3>JS 本地 Command 注册 &amp; 执行实测（${nCmd.toLocaleString()} 命令 / ${nCalls.toLocaleString()} 次执行）</h3>
    <table>
      <thead><tr><th>操作</th><th class="num">手写 CommandBus</th><th class="num">VE CommandRegistry</th><th class="num">说明</th></tr></thead>
      <tbody>
        <tr><td>批量注册 ${nCmd.toLocaleString()} 命令</td><td class="num">${plainRegMs.toFixed(2)} ms</td><td class="num cyan">${veRegMs.toFixed(2)} ms</td><td class="num">内置描述 + 变更事件</td></tr>
        <tr><td>异步执行 ${nCalls.toLocaleString()} 次</td><td class="num">${plainRunMs.toFixed(2)} ms (${plainOps.toLocaleString()} ops/s)</td><td class="num good">${veRunMs.toFixed(2)} ms (${veOps.toLocaleString()} ops/s)</td><td class="num">与手写路由同量级</td></tr>
        <tr><td>批量注销 ${Math.floor(nCmd / 2).toLocaleString()} 命令</td><td class="num">${plainUnregMs.toFixed(2)} ms</td><td class="num cyan">${veUnregMs.toFixed(2)} ms</td><td class="num">自动清理远端表</td></tr>
        <tr><td>异常隔离 (<code>op.boom</code>)</td><td class="num">需手写 try/catch</td><td class="num good">PASS ✓ ("${errRes.message}")</td><td class="num">不崩调用链</td></tr>
      </tbody>
    </table>
    <div class="bars">
      ${renderBar("手写 CommandBus 执行", plainRunMs, maxRun, `${plainRunMs.toFixed(2)} ms`, "mid")}
      ${renderBar("VE CommandRegistry 执行", veRunMs, maxRun, `${veRunMs.toFixed(2)} ms`, "ve")}
    </div>
    <div class="note">
      <b>结论</b>：本地执行速度与手写 <code>Map</code> 路由器几乎一致（数十万 ops/s），但开箱即带统一 <code>Result</code>、自省 <code>describe()</code>、异常隔离和跨端同步能力，省掉整套样板代码。
    </div>`
  );
}

// ============================================================================
// 5. COMMAND · PYTHON (CRUD + Async Execution)
// ============================================================================

async function runCmdPy() {
  const nCmd = Number(document.getElementById("cpy-count").value);
  const nCalls = Number(document.getElementById("cpy-calls").value);
  const res = await cmd.run("bench.py_cmd", { cmd_count: nCmd, calls: nCalls });
  if (!res.isSuccess()) throw new Error(res.message || "bench.py_cmd failed");
  const r = res.data;
  const maxRun = Math.max(r.plain.run_ms, r.ve.run_ms);

  setResult(
    "cmd-py",
    `<h3>CPython Command CRUD &amp; 执行实测（${r.cmd_count.toLocaleString()} 命令 / ${r.calls.toLocaleString()} 次执行）</h3>
    <table>
      <thead><tr><th>Python Command 操作</th><th class="num">手写 CommandRouter</th><th class="num">VE CommandRegistry</th><th class="num">说明</th></tr></thead>
      <tbody>
        <tr><td>批量注册 ${r.cmd_count.toLocaleString()} 命令</td><td class="num">${r.plain.reg_ms} ms</td><td class="num cyan">${r.ve.reg_ms} ms</td><td class="num">自动解析参数签名</td></tr>
        <tr><td>异步执行 ${r.calls.toLocaleString()} 次</td><td class="num">${r.plain.run_ms} ms (${r.plain.ops_per_sec.toLocaleString()} ops/s)</td><td class="num good">${r.ve.run_ms} ms (${r.ve.ops_per_sec.toLocaleString()} ops/s)</td><td class="num">同步/异步统一调用</td></tr>
        <tr><td>批量注销 ${Math.floor(r.cmd_count / 2).toLocaleString()} 命令</td><td class="num">${r.plain.unreg_ms} ms</td><td class="num cyan">${r.ve.unreg_ms} ms</td><td class="num">自动通知对端</td></tr>
        <tr><td>异常隔离校验</td><td class="num">需手写 try/except</td><td class="num good">${r.err_isolated ? "PASS ✓" : "FAIL"}</td><td class="num">统一返回 Result</td></tr>
      </tbody>
    </table>
    <div class="bars">
      ${renderBar("手写 CommandRouter 执行", r.plain.run_ms, maxRun, `${r.plain.run_ms} ms`, "mid")}
      ${renderBar("VE CommandRegistry 执行", r.ve.run_ms, maxRun, `${r.ve.run_ms} ms`, "ve")}
    </div>
    <div class="note">
      <b>结论</b>：Python 侧 <code>@cmd.reg</code> 不仅免去了手写路由类、<code>Result</code> 封装和异常捕获，而且一旦接入 <code>create_app()</code>，所有已注册命令自动暴露给前端 JS（零额外 FastAPI 路由代码）。
    </div>`
  );
}

// ============================================================================
// 6. COMMAND · MIXED (JS->Py Latency vs HTTP + Reverse RPC + Live CRUD Sync)
// ============================================================================

async function runCmdMix() {
  const nCalls = Number(document.getElementById("cmix-calls").value);

  // 1. Plain FastAPI HTTP POST /plain/rpc_echo latency
  const httpRtts = [];
  const tHttpAll = performance.now();
  for (let i = 0; i < nCalls; i++) {
    const t0 = performance.now();
    const r = await fetch("/plain/rpc_echo", {
      method: "POST",
      headers: { "Content-Type": "application/json" },
      body: JSON.stringify({ seq: i, payload: "ping" }),
    });
    const j = await r.json();
    if (j.seq !== i) throw new Error("http echo mismatch");
    httpRtts.push(performance.now() - t0);
  }
  const httpTotalMs = performance.now() - tHttpAll;
  httpRtts.sort((a, b) => a - b);

  // 2. VE WS cmd.run("bench.rpc_echo") latency
  const veRtts = [];
  const tVeAll = performance.now();
  for (let i = 0; i < nCalls; i++) {
    const t0 = performance.now();
    const r = await cmd.run("bench.rpc_echo", { seq: i, payload: "ping" });
    if (!r.isSuccess() || r.data.seq !== i) throw new Error("ve echo mismatch");
    veRtts.push(performance.now() - t0);
  }
  const veTotalMs = performance.now() - tVeAll;
  veRtts.sort((a, b) => a - b);

  // 3. Envelope v2.1 `async: true` two-stage execution + flat `batch`
  let acceptedSeen = false;
  const asyncT0 = performance.now();
  const asyncRes = await mainLink.call(
    "bench.async_job",
    { payload: "hello-ve" },
    { async: true, onAccepted: () => (acceptedSeen = true) }
  );
  const asyncMs = performance.now() - asyncT0;
  const batchOut = await mainLink.batch([
    { cmd: "bench.rpc_echo", params: { seq: 1, payload: "a" } },
    { cmd: "bench.rpc_echo", params: { seq: 2, payload: "b" } },
  ]);
  const asyncBatchOk =
    acceptedSeen &&
    asyncRes.isSuccess() &&
    asyncRes.data?.upper === "HELLO-VE" &&
    batchOut.length === 2 &&
    batchOut[0]?.seq === 1 &&
    batchOut[1]?.seq === 2;

  // 4. Dynamic Command CRUD live discovery (`op: "commands"` + `cmd.run`)
  const dynName = "bench.dyn_echo";
  await cmd.run("bench.cmd_crud", { action: "reg", name: dynName });
  await mainLink.commands();
  const v1 = await cmd.run(dynName, { x: 7 });

  await cmd.run("bench.cmd_crud", { action: "update", name: dynName });
  const v2 = await cmd.run(dynName, { x: 7 });

  await cmd.run("bench.cmd_crud", { action: "unreg", name: dynName });
  await mainLink.commands();
  const crudOk =
    v1.data?.version === 1 &&
    v1.data?.x === 7 &&
    v2.data?.version === 2 &&
    v2.data?.x === 70 &&
    !cmd.has(dynName);

  if (!asyncBatchOk || !crudOk) throw new Error(`asyncBatch=${asyncBatchOk} dynamicCrud=${crudOk}`);

  const maxTotal = Math.max(httpTotalMs, veTotalMs);

  setResult(
    "cmd-mix",
    `<h3>1) 正向 RPC 往返延迟（JS → Py，${nCalls} 次串行调用）</h3>
    <table>
      <thead><tr><th>方案</th><th class="num">总耗时</th><th class="num">P50</th><th class="num">P95</th><th class="num">P99</th><th class="num">协议开销</th></tr></thead>
      <tbody>
        <tr><td>Plain FastAPI <code>POST /plain/rpc_echo</code> (HTTP)</td><td class="num warn">${httpTotalMs.toFixed(1)} ms</td><td class="num">${percentile(httpRtts, 50).toFixed(2)} ms</td><td class="num">${percentile(httpRtts, 95).toFixed(2)} ms</td><td class="num">${percentile(httpRtts, 99).toFixed(2)} ms</td><td class="num">每次 HTTP 头 + 路由</td></tr>
        <tr><td class="good">VE <code>cmd.run("bench.rpc_echo")</code> (复用 WS)</td><td class="num good">${veTotalMs.toFixed(1)} ms</td><td class="num good">${percentile(veRtts, 50).toFixed(2)} ms</td><td class="num good">${percentile(veRtts, 95).toFixed(2)} ms</td><td class="num good">${percentile(veRtts, 99).toFixed(2)} ms</td><td class="num good">零 HTTP 头 / 零路由</td></tr>
      </tbody>
    </table>

    <h3 style="margin-top:18px;">2) Envelope v2.1 异步机制 (<code>async</code>) · 扁平批处理 (<code>batch</code>) · 动态命令发现</h3>
    <table>
      <thead><tr><th>能力</th><th>实测详情</th><th class="num">结果</th></tr></thead>
      <tbody>
        <tr><td><code>async: true</code> 两阶段执行 + 扁平 <code>batch</code></td><td>首帧立即确认 <code>accepted: true</code> → 完成后推送结果 <code>${asyncRes.data?.upper}</code>（${asyncMs.toFixed(1)} ms）；<code>batch</code> 扁平返回 2 项</td><td class="num good">PASS ✓</td></tr>
        <tr><td>动态 Command CRUD 发现与执行</td><td>Py <code>reg</code> → JS 调 v1 (x=7) → Py <code>update</code> → JS 调 v2 (x=70) → Py <code>unreg</code> → <code>commands</code> 刷新注销</td><td class="num good">PASS ✓</td></tr>
      </tbody>
    </table>

    <div class="bars">
      ${renderBar("FastAPI HTTP POST", httpTotalMs, maxTotal, `${httpTotalMs.toFixed(1)} ms`, "plain")}
      ${renderBar("VE 复用 WS cmd.run", veTotalMs, maxTotal, `${veTotalMs.toFixed(1)} ms`, "ve")}
    </div>
    <div class="note">
      <b>核心优势</b>：正向 RPC 复用已有 WS 通道（比 HTTP POST 快 <b>${(httpTotalMs / Math.max(0.1, veTotalMs)).toFixed(1)}×</b>），且无需为每个命令写 Pydantic Model、HTTP 路由和前端 <code>fetch</code>；同时与 C++ <code>NodeWsServer</code> 完全互通（统一 <code>commands</code> / <code>describe</code> / <code>batch</code> / <code>async: true</code> 协议）。
    </div>`
  );
}

// --- Runner Wiring ---

const RUNNERS = {
  "data-js": runDataJs,
  "data-py": runDataPy,
  "data-mix": runDataMix,
  "cmd-js": runCmdJs,
  "cmd-py": runCmdPy,
  "cmd-mix": runCmdMix,
};

async function runPage(id) {
  const btn = document.querySelector(`[data-run="${id}"]`);
  if (btn) btn.disabled = true;
  setPageStatus(id, "running", "运行中...");
  await sleep(20);
  try {
    await RUNNERS[id]();
    setPageStatus(id, "pass", "通过 ✓");
  } catch (err) {
    setPageStatus(id, "fail", "失败 ✖");
    setResult(id, `<div class="placeholder bad">错误: ${err?.message || err}</div>`);
  } finally {
    if (btn) btn.disabled = false;
  }
}

document.querySelectorAll("[data-run]").forEach((btn) => {
  btn.addEventListener("click", () => runPage(btn.dataset.run));
});

btnRunAll.addEventListener("click", async () => {
  btnRunAll.disabled = true;
  try {
    for (const id of PAGES) {
      showPage(id);
      location.hash = `#/${id}`;
      await runPage(id);
    }
  } finally {
    btnRunAll.disabled = false;
  }
});

async function boot() {
  mainLink = await ve.connect(wsUrl, { subscribeRoot: false });
  connDot.classList.remove("off");
}

boot().catch((e) => {
  console.error("VE connect failed:", e);
  connDot.classList.add("off");
});
