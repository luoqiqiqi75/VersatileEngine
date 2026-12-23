/**
 * Shared pure Canvas renderers used identically by BOTH app_ve.js and app_plain.js.
 * Keeps pixel output 100% identical so app_ve.js vs app_plain.js compares ONLY state/sync/command glue.
 */

export const GRID_RES = 20;

export function getDom() {
  return {
    connDot: document.getElementById("connDot"),
    modeBadge: document.getElementById("modeBadge"),
    btnToggle: document.getElementById("btnToggle"),
    btnStep: document.getElementById("btnStep"),
    btnReset: document.getElementById("btnReset"),
    lrSlider: document.getElementById("lrSlider"),
    lrVal: document.getElementById("lrVal"),
    kpiEpoch: document.getElementById("kpiEpoch"),
    kpiLoss: document.getElementById("kpiLoss"),
    kpiAcc: document.getElementById("kpiAcc"),
    kpiTraffic: document.getElementById("kpiTraffic"),
    hoverInfo: document.getElementById("hoverInfo"),
    dsLabel: document.getElementById("dsLabel"),
    toastEl: document.getElementById("toast"),
    netCanvas: document.getElementById("netCanvas"),
    bndCanvas: document.getElementById("boundaryCanvas"),
    lossCanvas: document.getElementById("lossCanvas"),
  };
}

export function createToast(toastEl) {
  let timer = null;
  return (text) => {
    toastEl.textContent = text;
    toastEl.classList.add("show");
    clearTimeout(timer);
    timer = setTimeout(() => toastEl.classList.remove("show"), 4000);
  };
}

export function renderNetwork(canvas, netView, pointer, now, onHover) {
  const ctx = canvas.getContext("2d");
  const dpr = window.devicePixelRatio || 1;
  const w = canvas.clientWidth;
  const h = canvas.clientHeight;
  if (canvas.width !== Math.floor(w * dpr) || canvas.height !== Math.floor(h * dpr)) {
    canvas.width = Math.floor(w * dpr);
    canvas.height = Math.floor(h * dpr);
  }
  ctx.setTransform(dpr, 0, 0, dpr, 0, 0);
  ctx.clearRect(0, 0, w, h);

  const L = netView.layerCount();
  if (L === 0) return;

  const padX = 72;
  const padY = 52;
  const coords = [];
  const flat = [];

  for (let l = 0; l < L; l++) {
    const nCnt = netView.neuronCount(l);
    const x = padX + (L > 1 ? (l / (L - 1)) * (w - padX * 2) : (w - padX * 2) / 2);
    const col = [];
    for (let i = 0; i < nCnt; i++) {
      const y = nCnt === 1 ? h / 2 : padY + (i / (nCnt - 1)) * (h - padY * 2);
      const item = { l, i, x, y };
      col.push(item);
      flat.push(item);
    }
    coords.push(col);
  }

  ctx.font = "600 11px ui-monospace, monospace";
  ctx.textAlign = "center";
  ctx.fillStyle = "rgba(148, 163, 184, 0.72)";
  for (let l = 0; l < L; l++) {
    const label = l === 0 ? "INPUT" : l === L - 1 ? "OUTPUT" : `H${l}`;
    ctx.fillText(label, coords[l][0]?.x ?? padX, 22);
  }

  const running = netView.isRunning();
  const phase = (now * 0.0014) % 1;
  const eCount = netView.edgeCount();

  for (let idx = 0; idx < eCount; idx++) {
    const e = netView.edge(idx);
    const p0 = coords[e.from_l]?.[e.from_n];
    const p1 = coords[e.to_l]?.[e.to_n];
    if (!p0 || !p1) continue;

    const absW = Math.min(3.5, Math.abs(e.w));
    const alpha = Math.min(0.92, 0.14 + absW * 0.24 + Math.abs(e.grad) * 0.8);
    const pos = e.w >= 0;
    const mx = (p0.x + p1.x) / 2;

    ctx.beginPath();
    ctx.moveTo(p0.x, p0.y);
    ctx.bezierCurveTo(mx, p0.y, mx, p1.y, p1.x, p1.y);
    ctx.strokeStyle = pos ? `rgba(56,189,248,${alpha.toFixed(2)})` : `rgba(251,113,133,${alpha.toFixed(2)})`;
    ctx.lineWidth = 0.8 + absW * 1.3;
    ctx.stroke();

    if (running && absW > 0.35) {
      const t = (phase + (idx * 0.137) % 1) % 1;
      const u = 1 - t;
      const px = u * u * u * p0.x + 3 * u * u * t * mx + 3 * u * t * t * mx + t * t * t * p1.x;
      const py = u * u * u * p0.y + 3 * u * u * t * p0.y + 3 * u * t * t * p1.y + t * t * t * p1.y;
      ctx.beginPath();
      ctx.arc(px, py, 2.2, 0, Math.PI * 2);
      ctx.fillStyle = pos ? "rgba(52,211,153,0.9)" : "rgba(251,191,36,0.9)";
      ctx.fill();
    }
  }

  let hovered = null;
  for (const item of flat) {
    const n = netView.neuron(item.l, item.i);
    const radius = item.l === 0 || item.l === L - 1 ? 17 : 14;
    const isHover = Math.hypot(pointer.x - item.x, pointer.y - item.y) <= radius + 4;
    if (isHover) hovered = { ...item, ...n };

    const intensity = Math.min(1, Math.abs(n.act));
    ctx.beginPath();
    ctx.arc(item.x, item.y, radius + 5 + intensity * 4, 0, Math.PI * 2);
    ctx.fillStyle =
      n.act >= 0
        ? `rgba(56,189,248,${(0.08 + intensity * 0.22).toFixed(2)})`
        : `rgba(251,113,133,${(0.08 + intensity * 0.22).toFixed(2)})`;
    ctx.fill();

    ctx.beginPath();
    ctx.arc(item.x, item.y, radius, 0, Math.PI * 2);
    ctx.fillStyle = "#0b1224";
    ctx.fill();
    ctx.lineWidth = isHover ? 3 : 2;
    ctx.strokeStyle = isHover ? "#fbbf24" : n.act >= 0 ? "#38bdf8" : "#fb7185";
    ctx.stroke();

    ctx.fillStyle = "#f8fafc";
    ctx.font = "600 10px ui-monospace, monospace";
    ctx.textAlign = "center";
    ctx.textBaseline = "middle";
    ctx.fillText(n.act.toFixed(2), item.x, item.y);
  }
  if (hovered) onHover(hovered);
}

export function renderBoundary(canvas, grid, points) {
  const ctx = canvas.getContext("2d");
  const w = canvas.width;
  const h = canvas.height;
  ctx.clearRect(0, 0, w, h);

  if (Array.isArray(grid) && grid.length === GRID_RES * GRID_RES) {
    const cw = w / GRID_RES;
    const ch = h / GRID_RES;
    for (let gy = 0; gy < GRID_RES; gy++) {
      for (let gx = 0; gx < GRID_RES; gx++) {
        const p = grid[gy * GRID_RES + gx];
        const r = Math.round(251 * (1 - p) + 14 * p);
        const g = Math.round(113 * (1 - p) + 165 * p);
        const b = Math.round(133 * (1 - p) + 233 * p);
        ctx.fillStyle = `rgba(${r},${g},${b},0.46)`;
        ctx.fillRect(gx * cw, gy * ch, Math.ceil(cw), Math.ceil(ch));
      }
    }
  }

  for (const [px, py, cls] of points) {
    const cx = ((px + 1.1) / 2.2) * w;
    const cy = ((1.1 - py) / 2.2) * h;
    ctx.beginPath();
    ctx.arc(cx, cy, 3.5, 0, Math.PI * 2);
    ctx.fillStyle = cls >= 0.5 ? "#38bdf8" : "#fb7185";
    ctx.fill();
    ctx.lineWidth = 1.2;
    ctx.strokeStyle = "#020617";
    ctx.stroke();
  }
}

export function renderLoss(canvas, hist) {
  const ctx = canvas.getContext("2d");
  const w = canvas.width;
  const h = canvas.height;
  ctx.clearRect(0, 0, w, h);
  ctx.strokeStyle = "rgba(148,163,184,0.12)";
  for (let i = 1; i <= 3; i++) {
    ctx.beginPath();
    ctx.moveTo(0, (h * i) / 4);
    ctx.lineTo(w, (h * i) / 4);
    ctx.stroke();
  }
  if (!Array.isArray(hist) || hist.length < 2) return;
  const pad = 10;
  const pw = w - pad * 2;
  const ph = h - pad * 2;
  const maxLoss = Math.max(1.0, ...hist.map((p) => p[1]));

  const plot = (idx, scale, color) => {
    ctx.beginPath();
    hist.forEach((pt, i) => {
      const x = pad + (i / (hist.length - 1)) * pw;
      const y = pad + (1 - Math.min(1, pt[idx] / scale)) * ph;
      i === 0 ? ctx.moveTo(x, y) : ctx.lineTo(x, y);
    });
    ctx.strokeStyle = color;
    ctx.lineWidth = 2;
    ctx.stroke();
  };
  plot(2, 1.0, "#34d399");
  plot(1, maxLoss, "#fb7185");
}
