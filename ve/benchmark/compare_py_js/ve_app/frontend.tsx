/**
 * VE React frontend: Pure ve + ve/react.
 *
 * ZERO DTO interfaces, ZERO Zustand store, ZERO REST client, ZERO WS message switch-case.
 * Components read live synced Data nodes, read-only Asset shards, and run Commands directly.
 */

import React from "react";
import ve, { Asset, asset, cmd, d } from "ve";
import { useAsset, useChildren, useData } from "ve/react";

export interface VeStats {
  listRenders: number;
  targetRowRenders: number;
  unrelatedRowRenders: number;
  totalRowRenders: number;
  taskListRenders: number;
  configRenders: number;
}

export function createVeStats(): VeStats {
  return {
    listRenders: 0,
    targetRowRenders: 0,
    unrelatedRowRenders: 0,
    totalRowRenders: 0,
    taskListRenders: 0,
    configRenders: 0,
  };
}

// --- Components read Data / Asset directly, invoke Commands directly ---

const DeviceRow = React.memo(function DeviceRow({ id, stats }: { id: string; stats: VeStats }) {
  const m0 = useData<number>(`devices/${id}/m0`);
  stats.totalRowRenders += 1;
  if (id === "dev_0010") stats.targetRowRenders += 1;
  if (id === "dev_0150") stats.unrelatedRowRenders += 1;
  return React.createElement("li", null, `${id}:${m0}`);
});

function DeviceList({ renderCount, stats }: { renderCount: number; stats: VeStats }) {
  const children = useChildren("devices");
  stats.listRenders += 1;
  return React.createElement(
    "ul",
    { id: "devs" },
    children
      .slice(0, renderCount)
      .map(({ key }) => React.createElement(DeviceRow, { key, id: key, stats }))
  );
}

const TaskRow = React.memo(function TaskRow({ id }: { id: string }) {
  const status = useData<string>(`tasks/${id}`);
  return React.createElement("li", null, `${id}:${status}`);
});

function TaskList({ stats }: { stats: VeStats }) {
  const tasks = useChildren("tasks");
  stats.taskListRenders += 1;
  return React.createElement(
    "ul",
    { id: "tasks" },
    tasks.map(({ key }) => React.createElement(TaskRow, { key, id: key }))
  );
}

function ConfigBar({ stats }: { stats: VeStats }) {
  const mode = useData<string>("config/mode", "auto");
  const gain = useData<number>("config/gain", 1.0);
  stats.configRenders += 1;
  return React.createElement("span", { id: "cfg" }, `${mode}:${gain}`);
}

function CatalogBadge() {
  const dof = useAsset<number>("catalog/models/arm6/dof", 0);
  return React.createElement("span", { id: "cat" }, dof);
}

function ToastBadge() {
  const toasts = useChildren("ui/toasts");
  return React.createElement("span", { id: "toasts" }, toasts.length);
}

export function VeConsole({ renderCount, stats }: { renderCount: number; stats: VeStats }) {
  return React.createElement(
    "div",
    null,
    React.createElement(ConfigBar, { stats }),
    React.createElement(CatalogBadge),
    React.createElement(ToastBadge),
    React.createElement(TaskList, { stats }),
    React.createElement(DeviceList, { renderCount, stats })
  );
}

// One-liner startup: connect WS + fetch binary Asset + register frontend ui.toast command
export async function connectVeConsole(httpBase: string, wsUrl: string) {
  cmd.reg<{ msg: string }>("ui.toast", ({ msg }) => {
    d("ui/toasts").append().set(String(msg));
    return { displayed: true, count: d("ui/toasts").count() };
  });
  const [link, catalog] = await Promise.all([
    ve.connect(wsUrl, { reconnect: false }),
    Asset.fetch(`${httpBase}/asset/catalog`),
  ]);
  asset.mount("catalog", catalog);
  return link;
}
