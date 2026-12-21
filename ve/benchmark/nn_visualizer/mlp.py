"""Shared pure-Python MLP + Adam + 2D classification datasets (zero ML dependencies).

Imported identically by both backend_ve.py and backend_plain.py so the comparison
isolates architecture/sync/command glue 100% fairly.
"""

from __future__ import annotations

import math
import random
from typing import Dict, List, Tuple

GRID_RES = 20


def make_datasets(seed: int = 42) -> Dict[str, List[List[float]]]:
    rng = random.Random(seed)
    datasets: Dict[str, List[List[float]]] = {}

    spiral: List[List[float]] = []
    n = 60
    for cls in (0, 1):
        for i in range(n):
            r = (i / n) * 0.95 + 0.05
            t = 1.75 * i / n * 2 * math.pi + (math.pi if cls == 1 else 0.0) + rng.uniform(-0.18, 0.18)
            spiral.append([round(r * math.sin(t), 4), round(r * math.cos(t), 4), float(cls)])
    datasets["spiral"] = spiral

    circle: List[List[float]] = []
    for i in range(120):
        cls = 1 if i < 60 else 0
        r = rng.uniform(0.05, 0.42) if cls == 1 else rng.uniform(0.62, 0.98)
        ang = rng.uniform(0, 2 * math.pi)
        circle.append([round(r * math.cos(ang), 4), round(r * math.sin(ang), 4), float(cls)])
    datasets["circle"] = circle

    xor: List[List[float]] = []
    for _ in range(120):
        x = rng.uniform(-0.95, 0.95)
        y = rng.uniform(-0.95, 0.95)
        if abs(x) < 0.12:
            x = math.copysign(0.18, x or 1.0)
        if abs(y) < 0.12:
            y = math.copysign(0.18, y or 1.0)
        xor.append([round(x, 4), round(y, 4), 1.0 if (x * y > 0) else 0.0])
    datasets["xor"] = xor

    return datasets


class TinyMLP:
    """Multi-layer perceptron (tanh hidden + sigmoid output + Adam optimizer)."""

    def __init__(self, arch: List[int], seed: int = 7) -> None:
        self.arch = list(arch)
        rng = random.Random(seed)
        self.weights: List[List[List[float]]] = []
        self.biases: List[List[float]] = []
        self.m_w: List[List[List[float]]] = []
        self.v_w: List[List[List[float]]] = []
        self.m_b: List[List[float]] = []
        self.v_b: List[List[float]] = []
        self.last_acts: List[List[float]] = [[0.0] * n for n in arch]
        self.last_w_grads: List[List[List[float]]] = []
        self.last_b_grads: List[List[float]] = []
        self.t: int = 0

        for l in range(len(arch) - 1):
            fan_in, fan_out = arch[l], arch[l + 1]
            scale = math.sqrt(2.0 / (fan_in + fan_out))
            self.weights.append([[rng.gauss(0.0, scale) for _ in range(fan_in)] for _ in range(fan_out)])
            self.biases.append([0.0] * fan_out)
            self.m_w.append([[0.0] * fan_in for _ in range(fan_out)])
            self.v_w.append([[0.0] * fan_in for _ in range(fan_out)])
            self.m_b.append([0.0] * fan_out)
            self.v_b.append([0.0] * fan_out)
            self.last_w_grads.append([[0.0] * fan_in for _ in range(fan_out)])
            self.last_b_grads.append([0.0] * fan_out)

    def forward_one(self, x: List[float]) -> List[List[float]]:
        acts: List[List[float]] = [x]
        cur = x
        last_layer = len(self.weights) - 1
        for l, (W, b) in enumerate(zip(self.weights, self.biases)):
            nxt: List[float] = []
            for j in range(len(W)):
                z = b[j]
                row = W[j]
                for i in range(len(row)):
                    z += row[i] * cur[i]
                if l == last_layer:
                    z = max(-30.0, min(30.0, z))
                    nxt.append(1.0 / (1.0 + math.exp(-z)))
                else:
                    nxt.append(math.tanh(z))
            acts.append(nxt)
            cur = nxt
        return acts

    def step(self, points: List[List[float]], lr: float) -> Tuple[float, float]:
        n_samples = len(points)
        n_layers = len(self.weights)
        g_w = [[[0.0] * len(row) for row in W] for W in self.weights]
        g_b = [[0.0] * len(b) for b in self.biases]
        mean_acts = [[0.0] * s for s in self.arch]

        total_loss = 0.0
        correct = 0

        for px, py, label in points:
            acts = self.forward_one([px, py])
            for l, a_vec in enumerate(acts):
                for j, av in enumerate(a_vec):
                    mean_acts[l][j] += av
            pred = acts[-1][0]
            p_clip = min(1.0 - 1e-7, max(1e-7, pred))
            total_loss += -(label * math.log(p_clip) + (1.0 - label) * math.log(1.0 - p_clip))
            if (pred >= 0.5) == (label >= 0.5):
                correct += 1

            delta = [pred - label]
            for l in range(n_layers - 1, -1, -1):
                prev_a = acts[l]
                W = self.weights[l]
                for j in range(len(W)):
                    dj = delta[j]
                    g_b[l][j] += dj
                    row_g = g_w[l][j]
                    for i in range(len(prev_a)):
                        row_g[i] += dj * prev_a[i]
                if l > 0:
                    prev_delta = [0.0] * len(prev_a)
                    for i in range(len(prev_a)):
                        s = 0.0
                        for j in range(len(W)):
                            s += W[j][i] * delta[j]
                        prev_delta[i] = s * (1.0 - prev_a[i] * prev_a[i])
                    delta = prev_delta

        self.t += 1
        inv_n = 1.0 / n_samples
        b1, b2, eps = 0.9, 0.999, 1e-8
        b1_corr = 1.0 - b1 ** self.t
        b2_corr = 1.0 - b2 ** self.t

        for l in range(n_layers):
            for j in range(len(self.weights[l])):
                gb = g_b[l][j] * inv_n
                self.last_b_grads[l][j] = gb
                self.m_b[l][j] = b1 * self.m_b[l][j] + (1.0 - b1) * gb
                self.v_b[l][j] = b2 * self.v_b[l][j] + (1.0 - b2) * gb * gb
                self.biases[l][j] -= lr * (self.m_b[l][j] / b1_corr) / (math.sqrt(self.v_b[l][j] / b2_corr) + eps)

                for i in range(len(self.weights[l][j])):
                    gw = g_w[l][j][i] * inv_n
                    self.last_w_grads[l][j][i] = gw
                    self.m_w[l][j][i] = b1 * self.m_w[l][j][i] + (1.0 - b1) * gw
                    self.v_w[l][j][i] = b2 * self.v_w[l][j][i] + (1.0 - b2) * gw * gw
                    self.weights[l][j][i] -= lr * (self.m_w[l][j][i] / b1_corr) / (
                        math.sqrt(self.v_w[l][j][i] / b2_corr) + eps
                    )

        self.last_acts = [[v * inv_n for v in row] for row in mean_acts]
        return total_loss * inv_n, correct * inv_n

    def boundary_grid(self, res: int = GRID_RES) -> List[float]:
        grid: List[float] = []
        for gy in range(res):
            y = 1.1 - 2.2 * (gy / (res - 1))
            for gx in range(res):
                x = -1.1 + 2.2 * (gx / (res - 1))
                grid.append(round(self.forward_one([x, y])[-1][0], 3))
        return grid
