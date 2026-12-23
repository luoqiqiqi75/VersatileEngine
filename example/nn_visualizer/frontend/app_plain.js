/**
 * Plain Neural Playground Frontend — Standard REST + WebSocket + manual local state store.
 * Renders the EXACT same UI via shared render.js (for apples-to-apples comparison with app_ve.js).
 */

import { createToast, getDom, renderBoundary, renderLoss, renderNetwork } from "/static/render.js";

const dom = getDom();
const showToast = createToast(dom.toastEl);
dom.modeBadge.textContent = "PLAIN";

// --- 1. Manual client-side state store ---

const state = {
  status: "paused",
  epoch: 0,
  loss: 0.693,
  accuracy: 0.5,
  lr: 0.04,
  dataset: "spiral",
  arch: [2, 6, 6, 1],
  history: [],
  boundary: [],
  net: { layers: [], edges: [] },
  datasets: {},
  bytesReceived: 0,
};

let ws = null;
let pointer = { x: -1, y: -1 };

const netView = {
  layerCount: () => state.net.layers.length,
  neuronCount: (l) => state.net.layers[l]?.length ?? 0,
  neuron: (l, i) => state.net.layers[l][i],
  edgeCount: () => state.net.edges.length,
  edge: (idx) => state.net.edges[idx],
  isRunning: () => state.status === "running",
};

// --- 2. Manual DOM sync helpers ---

function syncControls() {
  dom.kpiEpoch.textContent = String(state.epoch);
  dom.kpiLoss.textContent = Number(state.loss).toFixed(4);
  dom.kpiAcc.textContent = `${(Number(state.accuracy) * 100).toFixed(1)}%`;
  const on = state.status === "running";
  dom.btnToggle.textContent = on ? "⏸ Pause" : "▶ Start";
  dom.btnToggle.classList.toggle("running", on);
  dom.lrSlider.value = String(state.lr);
  dom.lrVal.textContent = Number(state.lr).toFixed(3);
  dom.dsLabel.textContent = state.dataset;
  document.querySelectorAll("#datasetChips button").forEach((b) => b.classList.toggle("active", b.dataset.ds === state.dataset));
  const archKey = state.arch.join(",");
  document.querySelectorAll("#archChips button").forEach((b) => b.classList.toggle("active", b.dataset.arch === archKey));
}

function redrawCharts() {
  renderBoundary(dom.bndCanvas, state.boundary, state.datasets[state.dataset] || []);
  renderLoss(dom.lossCanvas, state.history);
}

function applySnapshot(snap) {
  state.status = snap.status;
  state.epoch = snap.epoch;
  state.loss = snap.loss;
  state.accuracy = snap.accuracy;
  state.lr = snap.lr;
  state.dataset = snap.dataset;
  state.arch = snap.arch;
  state.history = snap.history;
  state.boundary = snap.boundary;
  state.net = snap.net;
  syncControls();
  redrawCharts();
}

// --- 3. Manual REST API client wrappers ---

async function postJson(url, body = undefined) {
  const resp = await fetch(url, {
    method: "POST",
    headers: { "Content-Type": "application/json" },
    body: body === undefined ? undefined : JSON.stringify(body),
  });
  return resp.json();
}

async function putJson(url, body) {
  const resp = await fetch(url, {
    method: "PUT",
    headers: { "Content-Type": "application/json" },
    body: JSON.stringify(body),
  });
  return resp.json();
}

// --- 4. Manual WebSocket connection + event switch-case + reconnect ---

function connectWs() {
  const proto = location.protocol === "https:" ? "wss:" : "ws:";
  ws = new WebSocket(`${proto}//${location.host}/ws`);

  ws.onopen = () => dom.connDot.classList.remove("off");
  ws.onclose = () => {
    dom.connDot.classList.add("off");
    setTimeout(connectWs, 1000);
  };
  ws.onmessage = (ev) => {
    const raw = String(ev.data);
    state.bytesReceived += raw.length;
    const msg = JSON.parse(raw);

    switch (msg.type) {
      case "snapshot":
        applySnapshot(msg.data);
        break;
      case "train_tick":
        state.epoch = msg.epoch;
        state.loss = msg.loss;
        state.accuracy = msg.accuracy;
        state.history = msg.history;
        state.boundary = msg.boundary;
        state.net = msg.net;
        dom.kpiEpoch.textContent = String(state.epoch);
        dom.kpiLoss.textContent = Number(state.loss).toFixed(4);
        dom.kpiAcc.textContent = `${(Number(state.accuracy) * 100).toFixed(1)}%`;
        redrawCharts();
        break;
      case "status":
        state.status = msg.status;
        syncControls();
        break;
      case "lr":
        state.lr = msg.lr;
        syncControls();
        break;
      case "milestone":
        showToast(`🎉 ${msg.dataset} reached ${(Number(msg.accuracy) * 100).toFixed(1)}% at Epoch ${msg.epoch}`);
        break;
    }
  };
}

// --- 5. Wire DOM actions to REST endpoints ---

dom.btnToggle.onclick = () => postJson(state.status === "running" ? "/api/train/pause" : "/api/train/start");
dom.btnStep.onclick = () => postJson("/api/train/step", { steps: 3 });
dom.btnReset.onclick = () => postJson("/api/train/reset");
dom.lrSlider.oninput = () => {
  const v = Number(dom.lrSlider.value);
  dom.lrVal.textContent = v.toFixed(3);
  if (ws && ws.readyState === WebSocket.OPEN) {
    ws.send(JSON.stringify({ type: "set_lr", lr: v }));
  } else {
    putJson("/api/train/lr", { lr: v });
  }
};
document.querySelectorAll("#datasetChips button").forEach((b) => (b.onclick = () => postJson("/api/dataset/select", { name: b.dataset.ds })));
document.querySelectorAll("#archChips button").forEach((b) => (b.onclick = () => postJson("/api/net/arch", { layers: b.dataset.arch.split(",").map(Number) })));

dom.netCanvas.onmousemove = (ev) => {
  const r = dom.netCanvas.getBoundingClientRect();
  pointer = { x: ev.clientX - r.left, y: ev.clientY - r.top };
};
dom.netCanvas.onmouseleave = () => {
  pointer = { x: -1, y: -1 };
  dom.hoverInfo.textContent = "Hover neuron to inspect";
};

// --- 6. Boot ---

const dsResp = await fetch("/api/datasets");
const dsText = await dsResp.text();
state.bytesReceived += dsText.length;
state.datasets = JSON.parse(dsText);
connectWs();

const tick = (now) => {
  renderNetwork(dom.netCanvas, netView, pointer, now, (h) => {
    dom.hoverInfo.textContent = `layer=${h.l} neuron=${h.i}  act=${h.act.toFixed(3)} bias=${h.bias.toFixed(3)} grad=${h.grad.toFixed(4)}`;
  });
  dom.kpiTraffic.textContent = `${(state.bytesReceived / 1024).toFixed(1)} KB`;
  requestAnimationFrame(tick);
};
requestAnimationFrame(tick);
