/**
 * Pure TypeScript VE Data layer — reactive ordered tree with signal bubbling.
 *
 * Optimized for V8/SpiderMonkey hot paths and low leaf memory:
 *  - All internal fields/methods use native ES2022 `#private` slots (zero runtime prototype leakage).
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

/** @internal */
export function _currentBatchDepth(): number {
  return batchDepth;
}

/** @internal */
export function _addBatchFlushHook(fn: () => void): Unsub {
  batchFlushHooks.push(fn);
  return () => {
    const idx = batchFlushHooks.indexOf(fn);
    if (idx >= 0) batchFlushHooks.splice(idx, 1);
  };
}

// --- Data class ---

export class Data {
  readonly #name: string;
  #value: unknown;
  #parent: Data | null = null;
  #children: Data[] | null = null;
  #nameIndex: Map<string, NameSlot> | null = null;
  #indexDirty = false;
  #hasOverlap = false;
  #watching = false;
  #silent = false;
  #listeners: Map<number, Listener[]> | null = null;

  constructor(name: string = "", value: unknown = null) {
    this.#name = name;
    this.#value = value === undefined ? null : value;
  }

  // --- identity & navigation ---

  name(): string {
    return this.#name;
  }

  parent(level: number = 1): Data | null {
    let cur: Data | null = this;
    for (let i = 0; i < level; i++) {
      if (!cur) return null;
      cur = cur.#parent;
    }
    return cur;
  }

  isAncestorOf(other: Data | null): boolean {
    let cur = other ? other.#parent : null;
    while (cur) {
      if (cur === this) return true;
      cur = cur.#parent;
    }
    return false;
  }

  path(ancestor: Data | null = null, pathSep: string = PATH_SEP): string {
    const parts: string[] = [];
    let cur: Data | null = this;
    while (cur && cur !== ancestor && cur.#parent) {
      parts.push(cur.#parent.keyOf(cur));
      cur = cur.#parent;
    }
    parts.reverse();
    return parts.join(pathSep);
  }

  #ensureIndex(): Map<string, NameSlot> | null {
    const children = this.#children;
    if (!children || children.length === 0) {
      this.#nameIndex = null;
      this.#indexDirty = false;
      this.#hasOverlap = false;
      return null;
    }
    if (!this.#indexDirty && this.#nameIndex !== null) return this.#nameIndex;
    const map = this.#nameIndex ?? new Map<string, NameSlot>();
    map.clear();
    let hasOverlap = false;
    for (let i = 0; i < children.length; i++) {
      const n = children[i].#name;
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
    this.#nameIndex = map;
    this.#indexDirty = false;
    this.#hasOverlap = hasOverlap;
    return map;
  }

  indexOf(child: Data): number {
    const children = this.#children;
    if (!children || child.#parent !== this) return -1;
    const nm = child.#name;
    if (nm && !this.#indexDirty && this.#nameIndex) {
      const slot = this.#nameIndex.get(nm);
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
    const children = this.#children;
    if (!children || child.#parent !== this) return "";
    const nm = child.#name;
    if (!nm) {
      const pos = children.indexOf(child);
      return pos < 0 ? "" : toKey("", pos, keySep);
    }
    if (!this.#hasOverlap) return nm;
    const map = this.#ensureIndex();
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
    const children = this.#children;
    if (!children || children.length === 0) return 0;
    if (name === undefined) return children.length;
    if (name === "") {
      let c = 0;
      for (const ch of children) if (ch.#name === "") c++;
      return c;
    }
    const map = this.#ensureIndex();
    const slot = map?.get(name);
    if (slot === undefined) return 0;
    return typeof slot === "number" ? 1 : slot.length;
  }

  size(): number {
    return this.#children ? this.#children.length : 0;
  }

  empty(): boolean {
    return !this.#children || this.#children.length === 0;
  }

  child(keyOrIndex: number | string, overlap: number = 0): Data | null {
    const children = this.#children;
    if (!children || children.length === 0) return null;
    if (typeof keyOrIndex === "number") {
      const idx = keyOrIndex < 0 ? keyOrIndex + children.length : keyOrIndex;
      return idx >= 0 && idx < children.length ? children[idx] : null;
    }
    if (keyOrIndex === "") return this.child(overlap);
    const map = this.#ensureIndex();
    const slot = map?.get(keyOrIndex);
    if (slot === undefined) return null;
    if (typeof slot === "number") {
      return overlap === 0 || overlap === -1 ? children[slot] : null;
    }
    const ov = overlap < 0 ? overlap + slot.length : overlap;
    return ov >= 0 && ov < slot.length ? children[slot[ov]] : null;
  }

  children(nameOrOffset: string | number = 0, limit: number = -1): Data[] {
    const children = this.#children;
    if (!children || children.length === 0) return [];
    if (typeof nameOrOffset === "string") {
      if (nameOrOffset === "") return children.filter((c) => c.#name === "");
      const map = this.#ensureIndex();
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
    const children = this.#children;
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
      if (ch.#name) {
        const ov = seen.get(ch.#name) ?? 0;
        seen.set(ch.#name, ov + 1);
        key = ov === 0 ? ch.#name : `${ch.#name}#${ov}`;
      } else {
        key = `#${i}`;
      }
      if (i >= start && i < end) out.push({ key, data: ch });
    }
    return out;
  }

  childNames(): string[] {
    const children = this.#children;
    if (!children || children.length === 0) return [];
    const seen = new Set<string>();
    const out: string[] = [];
    for (const ch of children) {
      if (ch.#name && !seen.has(ch.#name)) {
        seen.add(ch.#name);
        out.push(ch.#name);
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
    return this.#children && this.#children.length > 0 ? this.#children[0] : null;
  }

  last(): Data | null {
    return this.#children && this.#children.length > 0
      ? this.#children[this.#children.length - 1]
      : null;
  }

  sibling(offset: number): Data | null {
    const p = this.#parent;
    if (!p || !p.#children) return null;
    const idx = p.#children.indexOf(this);
    if (idx < 0) return null;
    const target = idx + offset;
    return target >= 0 && target < p.#children.length ? p.#children[target] : null;
  }

  prev(): Data | null {
    return this.sibling(-1);
  }

  next(): Data | null {
    return this.sibling(1);
  }

  [Symbol.iterator](): Iterator<Data> {
    return (this.#children ?? EMPTY_ITER)[Symbol.iterator]();
  }

  // --- key & path lookup (zero-allocation inline fast path) ---

  findKey(key: string, keySep: string = KEY_SEP): Data | null {
    const children = this.#children;
    if (!children || children.length === 0) return null;
    if (key.indexOf(keySep) === -1) {
      const map = this.#indexDirty ? this.#ensureIndex() : this.#nameIndex;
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
      const len = this.#children ? this.#children.length : 0;
      const idx = keyOrIndex < 0 ? Math.max(0, len + keyOrIndex) : keyOrIndex;
      while ((this.#children ? this.#children.length : 0) <= idx) this.append("");
      return this.#children![idx];
    }
    if (overlap === 0 && keyOrIndex.indexOf(keySep) === -1) {
      const children = this.#children;
      if (children && children.length > 0) {
        const map = this.#indexDirty ? this.#ensureIndex() : this.#nameIndex;
        const slot = map?.get(keyOrIndex);
        if (slot !== undefined) {
          return typeof slot === "number" ? children[slot] : children[slot[0]];
        }
      }
      return this.append(keyOrIndex);
    }
    const [name, idx] = overlap !== 0 ? [keyOrIndex, overlap] : parseKey(keyOrIndex, keySep);
    if (!name) {
      const len = this.#children ? this.#children.length : 0;
      const targetIdx = idx < 0 ? Math.max(0, len + idx) : idx;
      while ((this.#children ? this.#children.length : 0) <= targetIdx) this.append("");
      return this.#children![targetIdx];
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
        const children = cur.#children;
        if (!children || children.length === 0) return null;
        if (seg.indexOf(keySep) === -1) {
          const map = cur.#indexDirty ? cur.#ensureIndex() : cur.#nameIndex;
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

  atPath(path: string, pathSep: string = PATH_SEP, keySep: string = KEY_SEP): Data {
    return this.at(path, 0, pathSep, keySep);
  }

  reserve(_childCount?: number, _uniqueNameCount?: number): this {
    return this;
  }

  // --- value get / set / update ---

  get<T = unknown>(pathOrIndex?: string | number, overlap: number = 0): T {
    if (pathOrIndex === undefined) return this.#value as T;
    let ch: Data | null;
    if (typeof pathOrIndex === "number") ch = this.child(pathOrIndex);
    else if (overlap !== 0) ch = this.child(pathOrIndex, overlap);
    else ch = this.find(pathOrIndex);
    return (ch ? ch.#value : null) as T;
  }

  set(value: unknown): this;
  set(path: string | number, value: unknown): this;
  set(a: unknown, b?: unknown): this {
    if (arguments.length === 1) {
      const oldValue = this.#value;
      this.#value = a === undefined ? null : a;
      if (this.#needsEmit(DATA_CHANGED)) {
        this.#emitChange(DATA_CHANGED, "set", { value: this.#value, oldValue });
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
      if (valuesEqual(this.#value, next)) return false;
      const oldValue = this.#value;
      this.#value = next;
      if (this.#needsEmit(DATA_CHANGED)) {
        this.#emitChange(DATA_CHANGED, "set", { value: this.#value, oldValue });
      }
      return true;
    }
    return this.at(a as string | number).update(b);
  }

  // --- child mutations ---

  insert(child: Data, index: number = -1): boolean {
    if (child === this || (child.#children && child.isAncestorOf(this))) return false;
    if (child.#parent) child.#parent.take(child);
    let children = this.#children;
    if (!children) {
      children = [];
      this.#children = children;
    }
    const n = children.length;
    const pos = index < 0 ? (index === -1 ? n : Math.max(0, n + index + 1)) : Math.min(n, index);
    child.#parent = this;
    const nm = child.#name;

    if (pos === n) {
      children.push(child);
      if (nm) {
        if (!this.#indexDirty) {
          let map = this.#nameIndex;
          if (!map) {
            map = new Map<string, NameSlot>();
            this.#nameIndex = map;
          }
          const slot = map.get(nm);
          if (slot === undefined) {
            map.set(nm, pos);
          } else {
            this.#hasOverlap = true;
            if (typeof slot === "number") map.set(nm, [slot, pos]);
            else slot.push(pos);
          }
        } else {
          this.#hasOverlap = true;
        }
      }
    } else {
      children.splice(pos, 0, child);
      this.#indexDirty = true;
      if (nm) this.#hasOverlap = true;
    }

    if (this.#needsEmit(DATA_ADDED)) {
      let key: string;
      if (!nm) {
        key = `#${pos}`;
      } else if (pos === n && !this.#indexDirty && this.#nameIndex) {
        const slot = this.#nameIndex.get(nm);
        key = slot === undefined || typeof slot === "number" ? nm : `${nm}#${slot.length - 1}`;
      } else {
        key = this.keyOf(child);
      }
      this.#emitChange(DATA_ADDED, "add", { key, index: pos, overlap: 0, value: child });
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
    const children = this.#children;
    if (!children || children.length === 0) return null;
    const node = target instanceof Data ? target : this.child(target, overlap);
    if (!node || node.#parent !== this) return null;
    const lastIdx = children.length - 1;
    const pos = children[lastIdx] === node ? lastIdx : this.indexOf(node);
    if (pos < 0) return null;
    const need = this.#needsEmit(DATA_REMOVED);
    const nm = node.#name;
    let key = "";
    if (need) {
      if (!nm) {
        key = `#${pos}`;
      } else if (!this.#hasOverlap) {
        key = nm;
      } else if (!this.#indexDirty && this.#nameIndex) {
        const slot = this.#nameIndex.get(nm);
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
          if (children[i].#name === nm) {
            if (i === pos) rank = total;
            total++;
          }
        }
        key = total <= 1 || rank === 0 ? nm : `${nm}#${rank}`;
      }
    }
    if (pos === lastIdx) {
      children.pop();
      if (!this.#indexDirty && this.#nameIndex && nm) {
        const slot = this.#nameIndex.get(nm);
        if (typeof slot === "number") {
          this.#nameIndex.delete(nm);
        } else if (Array.isArray(slot)) {
          slot.pop();
          if (slot.length === 1) this.#nameIndex.set(nm, slot[0]);
          else if (slot.length === 0) this.#nameIndex.delete(nm);
        }
      }
    } else {
      children.splice(pos, 1);
      this.#indexDirty = true;
    }
    node.#parent = null;
    if (children.length === 0) {
      this.#children = null;
      this.#nameIndex = null;
      this.#indexDirty = false;
      this.#hasOverlap = false;
    }
    if (need) {
      this.#emitChange(DATA_REMOVED, "remove", { key, index: pos, overlap: 0, oldValue: node });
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
    if (!node || !node.#parent) return false;
    return node.#parent.take(node) !== null;
  }

  rm(target: Data | number | string): boolean {
    if (typeof target === "string" && (target.includes(PATH_SEP) || target.includes(KEY_SEP))) {
      return this.erase(target);
    }
    return this.remove(target);
  }

  clear(): void {
    const children = this.#children;
    if (!children || children.length === 0) return;
    const cnt = children.length;
    for (const ch of children) ch.#parent = null;
    this.#children = null;
    this.#nameIndex = null;
    this.#indexDirty = false;
    this.#hasOverlap = false;
    if (this.#needsEmit(DATA_REMOVED)) {
      this.#emitChange(DATA_REMOVED, "clear", { key: "#0", index: 0, overlap: cnt - 1 });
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
      if (doRemove && this.#children && this.#children.length > 0) {
        const otherKeys = new Set(otherEntries.map((e) => e.key));
        const toRemove = this.childEntries()
          .filter((e) => !otherKeys.has(e.key))
          .map((e) => e.data);
        if (toRemove.length === this.#children.length) {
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
          dstChild = this.append(srcChild.#name);
        }
        dstChild.copy(srcChild, copyFlags, nextDepth);
      }
    }

    if (doReplace || this.#value === null) {
      if (doUpdate) this.update(other.#value);
      else this.set(other.#value);
    }
    return this;
  }

  fromAsset(src: Asset, copyFlags: number = COPY_DEFAULT, depth: number = -1): this {
    return this.copy(src.toData(depth), copyFlags, depth);
  }

  toNative(depth: number = -1, autoIgnore: boolean = true): unknown {
    const children = this.#children;
    if (depth === 0 || !children || children.length === 0) return this.#value;
    const visible = autoIgnore ? children.filter((c) => !c.#name.startsWith("_")) : children;
    if (visible.length === 0) return this.#value;
    const nextDepth = depth < 0 ? -1 : depth - 1;
    // First child anonymous => pure list (matches C++ JsonS / VarS)
    if (visible[0].#name === "") {
      return visible.map((c) => c.toNative(nextDepth, autoIgnore));
    }
    const out: Record<string, unknown> = {};
    if (this.#value !== null && this.#value !== undefined) {
      out._value = this.#value;
    }
    const seen = new Set<string>();
    const anonTail: unknown[] = [];
    for (let i = 0; i < visible.length; i++) {
      const c = visible[i];
      if (!c.#name) {
        anonTail.push(c.toNative(nextDepth, autoIgnore));
      } else if (!seen.has(c.#name)) {
        seen.add(c.#name);
        out[c.#name] = c.toNative(nextDepth, autoIgnore);
      }
    }
    if (anonTail.length > 0) {
      out[""] = anonTail;
    }
    return out;
  }

  fromNative(val: unknown, copyFlags: number = COPY_DEFAULT): this {
    return this.copy(nativeToData(this.#name, val), copyFlags);
  }

  dump(depth: number = -1, indent: number = 2): string {
    const lines: string[] = [];
    const walk = (node: Data, level: number, label: string): void => {
      const pad = " ".repeat(level * indent);
      const valStr = node.#value === null ? "" : ` = ${JSON.stringify(node.#value)}`;
      lines.push(`${pad}${label}${valStr}`);
      if (depth >= 0 && level >= depth) return;
      for (const { key, data } of node.childEntries()) walk(data, level + 1, key);
    };
    const rootLabel = this.#parent ? this.#parent.keyOf(this) : this.#name || "/";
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
    return this.#watching;
  }

  watch(on: boolean = true): this {
    this.#watching = on;
    return this;
  }

  watchAll(on: boolean = true): this {
    this.#watching = on;
    if (this.#children) for (const ch of this.#children) ch.watchAll(on);
    return this;
  }

  isSilent(): boolean {
    return this.#silent;
  }

  silent(on: boolean = true): this {
    this.#silent = on;
    return this;
  }

  silentAll(on: boolean = true): this {
    this.#silent = on;
    if (this.#children) for (const ch of this.#children) ch.silentAll(on);
    return this;
  }

  on(signal: number, fn: Listener): Unsub {
    let map = this.#listeners;
    if (!map) {
      map = new Map<number, Listener[]>();
      this.#listeners = map;
    }
    let list = map.get(signal);
    if (!list) {
      list = [];
      map.set(signal, list);
    }
    list.push(fn);
    return () => {
      const curMap = this.#listeners;
      if (!curMap) return;
      const cur = curMap.get(signal);
      if (!cur) return;
      const idx = cur.indexOf(fn);
      if (idx >= 0) {
        cur.splice(idx, 1);
        if (cur.length === 0) {
          curMap.delete(signal);
          if (curMap.size === 0) this.#listeners = null;
        }
      }
    };
  }

  connect(signal: number, fn: Listener): Unsub {
    return this.on(signal, fn);
  }

  /**
   * Wait for or subscribe to a single occurrence of a signal (defaults to `DATA_CHANGED`).
   * - `await node.once()` / `await node.once(DATA_ADDED)` -> returns `Promise<DataEvent>`
   * - `node.once(fn)` / `node.once(DATA_ADDED, fn)` -> registers one-shot listener & returns `Unsub`
   */
  once(signal?: number): Promise<DataEvent>;
  once(fn: Listener): Unsub;
  once(signal: number, fn: Listener): Unsub;
  once(signalOrFn: number | Listener = DATA_CHANGED, fn?: Listener): Promise<DataEvent> | Unsub {
    if (typeof signalOrFn === "function") {
      const unsub = this.on(DATA_CHANGED, (ev) => {
        unsub();
        signalOrFn(ev);
      });
      return unsub;
    }
    if (typeof fn === "function") {
      const unsub = this.on(signalOrFn, (ev) => {
        unsub();
        fn(ev);
      });
      return unsub;
    }
    return new Promise<DataEvent>((resolve) => {
      const unsub = this.on(signalOrFn, (ev) => {
        unsub();
        resolve(ev);
      });
    });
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

  #needsEmit(signal: number): boolean {
    if (this.#silent) return false;
    if (this.#listeners !== null && this.#listeners.has(signal)) return true;
    let cur: Data | null = this;
    while (cur !== null) {
      if (cur.#silent) return false;
      if (cur.#watching && cur.#listeners !== null && cur.#listeners.has(DATA_ACTIVATED)) {
        return true;
      }
      cur = cur.#parent;
    }
    return false;
  }

  activate(signal: number, source?: Data, event?: DataEvent): void {
    const src = source ?? this;
    let ev = event;
    let cur: Data | null = this;
    while (cur !== null) {
      if (cur.#silent) break;
      if (cur.#watching && cur.#listeners !== null && cur.#listeners.has(DATA_ACTIVATED)) {
        if (!ev) {
          ev = {
            signal,
            source: src,
            target: this,
            path: src.path(),
            op: "activate",
            value: src.#value,
            key: "",
            index: -1,
            overlap: 0,
            origin: currentOriginValue,
          };
        }
        cur.#dispatch(DATA_ACTIVATED, ev);
      }
      cur = cur.#parent;
    }
  }

  #dispatch(signal: number, ev: DataEvent): void {
    if (this.#listeners === null) return;
    const list = this.#listeners.get(signal);
    if (!list || list.length === 0) return;
    for (const fn of [...list]) fn(ev);
  }

  #emitChange(
    signal: number,
    op: string,
    extra: Partial<Pick<DataEvent, "value" | "oldValue" | "key" | "index" | "overlap">>
  ): void {
    if (this.#silent) return;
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
    this.#dispatch(signal, ev);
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
