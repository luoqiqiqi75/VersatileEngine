/**
 * Pure TypeScript VE Data layer — reactive ordered tree with signal bubbling.
 *
 * Optimized for V8/SpiderMonkey hot paths and low leaf memory:
 *  - Leaf nodes allocate zero child arrays, name-index maps, or listener maps.
 *  - Unique child names store raw numeric indices (upgrading to number[] only on overlap).
 *  - Mutations skip path/key/DataEvent allocation when unobserved.
 *  - find(path) scans separators in-place with zero split() array allocation.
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

type NameSlot = number | number[];
const EMPTY_ITER: readonly Data[] = Object.freeze([]);

export function parseKey(key: string, keySep: string = KEY_SEP): [string, number] {
  if (!key) return ["", 0];
  const pos = key.lastIndexOf(keySep);
  if (pos === -1) return [key, 0];
  const suffix = key.slice(pos + 1);
  if (suffix.length > 0 && /^-?\d+$/.test(suffix)) {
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
  private _children: Data[] | null = null;
  private _nameIndex: Map<string, NameSlot> | null = null;
  private _indexDirty = false;
  private _hasOverlap = false;
  private _watching = false;
  private _silent = false;
  private _listeners: Map<number, Listener[]> | null = null;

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

  private _ensureIndex(): Map<string, NameSlot> | null {
    const children = this._children;
    if (!children || children.length === 0) {
      this._nameIndex = null;
      this._indexDirty = false;
      this._hasOverlap = false;
      return null;
    }
    if (!this._indexDirty && this._nameIndex !== null) return this._nameIndex;
    const map = this._nameIndex ?? new Map<string, NameSlot>();
    map.clear();
    let hasOverlap = false;
    for (let i = 0; i < children.length; i++) {
      const n = children[i]._name;
      if (n) {
        const existing = map.get(n);
        if (existing === undefined) {
          map.set(n, i);
        } else {
          hasOverlap = true;
          if (typeof existing === "number") {
            map.set(n, [existing, i]);
          } else {
            existing.push(i);
          }
        }
      }
    }
    this._nameIndex = map;
    this._indexDirty = false;
    this._hasOverlap = hasOverlap;
    return map;
  }

  indexOf(child: Data): number {
    const children = this._children;
    if (!children || child._parent !== this) return -1;
    const nm = child._name;
    if (nm && !this._indexDirty && this._nameIndex) {
      const slot = this._nameIndex.get(nm);
      if (slot === undefined) return -1;
      if (typeof slot === "number") return children[slot] === child ? slot : -1;
      for (let i = 0; i < slot.length; i++) {
        if (children[slot[i]] === child) return slot[i];
      }
      return -1;
    }
    return children.indexOf(child);
  }

  keyOf(child: Data, keySep: string = KEY_SEP): string {
    const children = this._children;
    if (!children || child._parent !== this) return "";
    const nm = child._name;
    if (!nm) {
      const pos = children.indexOf(child);
      return pos < 0 ? "" : toKey("", pos, keySep);
    }
    if (!this._hasOverlap) return nm;
    const map = this._ensureIndex();
    const slot = map?.get(nm);
    if (slot === undefined) return "";
    if (typeof slot === "number") return children[slot] === child ? nm : "";
    for (let ov = 0; ov < slot.length; ov++) {
      if (children[slot[ov]] === child) return toKey(nm, ov, keySep);
    }
    return "";
  }

  // --- children read ---

  count(name?: string): number {
    const children = this._children;
    if (!children || children.length === 0) return 0;
    if (name === undefined) return children.length;
    if (name === "") {
      let c = 0;
      for (const ch of children) if (ch._name === "") c++;
      return c;
    }
    const map = this._ensureIndex();
    const slot = map?.get(name);
    if (slot === undefined) return 0;
    return typeof slot === "number" ? 1 : slot.length;
  }

  size(): number {
    return this._children ? this._children.length : 0;
  }

  empty(): boolean {
    return !this._children || this._children.length === 0;
  }

  child(keyOrIndex: number | string, overlap: number = 0): Data | null {
    const children = this._children;
    if (!children || children.length === 0) return null;
    if (typeof keyOrIndex === "number") {
      let idx = keyOrIndex < 0 ? keyOrIndex + children.length : keyOrIndex;
      return idx >= 0 && idx < children.length ? children[idx] : null;
    }
    if (keyOrIndex === "") return this.child(overlap);
    const map = this._ensureIndex();
    const slot = map?.get(keyOrIndex);
    if (slot === undefined) return null;
    if (typeof slot === "number") {
      return overlap === 0 || overlap === -1 ? children[slot] : null;
    }
    let ov = overlap < 0 ? overlap + slot.length : overlap;
    return ov >= 0 && ov < slot.length ? children[slot[ov]] : null;
  }

  children(nameOrOffset: string | number = 0, limit: number = -1): Data[] {
    const children = this._children;
    if (!children || children.length === 0) return [];
    if (typeof nameOrOffset === "string") {
      if (nameOrOffset === "") return children.filter((c) => c._name === "");
      const map = this._ensureIndex();
      const slot = map?.get(nameOrOffset);
      if (slot === undefined) return [];
      return typeof slot === "number" ? [children[slot]] : slot.map((i) => children[i]);
    }
    const n = children.length;
    const offset = nameOrOffset < 0 ? Math.max(0, n + nameOrOffset) : nameOrOffset;
    if (offset >= n) return [];
    return limit < 0 ? children.slice(offset) : children.slice(offset, offset + limit);
  }

  childEntries(offset: number = 0, limit: number = -1): Array<{ key: string; data: Data }> {
    const children = this._children;
    if (!children || children.length === 0) return [];
    const n = children.length;
    const start = offset < 0 ? Math.max(0, n + offset) : offset;
    if (start >= n) return [];
    const end = limit < 0 ? n : Math.min(n, start + limit);
    const seen = new Map<string, number>();
    const out: Array<{ key: string; data: Data }> = [];
    for (let i = 0; i < n; i++) {
      const ch = children[i];
      let key: string;
      if (ch._name) {
        const ov = seen.get(ch._name) ?? 0;
        seen.set(ch._name, ov + 1);
        key = ov === 0 ? ch._name : `${ch._name}#${ov}`;
      } else {
        key = `#${i}`;
      }
      if (i >= start && i < end) out.push({ key, data: ch });
    }
    return out;
  }

  childNames(): string[] {
    const children = this._children;
    if (!children || children.length === 0) return [];
    const seen = new Set<string>();
    const out: string[] = [];
    for (const ch of children) {
      if (ch._name && !seen.has(ch._name)) {
        seen.add(ch._name);
        out.push(ch._name);
      }
    }
    return out;
  }

  childrenNames(): string[] {
    return this.childNames();
  }

  ls(offset: number = 0, limit: number = -1): string[] {
    return this.childEntries(offset, limit).map((e) => e.key);
  }

  keys(offset: number = 0, limit: number = -1): string[] {
    return this.ls(offset, limit);
  }

  has(key: string): boolean {
    return this.findKey(key) !== null;
  }

  first(): Data | null {
    return this._children && this._children.length > 0 ? this._children[0] : null;
  }

  last(): Data | null {
    return this._children && this._children.length > 0
      ? this._children[this._children.length - 1]
      : null;
  }

  sibling(offset: number): Data | null {
    const p = this._parent;
    if (!p || !p._children) return null;
    const idx = p._children.indexOf(this);
    if (idx < 0) return null;
    const target = idx + offset;
    return target >= 0 && target < p._children.length ? p._children[target] : null;
  }

  prev(): Data | null {
    return this.sibling(-1);
  }

  next(): Data | null {
    return this.sibling(1);
  }

  [Symbol.iterator](): Iterator<Data> {
    return (this._children ?? EMPTY_ITER)[Symbol.iterator]();
  }

  // --- key & path lookup (zero-allocation inline fast path) ---

  findKey(key: string, keySep: string = KEY_SEP): Data | null {
    const children = this._children;
    if (!children || children.length === 0) return null;
    if (key.indexOf(keySep) === -1) {
      const map = this._indexDirty ? this._ensureIndex() : this._nameIndex;
      if (!map) return null;
      const slot = map.get(key);
      if (slot === undefined) return null;
      return typeof slot === "number" ? children[slot] : children[slot[0]];
    }
    const [name, idx] = parseKey(key, keySep);
    return !name ? this.child(idx) : this.child(name, idx);
  }

  atKey(keyOrIndex: number | string, overlap: number = 0, keySep: string = KEY_SEP): Data {
    if (typeof keyOrIndex === "number") {
      const len = this._children ? this._children.length : 0;
      const idx = keyOrIndex < 0 ? Math.max(0, len + keyOrIndex) : keyOrIndex;
      while ((this._children ? this._children.length : 0) <= idx) this.append("");
      return this._children![idx];
    }
    if (overlap === 0 && keyOrIndex.indexOf(keySep) === -1) {
      const children = this._children;
      if (children && children.length > 0) {
        const map = this._indexDirty ? this._ensureIndex() : this._nameIndex;
        const slot = map?.get(keyOrIndex);
        if (slot !== undefined) {
          return typeof slot === "number" ? children[slot] : children[slot[0]];
        }
      }
      return this.append(keyOrIndex);
    }
    const [name, idx] =
      overlap !== 0 ? [keyOrIndex, overlap] : parseKey(keyOrIndex, keySep);
    if (!name) {
      const len = this._children ? this._children.length : 0;
      const targetIdx = idx < 0 ? Math.max(0, len + idx) : idx;
      while ((this._children ? this._children.length : 0) <= targetIdx) this.append("");
      return this._children![targetIdx];
    }
    const existing = this.child(name, idx);
    if (existing) return existing;
    const curCnt = this.count(name);
    let lastNode!: Data;
    for (let i = curCnt; i <= idx; i++) lastNode = this.append(name);
    return lastNode;
  }

  find(path: string, pathSep: string = PATH_SEP, keySep: string = KEY_SEP): Data | null {
    const len = path.length;
    if (len === 0) return this;
    let cur: Data = this;
    let start = 0;
    while (start < len) {
      let end = path.indexOf(pathSep, start);
      if (end === -1) end = len;
      if (end > start) {
        const seg = start === 0 && end === len ? path : path.slice(start, end);
        const children = cur._children;
        if (!children || children.length === 0) return null;
        if (seg.indexOf(keySep) === -1) {
          const map = cur._indexDirty ? cur._ensureIndex() : cur._nameIndex;
          if (!map) return null;
          const slot = map.get(seg);
          if (slot === undefined) return null;
          cur = typeof slot === "number" ? children[slot] : children[slot[0]];
        } else {
          const nxt = cur.findKey(seg, keySep);
          if (!nxt) return null;
          cur = nxt;
        }
      }
      start = end + 1;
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
    const len = pathOrIndex.length;
    if (len === 0) return this;
    let cur: Data = this;
    let start = 0;
    while (start < len) {
      let end = pathOrIndex.indexOf(pathSep, start);
      if (end === -1) end = len;
      if (end > start) {
        const seg = start === 0 && end === len ? pathOrIndex : pathOrIndex.slice(start, end);
        cur = cur.atKey(seg, 0, keySep);
      }
      start = end + 1;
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
      if (this._needsEmit(DATA_CHANGED)) {
        this._emitChange(DATA_CHANGED, "set", { value: this._value, oldValue });
      }
      return this;
    }
    this.at(a as string | number).set(b);
    return this;
  }

  update(value: unknown): boolean;
  update(path: string | number, value: unknown): boolean;
  update(a: unknown, b?: unknown): boolean {
    if (arguments.length === 1) {
      const next = a === undefined ? null : a;
      if (valuesEqual(this._value, next)) return false;
      const oldValue = this._value;
      this._value = next;
      if (this._needsEmit(DATA_CHANGED)) {
        this._emitChange(DATA_CHANGED, "set", { value: this._value, oldValue });
      }
      return true;
    }
    return this.at(a as string | number).update(b);
  }

  // --- child mutations ---

  insert(child: Data, index: number = -1): boolean {
    if (child === this || (child._children && child.isAncestorOf(this))) return false;
    if (child._parent) child._parent.take(child);
    let children = this._children;
    if (!children) {
      children = [];
      this._children = children;
    }
    const n = children.length;
    const pos = index < 0 ? (index === -1 ? n : Math.max(0, n + index + 1)) : Math.min(n, index);
    child._parent = this;
    const nm = child._name;

    if (pos === n) {
      children.push(child);
      if (nm) {
        if (!this._indexDirty) {
          let map = this._nameIndex;
          if (!map) {
            map = new Map<string, NameSlot>();
            this._nameIndex = map;
          }
          const slot = map.get(nm);
          if (slot === undefined) {
            map.set(nm, pos);
          } else {
            this._hasOverlap = true;
            if (typeof slot === "number") map.set(nm, [slot, pos]);
            else slot.push(pos);
          }
        } else {
          this._hasOverlap = true;
        }
      }
    } else {
      children.splice(pos, 0, child);
      this._indexDirty = true;
      if (nm) this._hasOverlap = true;
    }

    if (this._needsEmit(DATA_ADDED)) {
      let key: string;
      if (!nm) {
        key = `#${pos}`;
      } else if (pos === n && !this._indexDirty && this._nameIndex) {
        const slot = this._nameIndex.get(nm);
        key = slot === undefined || typeof slot === "number" ? nm : `${nm}#${slot.length - 1}`;
      } else {
        key = this.keyOf(child);
      }
      this._emitChange(DATA_ADDED, "add", { key, index: pos, overlap: 0, value: child });
    }
    return true;
  }

  append(name: string = "", overlap: number = 0): Data {
    if (overlap > 0) return this.atKey(name, overlap);
    const node = new Data(name);
    this.insert(node, -1);
    return node;
  }

  take(target: Data | number | string, overlap: number = 0): Data | null {
    const children = this._children;
    if (!children || children.length === 0) return null;
    const node = target instanceof Data ? target : this.child(target, overlap);
    if (!node || node._parent !== this) return null;
    const lastIdx = children.length - 1;
    const pos = children[lastIdx] === node ? lastIdx : this.indexOf(node);
    if (pos < 0) return null;
    const need = this._needsEmit(DATA_REMOVED);
    const nm = node._name;
    let key = "";
    if (need) {
      if (!nm) {
        key = `#${pos}`;
      } else if (!this._hasOverlap) {
        key = nm;
      } else if (!this._indexDirty && this._nameIndex) {
        const slot = this._nameIndex.get(nm);
        if (slot === undefined || typeof slot === "number") {
          key = nm;
        } else {
          const ov = slot.indexOf(pos);
          key = ov <= 0 ? nm : `${nm}#${ov}`;
        }
      } else {
        let total = 0;
        let rank = 0;
        for (let i = 0; i < children.length; i++) {
          if (children[i]._name === nm) {
            if (i === pos) rank = total;
            total++;
          }
        }
        key = total <= 1 || rank === 0 ? nm : `${nm}#${rank}`;
      }
    }
    if (pos === lastIdx) {
      children.pop();
      if (!this._indexDirty && this._nameIndex && nm) {
        const slot = this._nameIndex.get(nm);
        if (typeof slot === "number") {
          this._nameIndex.delete(nm);
        } else if (Array.isArray(slot)) {
          slot.pop();
          if (slot.length === 1) this._nameIndex.set(nm, slot[0]);
          else if (slot.length === 0) this._nameIndex.delete(nm);
        }
      }
    } else {
      children.splice(pos, 1);
      this._indexDirty = true;
    }
    node._parent = null;
    if (children.length === 0) {
      this._children = null;
      this._nameIndex = null;
      this._indexDirty = false;
      this._hasOverlap = false;
    }
    if (need) {
      this._emitChange(DATA_REMOVED, "remove", { key, index: pos, overlap: 0, oldValue: node });
    }
    return node;
  }

  remove(target: Data | number | string, overlap?: number): boolean {
    if (typeof target === "string" && overlap === undefined) {
      const matches = this.children(target);
      if (matches.length === 0) return false;
      for (let i = matches.length - 1; i >= 0; i--) this.take(matches[i]);
      return true;
    }
    return this.take(target, overlap ?? 0) !== null;
  }

  erase(path: string): boolean {
    const node = this.find(path);
    if (!node || !node._parent) return false;
    return node._parent.take(node) !== null;
  }

  rm(target: Data | number | string): boolean {
    if (typeof target === "string" && (target.includes(PATH_SEP) || target.includes(KEY_SEP))) {
      return this.erase(target);
    }
    return this.remove(target);
  }

  clear(): void {
    const children = this._children;
    if (!children || children.length === 0) return;
    const cnt = children.length;
    for (const ch of children) ch._parent = null;
    this._children = null;
    this._nameIndex = null;
    this._indexDirty = false;
    this._hasOverlap = false;
    if (this._needsEmit(DATA_REMOVED)) {
      this._emitChange(DATA_REMOVED, "clear", { key: "#0", index: 0, overlap: cnt - 1 });
    }
  }

  // --- copy / native conversion / asset import ---

  copy(other: Data, copyFlags: number = COPY_DEFAULT, depth: number = -1): this {
    const doInsert = (copyFlags & COPY_INSERT) !== 0;
    const doRemove = (copyFlags & COPY_REMOVE) !== 0;
    const doUpdate = (copyFlags & COPY_UPDATE) !== 0;
    const doReplace = (copyFlags & COPY_REPLACE) !== 0;

    if (depth !== 0) {
      const otherEntries = other.childEntries();
      if (doRemove && this._children && this._children.length > 0) {
        const otherKeys = new Set(otherEntries.map((e) => e.key));
        const toRemove = this.childEntries()
          .filter((e) => !otherKeys.has(e.key))
          .map((e) => e.data);
        if (toRemove.length === this._children.length) {
          this.clear();
        } else {
          for (let i = toRemove.length - 1; i >= 0; i--) this.take(toRemove[i]);
        }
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
    const children = this._children;
    if (depth === 0 || !children || children.length === 0) return this._value;
    const visible = autoIgnore ? children.filter((c) => !c._name.startsWith("_")) : children;
    if (visible.length === 0) return this._value;
    const nextDepth = depth < 0 ? -1 : depth - 1;
    // First child anonymous => pure list (matches C++ JsonS / VarS)
    if (visible[0]._name === "") {
      return visible.map((c) => c.toNative(nextDepth, autoIgnore));
    }
    const out: Record<string, unknown> = {};
    if (this._value !== null && this._value !== undefined) {
      out._value = this._value;
    }
    const seen = new Set<string>();
    const anonTail: unknown[] = [];
    for (let i = 0; i < visible.length; i++) {
      const c = visible[i];
      if (!c._name) {
        anonTail.push(c.toNative(nextDepth, autoIgnore));
      } else if (!seen.has(c._name)) {
        seen.add(c._name);
        out[c._name] = c.toNative(nextDepth, autoIgnore);
      }
    }
    if (anonTail.length > 0) {
      out[""] = anonTail;
    }
    return out;
  }

  fromNative(val: unknown, copyFlags: number = COPY_DEFAULT): this {
    return this.copy(nativeToData(this._name, val), copyFlags);
  }

  toWireTree(depth: number = -1, autoIgnore: boolean = false): WireNode {
    const children = this._children;
    if (depth !== 0 && children && children.length > 0) {
      const nextDepth = depth < 0 ? -1 : depth - 1;
      const ch: WireNode[] = [];
      for (const c of children) {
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
      if (wire.length > 2 && Array.isArray(wire[2]) && wire[2].length > 0) {
        const chArr: Data[] = new Array(wire[2].length);
        for (let i = 0; i < wire[2].length; i++) {
          const child = Data.fromWireTree(wire[2][i]);
          child._parent = node;
          chArr[i] = child;
        }
        node._children = chArr;
        node._indexDirty = true;
        node._hasOverlap = true;
      }
      return node;
    }
    const node = new Data(wire.n ?? "", wire.v === undefined ? null : wire.v);
    if (wire.c && wire.c.length > 0) {
      const chArr: Data[] = new Array(wire.c.length);
      for (let i = 0; i < wire.c.length; i++) {
        const child = Data.fromWireTree(wire.c[i]);
        child._parent = node;
        chArr[i] = child;
      }
      node._children = chArr;
      node._indexDirty = true;
      node._hasOverlap = true;
    }
    return node;
  }

  dump(depth: number = -1, indent: number = 2): string {
    const lines: string[] = [];
    const walk = (node: Data, level: number, label: string): void => {
      const pad = " ".repeat(level * indent);
      const valStr = node._value === null ? "" : ` = ${JSON.stringify(node._value)}`;
      lines.push(`${pad}${label}${valStr}`);
      if (depth >= 0 && level >= depth) return;
      for (const { key, data } of node.childEntries()) walk(data, level + 1, key);
    };
    const rootLabel = this._parent ? this._parent.keyOf(this) : this._name || "/";
    walk(this, 0, rootLabel);
    return lines.join("\n");
  }

  // --- REPL convenience aliases ---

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
    if (this._children) for (const ch of this._children) ch.watchAll(on);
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
    if (this._children) for (const ch of this._children) ch.silentAll(on);
    return this;
  }

  on(signal: number, fn: Listener): Unsub {
    let map = this._listeners;
    if (!map) {
      map = new Map<number, Listener[]>();
      this._listeners = map;
    }
    let list = map.get(signal);
    if (!list) {
      list = [];
      map.set(signal, list);
    }
    list.push(fn);
    return () => {
      const curMap = this._listeners;
      if (!curMap) return;
      const cur = curMap.get(signal);
      if (!cur) return;
      const idx = cur.indexOf(fn);
      if (idx >= 0) {
        cur.splice(idx, 1);
        if (cur.length === 0) {
          curMap.delete(signal);
          if (curMap.size === 0) this._listeners = null;
        }
      }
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

  private _needsEmit(signal: number): boolean {
    if (this._silent) return false;
    if (this._listeners !== null && this._listeners.has(signal)) return true;
    let cur: Data | null = this;
    while (cur !== null) {
      if (cur._silent) return false;
      if (cur._watching && cur._listeners !== null && cur._listeners.has(DATA_ACTIVATED)) {
        return true;
      }
      cur = cur._parent;
    }
    return false;
  }

  activate(signal: number, source?: Data, event?: DataEvent): void {
    const src = source ?? this;
    let ev = event;
    let cur: Data | null = this;
    while (cur !== null) {
      if (cur._silent) break;
      if (cur._watching && cur._listeners !== null && cur._listeners.has(DATA_ACTIVATED)) {
        if (!ev) {
          ev = {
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
        }
        cur._dispatch(DATA_ACTIVATED, ev);
      }
      cur = cur._parent;
    }
  }

  private _dispatch(signal: number, ev: DataEvent): void {
    if (this._listeners === null) return;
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
    for (const item of obj) node.insert(nativeToData("", item));
  } else if (obj !== null && typeof obj === "object" && !(obj instanceof Uint8Array)) {
    for (const [k, v] of Object.entries(obj as Record<string, unknown>)) {
      if (k === "_value") {
        node.set(v === undefined ? null : v);
      } else if (k === "") {
        if (Array.isArray(v)) {
          for (const elem of v) node.insert(nativeToData("", elem));
        }
      } else {
        node.insert(nativeToData(k, v));
      }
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
