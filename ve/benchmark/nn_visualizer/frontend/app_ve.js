/**
 * VE Neural Playground Frontend — Pure `ve` glue (Zero Store, Zero DTO, Zero REST, Zero WS parser).
 */

import ve, { Asset, a, asset, cmd, d } from "/ve-js/index.js";
import { createToast, getDom, renderBoundary, renderLoss, renderNetwork } from "/static/render.js";

const dom = getDom();
const showToast = createToast(dom.toastEl);
dom.modeBadge.textContent = "VE";

let link = null;
let pointer = { x: -1, y: -1 };

// Read static dataset points directly from immutable binary Asset `a("datasets/*")`
const currentPoints = () => a(`datasets/${d("train/dataset").get() || "spiral"}`)?.get() ?? [];

// Neutral view over live synced VE Data tree
const netView = {
  layerCount: () => d("net/layers", false)?.count() ?? 0,
  neuronCount: (l) => d("net/layers", false)?.child(l)?.count() ?? 0,
  neuron: (l, i) => {
    const n = d("net/layers", false).child(l).child(i);
    return { act: Number(n.get("act") ?? 0), bias: Number(n.get("bias") ?? 0), grad: Number(n.get("grad") ?? 0) };
  },
  edgeCount: () => d("net/edges", false)?.count() ?? 0,
  edge: (idx) => {
    const e = d("net/edges", false).child(idx);
    return {
      from_l: e.get("from_l"), from_n: e.get("from_n"),
      to_l: e.get("to_l"), to_n: e.get("to_n"),
      w: Number(e.get("w") ?? 0), grad: Number(e.get("grad") ?? 0),
    };
  },
  isRunning: () => d("train/status").get() === "running",
};

// 1. Fine-grained Data bindings
d("train/epoch").onChanged(({ value }) => (dom.kpiEpoch.textContent = String(value ?? 0)));
d("train/loss").onChanged(({ value }) => (dom.kpiLoss.textContent = Number(value ?? 0).toFixed(4)));
d("train/accuracy").onChanged(({ value }) => (dom.kpiAcc.textContent = `${(Number(value ?? 0) * 100).toFixed(1)}%`));
d("train/status").onChanged(({ value }) => {
  const on = value === "running";
  dom.btnToggle.textContent = on ? "⏸ Pause" : "▶ Start";
  dom.btnToggle.classList.toggle("running", on);
});
d("train/lr").onChanged(({ value }) => {
  dom.lrSlider.value = String(value ?? 0.04);
  dom.lrVal.textContent = Number(value ?? 0.04).toFixed(3);
});
d("train/dataset").onChanged(({ value }) => {
  dom.dsLabel.textContent = String(value);
  document.querySelectorAll("#datasetChips button").forEach((b) => b.classList.toggle("active", b.dataset.ds === value));
  renderBoundary(dom.bndCanvas, d("train/boundary").get(), currentPoints());
});
d("train/arch").onChanged(({ value }) => {
  const key = Array.isArray(value) ? value.join(",") : "";
  document.querySelectorAll("#archChips button").forEach((b) => b.classList.toggle("active", b.dataset.arch === key));
});
d("train/boundary").onChanged(({ value }) => renderBoundary(dom.bndCanvas, value, currentPoints()));
d("train/history").onChanged(({ value }) => renderLoss(dom.lossCanvas, value));
d("train/milestone").onChanged(({ value }) => {
  if (value && typeof value === "object") {
    showToast(`🎉 ${value.dataset} reached ${(Number(value.accuracy) * 100).toFixed(1)}% at Epoch ${value.epoch}`);
  }
});

// 2. Commands + direct Data write-back
dom.btnToggle.onclick = () => cmd.run(d("train/status").get() === "running" ? "train.pause" : "train.start");
dom.btnStep.onclick = () => cmd.run("train.step", { steps: 3 });
dom.btnReset.onclick = () => cmd.run("train.reset");
dom.lrSlider.oninput = () => {
  const v = Number(dom.lrSlider.value);
  dom.lrVal.textContent = v.toFixed(3);
  link?.set("train/lr", v);
};
document.querySelectorAll("#datasetChips button").forEach((b) => (b.onclick = () => cmd.run("dataset.select", { name: b.dataset.ds })));
document.querySelectorAll("#archChips button").forEach((b) => (b.onclick = () => cmd.run("net.set_arch", { layers: b.dataset.arch.split(",").map(Number) })));

dom.netCanvas.onmousemove = (ev) => {
  const r = dom.netCanvas.getBoundingClientRect();
  pointer = { x: ev.clientX - r.left, y: ev.clientY - r.top };
};
dom.netCanvas.onmouseleave = () => {
  pointer = { x: -1, y: -1 };
  dom.hoverInfo.textContent = "Hover neuron to inspect";
};

// 3. Boot: exact-path Envelope v2.1 subscriptions + binary Asset mount
const proto = location.protocol === "https:" ? "wss:" : "ws:";
const [conn, dsShard] = await Promise.all([
  ve.connect(`${proto}//${location.host}/ws`, {
    subscribePaths: [
      "net",
      { path: "train/status", depth: 0 },
      { path: "train/lr", depth: 0 },
      { path: "train/dataset", depth: 0 },
      { path: "train/epoch", depth: 0 },
      { path: "train/loss", depth: 0 },
      { path: "train/accuracy", depth: 0 },
      { path: "train/arch", depth: 0 },
      { path: "train/history", depth: 0 },
      { path: "train/boundary", depth: 0 },
      { path: "train/milestone", depth: 0 },
    ],
  }),
  Asset.fetch("/asset/datasets"),
]);
link = conn;
asset.mount("datasets", dsShard);
dom.connDot.classList.remove("off");
renderBoundary(dom.bndCanvas, d("train/boundary").get(), currentPoints());
renderLoss(dom.lossCanvas, d("train/history").get());

const tick = (now) => {
  renderNetwork(dom.netCanvas, netView, pointer, now, (h) => {
    dom.hoverInfo.textContent = `net/layers/#${h.l}/#${h.i}  act=${h.act.toFixed(3)} bias=${h.bias.toFixed(3)} grad=${h.grad.toFixed(4)}`;
  });
  dom.kpiTraffic.textContent = `${(link.stats.bytesReceived / 1024).toFixed(1)} KB`;
  requestAnimationFrame(tick);
};
requestAnimationFrame(tick);
window.ve = ve;
