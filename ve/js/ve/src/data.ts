/**
 * Pure TypeScript VE Data layer — reactive ordered tree with signal bubbling.
 * Aligned 1:1 with C++ ve::Data (origin/dev_data).
 */

import type { Asset } from "./asset.js";

export const PATH_SEP = "/";
export const KEY_SEP = "#";

export const DATA_CHANGED = 0xffff0010;
export const DATA_ADDED = 0xffff0011;
export const DATA_REMOVED = 0xffff0012;
export const DATA_ACTIVATED = 0xffff001f;

export const COPY_INSERT = 0x01;
export const COPY_REMOVE = 0x02;
export const COPY_UPDATE = 0x04;
export const COPY_REPLACE = 0x08;
export const COPY_DEFAULT = COPY_INSERT | COPY_REPLACE;
export const COPY_STRICT = COPY_DEFAULT | COPY_REMOVE;

export interface DataEvent {
  readonly signal: number;
  readonly source: Data;
  readonly target: Data;
  readonly path: string;
  readonly op: string;
  readonly value?: unknown;
  readonly oldValue?: unknown;
  readonly key: string;
  readonly index: number;
  readonly overlap: number;
  readonly origin?: string;
}

export type WireNode =
  | [name: string]
  | [name: string, value: unknown]
  | [name: string, value: unknown, children: WireNode[]];

export type Listener = (ev: DataEvent) => void;
export type Unsub = () => void;

export function parseKey(key: string, keySep: string = KEY_SEP): [string, number] {
  if (!key) return ["", 0];
  const pos = key.lastIndexOf(keySep);
  if (pos === -1) return [key, 0];
  const suffix = key.slice(pos + 1);
  if (/^-?\d+$/.test(suffix)) {
    return [key.slice(0, pos), Number.parseInt(suffix, 10)];
  }
  return [key, 0];
}

export function toKey(name: string, index: number = 0, keySep: string = KEY_SEP): string {
  if (!name) return `${keySep}${index}`;
  return index === 0 ? name : `${name}${keySep}${index}`;
}

export function splitPath(path: string, pathSep: string = PATH_SEP): string[] {
  if (!path) return [];
  return path.split(pathSep).filter(Boolean);
}

function valuesEqual(a: unknown, b: unknown): boolean {
  if (Object.is(a, b)) return true;
  if (a === null || b === null || typeof a !== "object" || typeof b !== "object") {
    return false;
  }
  if (a instanceof Uint8Array && b instanceof Uint8Array) {
    if (a.byteLength !== b.byteLength) return false;
    for (let i = 0; i < a.byteLength; i++) {
      if (a[i] !== b[i]) return false;
    }
    return true;
  }
  if (Array.isArray(a) && Array.isArray(b)) {
    if (a.length !== b.length) return false;
    for (let i = 0; i < a.length; i++) {
      if (!valuesEqual(a[i], b[i])) return false;
    }
    return true;
  }
  if (Array.isArray(a) !== Array.isArray(b)) return false;
  const ka = Object.keys(a as Record<string, unknown>);
  const kb = Object.keys(b as Record<string, unknown>);
  if (ka.length !== kb.length) return false;
  for (const k of ka) {
    if (!Object.prototype.hasOwnProperty.call(b, k)) return false;
    if (!valuesEqual((a as Record<string, unknown>)[k], (b as Record<string, unknown>)[k])) {
      return false;
    }
  }
  return true;
}

// --- Batching state (coalesces remote sync & UI notifications) ---

let batchDepth = 0;
let currentOriginValue: string | undefined = undefined;
const batchFlushHooks: Array<() => void> = [];

export function batch<T>(fn: () => T, origin?: string): T {
  const prevOrigin = currentOriginValue;
  if (origin !== undefined) currentOriginValue = origin;
  batchDepth++;
  try {
    return fn();
  } finally {
    batchDepth--;
    if (batchDepth === 0) {
      currentOriginValue = undefined;
      for (const hook of [...batchFlushHooks]) hook();
    } else {
      currentOriginValue = prevOrigin;
    }
  }
}

export function currentBatchDepth(): number {
  return batchDepth;
}

export function currentOrigin(): string | undefined {
  return currentOriginValue;
}

export function addBatchFlushHook(fn: () => void): Unsub {
  batchFlushHooks.push(fn);
  return () => {
    const idx = batchFlushHooks.indexOf(fn);
    if (idx >= 0) batchFlushHooks.splice(idx, 1);
  };
}

// --- Data class ---

export class Data {
  private _name: string;
  private _value: unknown;
  private _parent: Data | null = null;
  private _children: Data[] = [];
  private _nameIndex: Map<string, number[]> = new Map();
  private _indexDirty = false;
  private _watching = false;
  private _silent = false;
  private _listeners: Map<number, Listener[]> = new Map();

  constructor(name: string = "", value: unknown = null) {
    this._name = name;
    this._value = value === undefined ? null : value;
  }

  // --- identity & navigation ---

  name(): string {
    return this._name;
  }

  parent(level: number = 1): Data | null {
    let cur: Data | null = this;
    for (let i = 0; i < level; i++) {
      if (!cur) return null;
      cur = cur._parent;
    }
    return cur;
  }

  isAncestorOf(other: Data | null): boolean {
    let cur = other ? other._parent : null;
    while (cur) {
      if (cur === this) return true;
      cur = cur._parent;
    }
    return false;
  }

  path(ancestor: Data | null = null, pathSep: string = PATH_SEP): string {
    const parts: string[] = [];
    let cur: Data | null = this;
    while (cur && cur !== ancestor && cur._parent) {
      parts.push(cur._parent.keyOf(cur));
      cur = cur._parent;
    }
    parts.reverse();
    return parts.join(pathSep);
  }

  private _ensureIndex(): void {
    if (!this._indexDirty) return;
    this._nameIndex.clear();
    for (let i = 0; i < this._children.length; i++) {
      const n = this._children[i]._name;
      if (n) {
        let arr = this._nameIndex.get(n);
        if (!arr) {
          arr = [];
          this._nameIndex.set(n, arr);
        }
        arr.push(i);
      }
    }
    this._indexDirty = false;
  }

  indexOf(child: Data): number {
    return this._children.indexOf(child);
  }

  keyOf(child: Data, keySep: string = KEY_SEP): string {
    const pos = this._children.indexOf(child);
    if (pos < 0) return "";
    if (!child._name) return toKey("", pos, keySep);
    this._ensureIndex();
    const positions = this._nameIndex.get(child._name);
    const ov = positions ? positions.indexOf(pos) : 0;
    return toKey(child._name, ov < 0 ? 0 : ov, keySep);
  }

  // --- children read ---

  count(name?: string): number {
    if (name === undefined) return this._children.length;
    if (name === "") {
      let c = 0;
      for (const ch of this._children) if (ch._name === "") c++;
      return c;
    }
    this._ensureIndex();
    return this._nameIndex.get(name)?.length ?? 0;
  }

  size(): number {
    return this._children.length;
  }

  empty(): boolean {
    return this._children.length === 0;
  }

  child(keyOrIndex: number | string, overlap: number = 0): Data | null {
    if (typeof keyOrIndex === "number") {
      let idx = keyOrIndex;
      if (idx < 0) idx += this._children.length;
      return idx >= 0 && idx < this._children.length ? this._children[idx] : null;
    }
    if (keyOrIndex === "") return this.child(overlap);
    this._ensureIndex();
    const positions = this._nameIndex.get(keyOrIndex);
    if (!positions || positions.length === 0) return null;
    let ov = overlap;
    if (ov < 0) ov += positions.length;
    return ov >= 0 && ov < positions.length ? this._children[positions[ov]] : null;
  }

  children(nameOrOffset: string | number = 0, limit: number = -1): Data[] {
    if (typeof nameOrOffset === "string") {
      if (nameOrOffset === "") return this._children.filter((c) => c._name === "");
      this._ensureIndex();
      return (this._nameIndex.get(nameOrOffset) ?? []).map((i) => this._children[i]);
    }
    const n = this._children.length;
    let offset = nameOrOffset;
    if (offset < 0) offset = Math.max(0, n + offset);
    if (offset >= n) return [];
    if (limit < 0) return this._children.slice(offset);
    return this._children.slice(offset, offset + limit);
  }

  childEntries(offset: number = 0, limit: number = -1): Array<{ key: string; data: Data }> {
    const n = this._children.length;
    let start = offset < 0 ? Math.max(0, n + offset) : offset;
    if (start >= n) return [];
    const end = limit < 0 ? n : Math.min(n, start + limit);
    const seen = new Map<string, number>();
    const out: Array<{ key: string; data: Data }> = [];
    for (let i = 0; i < n; i++) {
      const ch = this._children[i];
      let key: string;
      if (ch._name) {
        const ov = seen.get(ch._name) ?? 0;
        seen.set(ch._name, ov + 1);
        key = toKey(ch._name, ov);
      } else {
        key = toKey("", i);
      }
      if (i >= start && i < end) {
        out.push({ key, data: ch });
      }
    }
    return out;
  }

  childNames(): string[] {
    const seen = new Set<string>();
    const out: string[] = [];
    for (const ch of this._children) {
      if (ch._name && !seen.has(ch._name)) {
        seen.add(ch._name);
        out.push(ch._name);
      }
    }
    return out;
  }

  /** Alias for childNames() (common plural form). */
  childrenNames(): string[] {
    return this.childNames();
  }

  /** List direct child keys in insertion order (matches VE REPL `ls`). */
  ls(offset: number = 0, limit: number = -1): string[] {
    return this.childEntries(offset, limit).map((e) => e.key);
  }

  /** Alias for ls() (idiomatic JS/Python key listing). */
  keys(offset: number = 0, limit: number = -1): string[] {
    return this.ls(offset, limit);
  }

  has(key: string): boolean {
    return this.findKey(key) !== null;
  }

  first(): Data | null {
    return this._children.length > 0 ? this._children[0] : null;
  }

  last(): Data | null {
    return this._children.length > 0 ? this._children[this._children.length - 1] : null;
  }

  sibling(offset: number): Data | null {
    if (!this._parent) return null;
    const idx = this._parent.indexOf(this);
    if (idx < 0) return null;
    const target = idx + offset;
    return target >= 0 && target < this._parent._children.length
      ? this._parent._children[target]
      : null;
  }

  prev(): Data | null {
    return this.sibling(-1);
  }

  next(): Data | null {
    return this.sibling(1);
  }

  [Symbol.iterator](): Iterator<Data> {
    return this._children[Symbol.iterator]();
  }

  // --- key & path lookup (2x2: find/get read-only, at/set mutating) ---

  findKey(key: string, keySep: string = KEY_SEP): Data | null {
    const [name, idx] = parseKey(key, keySep);
    return !name ? this.child(idx) : this.child(name, idx);
  }

  atKey(keyOrIndex: number | string, overlap: number = 0, keySep: string = KEY_SEP): Data {
    if (typeof keyOrIndex === "number") {
      let idx = keyOrIndex < 0 ? Math.max(0, this._children.length + keyOrIndex) : keyOrIndex;
      while (this._children.length <= idx) this.append("");
      return this._children[idx];
    }
    const [name, idx] =
      overlap !== 0 ? [keyOrIndex, overlap] : parseKey(keyOrIndex, keySep);
    if (!name) {
      const targetIdx = idx < 0 ? Math.max(0, this._children.length + idx) : idx;
      while (this._children.length <= targetIdx) this.append("");
      return this._children[targetIdx];
    }
    const existing = this.child(name, idx);
    if (existing) return existing;
    const curCnt = this.count(name);
    let lastNode!: Data;
    for (let i = curCnt; i <= idx; i++) {
      lastNode = this.append(name);
    }
    return lastNode;
  }

  find(path: string, pathSep: string = PATH_SEP, keySep: string = KEY_SEP): Data | null {
    let cur: Data | null = this;
    for (const seg of splitPath(path, pathSep)) {
      if (!cur) return null;
      cur = cur.findKey(seg, keySep);
    }
    return cur;
  }

  at(
    pathOrIndex: string | number,
    overlap: number = 0,
    pathSep: string = PATH_SEP,
    keySep: string = KEY_SEP
  ): Data {
    if (typeof pathOrIndex === "number") return this.atKey(pathOrIndex);
    if (overlap !== 0) return this.atKey(pathOrIndex, overlap, keySep);
    let cur: Data = this;
    for (const seg of splitPath(pathOrIndex, pathSep)) {
      cur = cur.atKey(seg, 0, keySep);
    }
    return cur;
  }

  // --- value get / set / update ---

  get<T = unknown>(pathOrIndex?: string | number, overlap: number = 0): T {
    if (pathOrIndex === undefined) return this._value as T;
    let ch: Data | null;
    if (typeof pathOrIndex === "number") ch = this.child(pathOrIndex);
    else if (overlap !== 0) ch = this.child(pathOrIndex, overlap);
    else ch = this.find(pathOrIndex);
    return (ch ? ch._value : null) as T;
  }

  set(value: unknown): this;
  set(path: string | number, value: unknown): this;
  set(a: unknown, b?: unknown): this {
    if (arguments.length === 1) {
      const oldValue = this._value;
      this._value = a === undefined ? null : a;
      this._emitChange(DATA_CHANGED, "set", { value: this._value, oldValue });
      return this;
    }
    const target = this.at(a as string | number);
    target.set(b);
    return this;
  }

  update(value: unknown): boolean;
  update(path: string | number, value: unknown): boolean;
  update(a: unknown, b?: unknown): boolean {
    if (arguments.length === 1) {
      const next = a === undefined ? null : a;
      if (valuesEqual(this._value, next)) return false;
      this.set(next);
      return true;
    }
    const target = this.at(a as string | number);
    return target.update(b);
  }

  // --- child mutations ---

  insert(child: Data, index: number = -1): boolean {
    if (child === this || child.isAncestorOf(this)) return false;
    if (child._parent) child._parent.take(child);
    const n = this._children.length;
    const pos = index < 0 ? Math.max(0, n + index + 1) : Math.min(n, index);
    child._parent = this;
    this._children.splice(pos, 0, child);
    if (pos === n && !this._indexDirty) {
      if (child._name) {
        let arr = this._nameIndex.get(child._name);
        if (!arr) {
          arr = [];
          this._nameIndex.set(child._name, arr);
        }
        arr.push(pos);
      }
    } else {
      this._indexDirty = true;
    }
    const key = this.keyOf(child);
    this._emitChange(DATA_ADDED, "add", { key, index: pos, overlap: 0, value: child });
    return true;
  }

  append(name: string = "", overlap: number = 0): Data {
    if (overlap > 0) return this.atKey(name, overlap);
    const node = new Data(name);
    this.insert(node, -1);
    return node;
  }

  take(target: Data | number | string, overlap: number = 0): Data | null {
    const node = target instanceof Data ? target : this.child(target, overlap);
    if (!node || node._parent !== this) return null;
    const pos = this._children.indexOf(node);
    if (pos < 0) return null;
    const key = this.keyOf(node);
    this._children.splice(pos, 1);
    node._parent = null;
    this._indexDirty = true;
    this._emitChange(DATA_REMOVED, "remove", { key, index: pos, overlap: 0, oldValue: node });
    return node;
  }

  remove(target: Data | number | string, overlap?: number): boolean {
    if (typeof target === "string" && overlap === undefined) {
      const matches = this.children(target);
      if (matches.length === 0) return false;
      for (let i = matches.length - 1; i >= 0; i--) {
        this.take(matches[i]);
      }
      return true;
    }
    return this.take(target, overlap ?? 0) !== null;
  }

  erase(path: string): boolean {
    const node = this.find(path);
    if (!node || !node._parent) return false;
    return node._parent.take(node) !== null;
  }

  /** Short alias for erase/remove (matches VE REPL `rm`). */
  rm(target: Data | number | string): boolean {
    if (typeof target === "string" && (target.includes(PATH_SEP) || target.includes(KEY_SEP))) {
      return this.erase(target);
    }
    return this.remove(target);
  }

  clear(): void {
    if (this._children.length === 0) return;
    const cnt = this._children.length;
    for (const ch of this._children) ch._parent = null;
    this._children.length = 0;
    this._nameIndex.clear();
    this._indexDirty = false;
    this._emitChange(DATA_REMOVED, "clear", { key: "#0", index: 0, overlap: cnt - 1 });
  }

  // --- copy / conversion / asset import ---

  copy(other: Data, copyFlags: number = COPY_DEFAULT, depth: number = -1): this {
    const doInsert = (copyFlags & COPY_INSERT) !== 0;
    const doRemove = (copyFlags & COPY_REMOVE) !== 0;
    const doUpdate = (copyFlags & COPY_UPDATE) !== 0;
    const doReplace = (copyFlags & COPY_REPLACE) !== 0;

    if (depth !== 0) {
      const otherEntries = other.childEntries();
      const otherKeys = new Set(otherEntries.map((e) => e.key));

      if (doRemove) {
        const toRemove = this.childEntries()
          .filter((e) => !otherKeys.has(e.key))
          .map((e) => e.data);
        for (const ch of toRemove) this.take(ch);
      }

      const nextDepth = depth < 0 ? -1 : depth - 1;
      for (const { key, data: srcChild } of otherEntries) {
        let dstChild = this.findKey(key);
        if (!dstChild) {
          if (!doInsert) continue;
          dstChild = this.append(srcChild._name);
        }
        dstChild.copy(srcChild, copyFlags, nextDepth);
      }
    }

    if (doReplace || this._value === null) {
      if (doUpdate) this.update(other._value);
      else this.set(other._value);
    }
    return this;
  }

  fromAsset(src: Asset, copyFlags: number = COPY_DEFAULT, depth: number = -1): this {
    return this.copy(src.toData(depth), copyFlags, depth);
  }

  toNative(depth: number = -1, autoIgnore: boolean = true): unknown {
    if (depth === 0 || this._children.length === 0) return this._value;
    const visible = autoIgnore
      ? this._children.filter((c) => !c._name.startsWith("_"))
      : this._children;
    if (visible.length === 0) return this._value;
    const nextDepth = depth < 0 ? -1 : depth - 1;
    if (visible.every((c) => c._name === "")) {
      return visible.map((c) => c.toNative(nextDepth, autoIgnore));
    }
    const out: Record<string, unknown> = {};
    const seen = new Map<string, number>();
    for (let i = 0; i < visible.length; i++) {
      const c = visible[i];
      let key: string;
      if (c._name) {
        const ov = seen.get(c._name) ?? 0;
        seen.set(c._name, ov + 1);
        key = toKey(c._name, ov);
      } else {
        key = toKey("", i);
      }
      out[key] = c.toNative(nextDepth, autoIgnore);
    }
    return out;
  }

  fromNative(val: unknown, copyFlags: number = COPY_DEFAULT): this {
    return this.copy(nativeToData(this._name, val), copyFlags);
  }

  toWireTree(depth: number = -1, autoIgnore: boolean = false): WireNode {
    if (depth !== 0 && this._children.length > 0) {
      const nextDepth = depth < 0 ? -1 : depth - 1;
      const ch: WireNode[] = [];
      for (const c of this._children) {
        if (autoIgnore && c._name.startsWith("_")) continue;
        ch.push(c.toWireTree(nextDepth, autoIgnore));
      }
      if (ch.length > 0) return [this._name, this._value, ch];
    }
    if (this._value === null) return [this._name];
    return [this._name, this._value];
  }

  static fromWireTree(wire: WireNode | { n?: string; v?: unknown; c?: WireNode[] }): Data {
    if (Array.isArray(wire)) {
      const name = wire[0] ?? "";
      const val = wire.length > 1 && wire[1] !== undefined ? wire[1] : null;
      const node = new Data(name, val);
      if (wire.length > 2 && Array.isArray(wire[2])) {
        for (const chWire of wire[2]) {
          const child = Data.fromWireTree(chWire);
          child._parent = node;
          node._children.push(child);
        }
        node._indexDirty = true;
      }
      return node;
    }
    const node = new Data(wire.n ?? "", wire.v === undefined ? null : wire.v);
    if (wire.c) {
      for (const chWire of wire.c) {
        const child = Data.fromWireTree(chWire);
        child._parent = node;
        node._children.push(child);
      }
      node._indexDirty = true;
    }
    return node;
  }

  /**
   * Lossless debug text tree aligned with C++ ve::Data::dump().
   */
  dump(depth: number = -1, indent: number = 2): string {
    const lines: string[] = [];
    const walk = (node: Data, level: number, label: string): void => {
      const pad = " ".repeat(level * indent);
      const valStr = node._value === null ? "" : ` = ${JSON.stringify(node._value)}`;
      lines.push(`${pad}${label}${valStr}`);
      if (depth >= 0 && level >= depth) return;
      for (const { key, data } of node.childEntries()) {
        walk(data, level + 1, key);
      }
    };
    const rootLabel = this._parent ? this._parent.keyOf(this) : this._name || "/";
    walk(this, 0, rootLabel);
    return lines.join("\n");
  }

  /** Short alias for dump() (matches VE REPL `tree`). */
  tree(depth: number = -1, indent: number = 2): string {
    return this.dump(depth, indent);
  }

  pwd(): string {
    return this.path();
  }

  cd(path: string, pathSep: string = PATH_SEP, keySep: string = KEY_SEP): Data | null {
    return this.find(path, pathSep, keySep);
  }

  up(levels: number = 1): Data | null {
    return levels <= 0 ? this : this.parent(levels);
  }

  mk(path: string, pathSep: string = PATH_SEP, keySep: string = KEY_SEP): Data {
    return this.at(path, 0, pathSep, keySep);
  }

  mkPath(path: string, pathSep: string = PATH_SEP, keySep: string = KEY_SEP): Data {
    return this.at(path, 0, pathSep, keySep);
  }

  cp(other: Data, copyFlags: number = COPY_DEFAULT, depth: number = -1): this {
    return this.copy(other, copyFlags, depth);
  }

  // --- signals & bubbling ---

  isWatching(): boolean {
    return this._watching;
  }

  watch(on: boolean = true): this {
    this._watching = on;
    return this;
  }

  watchAll(on: boolean = true): this {
    this._watching = on;
    for (const ch of this._children) ch.watchAll(on);
    return this;
  }

  isSilent(): boolean {
    return this._silent;
  }

  silent(on: boolean = true): this {
    this._silent = on;
    return this;
  }

  silentAll(on: boolean = true): this {
    this._silent = on;
    for (const ch of this._children) ch.silentAll(on);
    return this;
  }

  on(signal: number, fn: Listener): Unsub {
    let list = this._listeners.get(signal);
    if (!list) {
      list = [];
      this._listeners.set(signal, list);
    }
    list.push(fn);
    return () => {
      const cur = this._listeners.get(signal);
      if (!cur) return;
      const idx = cur.indexOf(fn);
      if (idx >= 0) cur.splice(idx, 1);
    };
  }

  connect = this.on.bind(this);

  once(signal: number, fn: Listener): Unsub {
    const unsub = this.on(signal, (ev) => {
      unsub();
      fn(ev);
    });
    return unsub;
  }

  onChanged(fn: Listener): Unsub {
    return this.on(DATA_CHANGED, fn);
  }

  onAdded(fn: Listener): Unsub {
    return this.on(DATA_ADDED, fn);
  }

  onRemoved(fn: Listener): Unsub {
    return this.on(DATA_REMOVED, fn);
  }

  onActivated(fn: Listener): Unsub {
    return this.on(DATA_ACTIVATED, fn);
  }

  thenChanged(): Promise<DataEvent> {
    return new Promise((resolve) => {
      this.once(DATA_CHANGED, resolve);
    });
  }

  activate(signal: number, source?: Data, event?: DataEvent): void {
    const src = source ?? this;
    const ev: DataEvent = event ?? {
      signal,
      source: src,
      target: this,
      path: src.path(),
      op: "activate",
      value: src._value,
      key: "",
      index: -1,
      overlap: 0,
      origin: currentOriginValue,
    };
    let cur: Data | null = this;
    while (cur) {
      if (cur._silent) break;
      if (cur._watching) cur._dispatch(DATA_ACTIVATED, ev);
      cur = cur._parent;
    }
  }

  private _dispatch(signal: number, ev: DataEvent): void {
    const list = this._listeners.get(signal);
    if (!list || list.length === 0) return;
    for (const fn of [...list]) fn(ev);
  }

  private _emitChange(
    signal: number,
    op: string,
    extra: Partial<Pick<DataEvent, "value" | "oldValue" | "key" | "index" | "overlap">>
  ): void {
    if (this._silent) return;
    const ev: DataEvent = {
      signal,
      source: this,
      target: this,
      path: this.path(),
      op,
      value: extra.value,
      oldValue: extra.oldValue,
      key: extra.key ?? "",
      index: extra.index ?? -1,
      overlap: extra.overlap ?? 0,
      origin: currentOriginValue,
    };
    this._dispatch(signal, ev);
    this.activate(signal, this, ev);
  }
}

function nativeToData(name: string, obj: unknown): Data {
  const node = new Data(name);
  if (Array.isArray(obj)) {
    for (const item of obj) {
      const ch = nativeToData("", item);
      node.insert(ch);
    }
  } else if (obj !== null && typeof obj === "object" && !(obj instanceof Uint8Array)) {
    for (const [k, v] of Object.entries(obj as Record<string, unknown>)) {
      const ch = nativeToData(k, v);
      node.insert(ch);
    }
  } else {
    node.set(obj === undefined ? null : obj);
  }
  return node;
}

// --- Global Data root & ve.d(path) shortcut ---

let globalRoot = new Data("");

export const data = {
  root(): Data {
    return globalRoot;
  },
  reset(): Data {
    globalRoot = new Data("");
    return globalRoot;
  },
};

export function d(path?: string): Data;
export function d(path: string, autoCreate: true): Data;
export function d(path: string, autoCreate: false): Data | null;
export function d(path: string = "", autoCreate: boolean = true): Data | null {
  if (!path) return globalRoot;
  return autoCreate ? globalRoot.at(path) : globalRoot.find(path);
}
