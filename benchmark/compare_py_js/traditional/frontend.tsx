/**
 * Traditional React + Zustand + REST + WebSocket frontend.
 *
 * Implements the exact same Telemetry & Task Console as ve_app/frontend.tsx,
 * including DTO interfaces, API client, WS event switch-case, Zustand store
 * with immutable state cloning, and React components.
 */

import React from "react";
import { create } from "zustand";

// --- 1. Parallel DTO definitions (must stay in sync with backend Pydantic) ---

export interface DeviceDTO {
  name: string;
  metrics: Record<string, number>;
}

export interface TaskDTO {
  id: string;
  title: string;
  status: string;
  progress: number;
}

export interface ConfigDTO {
  gain: number;
  mode: string;
}

export interface CatalogDTO {
  version: string;
  models: Record<string, { dof: number; max_payload_kg: number; active: boolean }>;
}

// --- 2. Manual WS + REST adapter + Zustand store ---

export interface TraditionalStats {
  wsBytesReceived: number;
  wsMessagesReceived: number;
  selectorCalls: number;
  listRenders: number;
  targetRowRenders: number;
  unrelatedRowRenders: number;
  totalRowRenders: number;
  taskListRenders: number;
  configRenders: number;
}

export function createTraditionalStats(): TraditionalStats {
  return {
    wsBytesReceived: 0,
    wsMessagesReceived: 0,
    selectorCalls: 0,
    listRenders: 0,
    targetRowRenders: 0,
    unrelatedRowRenders: 0,
    totalRowRenders: 0,
    taskListRenders: 0,
    configRenders: 0,
  };
}

interface AppStoreState {
  baseUrl: string;
  status: string;
  tick: number;
  config: ConfigDTO;
  devices: Record<string, DeviceDTO>;
  deviceIds: string[];
  tasks: Record<string, TaskDTO>;
  catalog: CatalogDTO | null;
  toasts: string[];
  ws: WebSocket | null;

  connect: (httpBase: string, wsUrl: string, stats: TraditionalStats) => Promise<void>;
  disconnect: () => void;
  startTask: (id: string, title: string) => Promise<void>;
  cancelTask: (id: string) => Promise<void>;
  removeTask: (id: string) => Promise<void>;
  setGain: (gain: number) => Promise<void>;
  triggerBurst: (count: number, tick: number, mode: "delta" | "snapshot") => Promise<void>;
  triggerNotify: (msg: string) => Promise<Record<string, unknown>>;
}

export function createTraditionalStore() {
  return create<AppStoreState>((set, get) => ({
    baseUrl: "",
    status: "idle",
    tick: 0,
    config: { gain: 1.0, mode: "auto" },
    devices: {},
    deviceIds: [],
    tasks: {},
    catalog: null,
    toasts: [],
    ws: null,

    async connect(httpBase, wsUrl, stats) {
      set({ baseUrl: httpBase });
      const [snap, catalog] = await Promise.all([
        fetch(`${httpBase}/api/snapshot`).then((r) => r.json()),
        fetch(`${httpBase}/api/catalog`).then((r) => r.json()),
      ]);
      const snapBytes = JSON.stringify(snap).length + JSON.stringify(catalog).length;
      stats.wsBytesReceived += snapBytes;
      set({
        status: snap.status,
        tick: snap.tick,
        config: snap.config,
        devices: snap.devices,
        deviceIds: Object.keys(snap.devices),
        tasks: snap.tasks,
        catalog,
      });

      await new Promise<void>((resolve, reject) => {
        const ws = new WebSocket(wsUrl);
        ws.addEventListener("open", () => {
          set({ ws });
          resolve();
        });
        ws.addEventListener("error", (e) => reject(e));
        ws.addEventListener("message", (ev) => {
          const text = String(ev.data);
          stats.wsBytesReceived += text.length;
          stats.wsMessagesReceived += 1;
          const msg = JSON.parse(text);

          // Hand-written event switch-case + immutable cloning
          switch (msg.type) {
            case "metrics_delta":
              set((s) => {
                const nextDevices = { ...s.devices };
                for (const [devId, val] of Object.entries<number>(msg.changes)) {
                  const prev = nextDevices[devId];
                  if (prev) {
                    nextDevices[devId] = {
                      ...prev,
                      metrics: { ...prev.metrics, m0: val },
                    };
                  }
                }
                return { tick: msg.tick, devices: nextDevices };
              });
              break;
            case "full_snapshot":
              set({ tick: msg.tick, devices: msg.devices });
              break;
            case "task_added":
            case "task_updated":
              set((s) => ({ tasks: { ...s.tasks, [msg.task.id]: msg.task } }));
              break;
            case "task_removed":
              set((s) => {
                const next = { ...s.tasks };
                delete next[msg.id];
                return { tasks: next };
              });
              break;
            case "config_updated":
              set({ config: { ...msg.config } });
              break;
            case "ui_toast":
              set((s) => ({ toasts: [...s.toasts, msg.msg] }));
              ws.send(
                JSON.stringify({
                  type: "ui_toast_ack",
                  req_id: msg.req_id,
                  data: { displayed: true, count: get().toasts.length },
                })
              );
              break;
          }
        });
      });
    },

    disconnect() {
      get().ws?.close();
      set({ ws: null });
    },

    async startTask(id, title) {
      await fetch(`${get().baseUrl}/api/tasks`, {
        method: "POST",
        headers: { "Content-Type": "application/json" },
        body: JSON.stringify({ id, title }),
      });
    },

    async cancelTask(id) {
      await fetch(`${get().baseUrl}/api/tasks/${id}/cancel`, { method: "POST" });
    },

    async removeTask(id) {
      await fetch(`${get().baseUrl}/api/tasks/${id}`, { method: "DELETE" });
    },

    async setGain(gain) {
      await fetch(`${get().baseUrl}/api/config`, {
        method: "PUT",
        headers: { "Content-Type": "application/json" },
        body: JSON.stringify({ gain }),
      });
    },

    async triggerBurst(count, tick, mode) {
      await fetch(`${get().baseUrl}/api/sim/burst`, {
        method: "POST",
        headers: { "Content-Type": "application/json" },
        body: JSON.stringify({ count, tick, mode }),
      });
    },

    async triggerNotify(msg) {
      return fetch(`${get().baseUrl}/api/sim/notify`, {
        method: "POST",
        headers: { "Content-Type": "application/json" },
        body: JSON.stringify({ msg }),
      }).then((r) => r.json());
    },
  }));
}

export type TraditionalStoreHook = ReturnType<typeof createTraditionalStore>;

// --- 3. React UI Components ---

const DeviceRowOptimized = React.memo(function DeviceRowOptimized({
  id,
  useStore,
  stats,
}: {
  id: string;
  useStore: TraditionalStoreHook;
  stats: TraditionalStats;
}) {
  const m0 = useStore((s) => {
    stats.selectorCalls += 1;
    return s.devices[id]?.metrics.m0;
  });
  stats.totalRowRenders += 1;
  if (id === "dev_0010") stats.targetRowRenders += 1;
  if (id === "dev_0150") stats.unrelatedRowRenders += 1;
  return React.createElement("li", null, `${id}:${m0}`);
});

function DeviceRowCoarse({
  id,
  m0,
  stats,
}: {
  id: string;
  m0: number;
  stats: TraditionalStats;
}) {
  stats.totalRowRenders += 1;
  if (id === "dev_0010") stats.targetRowRenders += 1;
  if (id === "dev_0150") stats.unrelatedRowRenders += 1;
  return React.createElement("li", null, `${id}:${m0}`);
}

export function TraditionalConsole({
  useStore,
  stats,
  renderCount,
  coarse,
}: {
  useStore: TraditionalStoreHook;
  stats: TraditionalStats;
  renderCount: number;
  coarse: boolean;
}) {
  const config = useStore((s) => {
    stats.selectorCalls += 1;
    return s.config;
  });
  stats.configRenders += 1;

  const tasks = useStore((s) => {
    stats.selectorCalls += 1;
    return s.tasks;
  });
  stats.taskListRenders += 1;

  const catalog = useStore((s) => s.catalog);
  const toasts = useStore((s) => s.toasts);

  if (coarse) {
    // Typical AI-written React pattern: subscribing to the devices map directly
    const devices = useStore((s) => {
      stats.selectorCalls += 1;
      return s.devices;
    });
    stats.listRenders += 1;
    const ids = Object.keys(devices).slice(0, renderCount);
    return React.createElement(
      "div",
      null,
      React.createElement("span", { id: "cfg" }, `${config.mode}:${config.gain}`),
      React.createElement("span", { id: "cat" }, catalog?.models.arm6?.dof ?? 0),
      React.createElement("span", { id: "toasts" }, toasts.length),
      React.createElement(
        "ul",
        { id: "tasks" },
        Object.values(tasks).map((t) =>
          React.createElement("li", { key: t.id }, `${t.id}:${t.status}`)
        )
      ),
      React.createElement(
        "ul",
        { id: "devs" },
        ids.map((id) =>
          React.createElement(DeviceRowCoarse, {
            key: id,
            id,
            m0: devices[id].metrics.m0,
            stats,
          })
        )
      )
    );
  }

  // Hand-optimized Zustand: list subscribes only to deviceIds; each row has its own leaf selector
  const deviceIds = useStore((s) => {
    stats.selectorCalls += 1;
    return s.deviceIds;
  });
  stats.listRenders += 1;

  return React.createElement(
    "div",
    null,
    React.createElement("span", { id: "cfg" }, `${config.mode}:${config.gain}`),
    React.createElement("span", { id: "cat" }, catalog?.models.arm6?.dof ?? 0),
    React.createElement("span", { id: "toasts" }, toasts.length),
    React.createElement(
      "ul",
      { id: "tasks" },
      Object.values(tasks).map((t) =>
        React.createElement("li", { key: t.id }, `${t.id}:${t.status}`)
      )
    ),
    React.createElement(
      "ul",
      { id: "devs" },
      deviceIds.slice(0, renderCount).map((id) =>
        React.createElement(DeviceRowOptimized, { key: id, id, useStore, stats })
      )
    )
  );
}
