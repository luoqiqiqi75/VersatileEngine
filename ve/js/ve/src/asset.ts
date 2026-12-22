/**
 * Pure TypeScript VE Asset layer — immutable read-only tree shards & mount table.
 *
 * Mirrors C++ ve::Asset BIN_HASH_THRESHOLD = 12 and unified VEBN v1 binary format:
 *   - Leaves (0 children): zero array, zero Map.
 *   - Small nodes (1..12 children): pure { name, value, children[] } with zero Map (linear scan).
 *   - Large nodes (> 12 children): Map<string, Asset | Asset[]> direct pointer lookup
 *     (avoids V8 string internalization overhead on sliced path segments).
 */

import { BIN_HASH_THRESHOLD, decodeBinRecords, encodeBinTree } from "./bin-format.js";
import { Data, KEY_SEP, PATH_SEP, parseKey, splitPath, toKey, type Unsub } from "./data.js";

export interface AssetExportOptions {
  compress?: boolean;
  checksum?: boolean;
}

type AssetNameSlot = Asset | Asset[];
const EMPTY_ASSETS: readonly Asset[] = Object.freeze([]);
const ASSET_HASH_THRESHOLD = BIN_HASH_THRESHOLD;

export class Asset {
  private readonly _name: string;
  private readonly _value: unknown;
  private _parent: Asset | null = null;
  private readonly _children: readonly Asset[];
  private readonly _mountNames: readonly string[] | null = null;
  private readonly _named: Map<string, AssetNameSlot> | null;
  private readonly _hasOverlap: boolean;

  constructor(
    name: string,
    value: unknown,
    children: Asset[],
    mountNames: readonly string[] | null = null,
    adoptFlags: readonly boolean[] | null = null,
  ) {
    this._name = name;
    this._value = value === undefined ? null : value;
    this._mountNames = mountNames;
    const len = children.length;
    if (len === 0) {
      this._children = EMPTY_ASSETS;
      this._named = null;
      this._hasOverlap = false;
      return;
    }
    const frozen = Object.freeze([...children]);
    this._children = frozen;
    if (len <= ASSET_HASH_THRESHOLD) {
      for (let i = 0; i < len; i++) {
        if (!adoptFlags || adoptFlags[i]) frozen[i]._parent = this;
      }
      this._named = null;
      this._hasOverlap = false;
      return;
    }
    const map = new Map<string, AssetNameSlot>();
    let hasOverlap = false;
    for (let i = 0; i < len; i++) {
      const ch = frozen[i];
      if (!adoptFlags || adoptFlags[i]) ch._parent = this;
      const nm = mountNames ? mountNames[i] : ch._name;
      if (nm) {
        const existing = map.get(nm);
        if (existing === undefined) {
          map.set(nm, ch);
        } else {
          hasOverlap = true;
          if (Array.isArray(existing)) existing.push(ch);
          else map.set(nm, [existing, ch]);
        }
      }
    }
    this._named = map.size > 0 ? map : null;
    this._hasOverlap = hasOverlap;
  }

  /** @internal Build a virtual mount-prefix directory without mutating mounted shard parents. */
  static _virtualDir(
    name: string,
    entries: Array<{ seg: string; target: Asset; isVirtual: boolean }>,
  ): Asset {
    const children = entries.map((e) => e.target);
    const mountNames = Object.freeze(entries.map((e) => e.seg));
    const adoptFlags = entries.map((e) => e.isVirtual);
    return new Asset(name, null, children, mountNames, adoptFlags);
  }

  // --- factories ---

  static fromData(root: Data, autoIgnore: boolean = false): Asset {
    const build = (node: Data): Asset => {
      const ch: Asset[] = [];
      for (const c of node) {
        if (autoIgnore && c.name().startsWith("_")) continue;
        ch.push(build(c));
      }
      return new Asset(node.name(), node.get(), ch);
    };
    return build(root);
  }

  static fromNative(obj: unknown, name: string = ""): Asset {
    const tmp = new Data(name);
    tmp.fromNative(obj);
    return Asset.fromData(tmp);
  }

  static fromBytes(raw: Uint8Array | ArrayBuffer): Asset {
    const records = decodeBinRecords(raw);
    if (records.length === 0) return new Asset("", null, []);
    // Bottom-up construction from BFS table (zero recursion)
    const built = new Array<Asset>(records.length);
    for (let idx = records.length - 1; idx >= 0; idx--) {
      const rec = records[idx];
      const ch: Asset[] = new Array(rec.childCount);
      for (let i = 0; i < rec.childCount; i++) {
        ch[i] = built[rec.childStart + i];
      }
      built[idx] = new Asset(rec.name, rec.value, ch);
    }
    return built[0];
  }

  static async fetch(url: string): Promise<Asset> {
    const resp = await globalThis.fetch(url);
    if (!resp.ok) throw new Error(`Failed to fetch asset (${resp.status}): ${url}`);
    const buf = new Uint8Array(await resp.arrayBuffer());
    return Asset.fromBytes(buf);
  }

  toBytes(opts: AssetExportOptions | boolean = {}): Uint8Array {
    const compress = typeof opts === "boolean" ? opts : (opts.compress ?? false);
    const checksum = typeof opts === "boolean" ? false : (opts.checksum ?? false);
    return encodeBinTree<Asset>(
      this,
      (n) => n._name,
      (n) => n._value,
      (n) => n._children,
      { autoIgnore: false, compress, checksum }
    );
  }

  toData(depth: number = -1): Data {
    const build = (node: Asset, overrideName: string | null, curDepth: number): Data => {
      const d = new Data(overrideName ?? node._name, node._value);
      if (curDepth !== 0 && node._children.length > 0) {
        const next = curDepth < 0 ? -1 : curDepth - 1;
        const mnames = node._mountNames;
        for (let i = 0; i < node._children.length; i++) {
          d.insert(build(node._children[i], mnames ? mnames[i] : null, next));
        }
      }
      return d;
    };
    return build(this, null, depth);
  }

  // --- read-only navigation & value access ---

  name(): string {
    return this._name;
  }

  parent(level: number = 1): Asset | null {
    let cur: Asset | null = this;
    for (let i = 0; i < level; i++) {
      if (!cur) return null;
      cur = cur._parent;
    }
    return cur;
  }

  path(ancestor: Asset | null = null, pathSep: string = PATH_SEP): string {
    const parts: string[] = [];
    let cur: Asset | null = this;
    while (cur && cur !== ancestor && cur._parent) {
      parts.push(cur._parent.keyOf(cur));
      cur = cur._parent;
    }
    parts.reverse();
    return parts.join(pathSep);
  }

  indexOf(child: Asset): number {
    return this._children.indexOf(child);
  }

  keyOf(child: Asset, keySep: string = KEY_SEP): string {
    const children = this._children;
    const pos = children.indexOf(child);
    if (pos < 0) return "";
    const mnames = this._mountNames;
    const nm = mnames ? mnames[pos] : child._name;
    if (!nm) return toKey("", pos, keySep);
    const named = this._named;
    if (named !== null) {
      const slot = named.get(nm);
      if (slot === undefined || !Array.isArray(slot)) return nm;
      const ov = slot.indexOf(child);
      return toKey(nm, ov < 0 ? 0 : ov, keySep);
    }
    let total = 0;
    let rank = 0;
    for (let i = 0; i < children.length; i++) {
      if ((mnames ? mnames[i] : children[i]._name) === nm) {
        if (i === pos) rank = total;
        total++;
      }
    }
    return total <= 1 ? nm : toKey(nm, rank, keySep);
  }

  count(name?: string): number {
    const children = this._children;
    if (name === undefined) return children.length;
    const mnames = this._mountNames;
    if (name === "" || this._named === null) {
      let c = 0;
      for (let i = 0; i < children.length; i++) {
        if ((mnames ? mnames[i] : children[i]._name) === name) c++;
      }
      return c;
    }
    const slot = this._named.get(name);
    if (slot === undefined) return 0;
    return Array.isArray(slot) ? slot.length : 1;
  }

  size(): number {
    return this._children.length;
  }

  empty(): boolean {
    return this._children.length === 0;
  }

  child(keyOrIndex: number | string, overlap: number = 0): Asset | null {
    if (typeof keyOrIndex === "string") {
      if (keyOrIndex.length === 0) return this.child(overlap);
      const named = this._named;
      if (named !== null) {
        const slot = named.get(keyOrIndex);
        if (slot === undefined) return null;
        if (!this._hasOverlap || !Array.isArray(slot)) {
          return overlap === 0 || overlap === -1 ? (slot as Asset) : null;
        }
        const ov = overlap < 0 ? overlap + slot.length : overlap;
        return ov >= 0 && ov < slot.length ? slot[ov] : null;
      }
      const children = this._children;
      const len = children.length;
      if (len === 0) return null;
      const mnames = this._mountNames;
      if (overlap === 0) {
        for (let i = 0; i < len; i++) {
          if ((mnames ? mnames[i] : children[i]._name) === keyOrIndex) return children[i];
        }
        return null;
      }
      if (overlap > 0) {
        let seen = 0;
        for (let i = 0; i < len; i++) {
          if ((mnames ? mnames[i] : children[i]._name) === keyOrIndex) {
            if (seen === overlap) return children[i];
            seen++;
          }
        }
        return null;
      }
      let target = -1 - overlap;
      for (let i = len - 1; i >= 0; i--) {
        if ((mnames ? mnames[i] : children[i]._name) === keyOrIndex) {
          if (target === 0) return children[i];
          target--;
        }
      }
      return null;
    }
    const children = this._children;
    const len = children.length;
    if (len === 0) return null;
    const idx = keyOrIndex < 0 ? keyOrIndex + len : keyOrIndex;
    return idx >= 0 && idx < len ? children[idx] : null;
  }

  children(nameOrOffset: string | number = 0, limit: number = -1): Asset[] {
    const children = this._children;
    if (children.length === 0) return [];
    if (typeof nameOrOffset === "string") {
      if (nameOrOffset === "" || this._named === null) {
        const mnames = this._mountNames;
        if (mnames) {
          const out: Asset[] = [];
          for (let i = 0; i < children.length; i++) {
            if (mnames[i] === nameOrOffset) out.push(children[i]);
          }
          return out;
        }
        return children.filter((c) => c._name === nameOrOffset);
      }
      const slot = this._named.get(nameOrOffset);
      if (slot === undefined) return [];
      return Array.isArray(slot) ? [...slot] : [slot];
    }
    const n = children.length;
    const offset = nameOrOffset < 0 ? Math.max(0, n + nameOrOffset) : nameOrOffset;
    if (offset >= n) return [];
    return limit < 0 ? children.slice(offset) : children.slice(offset, offset + limit);
  }

  childEntries(offset: number = 0, limit: number = -1): Array<{ key: string; asset: Asset }> {
    const n = this._children.length;
    const start = offset < 0 ? Math.max(0, n + offset) : offset;
    if (start >= n) return [];
    const end = limit < 0 ? n : Math.min(n, start + limit);
    const mnames = this._mountNames;
    const seen = new Map<string, number>();
    const out: Array<{ key: string; asset: Asset }> = [];
    for (let i = 0; i < n; i++) {
      const ch = this._children[i];
      const nm = mnames ? mnames[i] : ch._name;
      let key: string;
      if (nm) {
        const ov = seen.get(nm) ?? 0;
        seen.set(nm, ov + 1);
        key = ov === 0 ? nm : `${nm}#${ov}`;
      } else {
        key = `#${i}`;
      }
      if (i >= start && i < end) out.push({ key, asset: ch });
    }
    return out;
  }

  childNames(): string[] {
    const seen = new Set<string>();
    const out: string[] = [];
    const mnames = this._mountNames;
    for (let i = 0; i < this._children.length; i++) {
      const nm = mnames ? mnames[i] : this._children[i]._name;
      if (nm && !seen.has(nm)) {
        seen.add(nm);
        out.push(nm);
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

  findKey(key: string, keySep: string = KEY_SEP): Asset | null {
    if (key.indexOf(keySep) === -1) {
      const named = this._named;
      if (named !== null) {
        const slot = named.get(key);
        if (slot === undefined) return null;
        return this._hasOverlap && Array.isArray(slot) ? slot[0] : (slot as Asset);
      }
      const children = this._children;
      const mnames = this._mountNames;
      for (let i = 0; i < children.length; i++) {
        if ((mnames ? mnames[i] : children[i]._name) === key) return children[i];
      }
      return null;
    }
    const [name, idx] = parseKey(key, keySep);
    return !name ? this.child(idx) : this.child(name, idx);
  }

  find(path: string, pathSep: string = PATH_SEP, keySep: string = KEY_SEP): Asset | null {
    const len = path.length;
    if (len === 0) return this;
    let cur: Asset = this;
    if (path.indexOf(keySep) === -1) {
      let start = 0;
      while (start < len) {
        const end = path.indexOf(pathSep, start);
        const segEnd = end === -1 ? len : end;
        if (segEnd > start) {
          const seg = start === 0 && segEnd === len ? path : path.slice(start, segEnd);
          const named = cur._named;
          if (named !== null) {
            const slot = named.get(seg);
            if (slot === undefined) return null;
            cur = cur._hasOverlap && Array.isArray(slot) ? slot[0] : (slot as Asset);
          } else {
            const children = cur._children;
            const mnames = cur._mountNames;
            const clen = children.length;
            let found: Asset | null = null;
            for (let i = 0; i < clen; i++) {
              if ((mnames ? mnames[i] : children[i]._name) === seg) {
                found = children[i];
                break;
              }
            }
            if (found === null) return null;
            cur = found;
          }
        }
        if (end === -1) break;
        start = end + 1;
      }
      return cur;
    }
    let start = 0;
    while (start < len) {
      const end = path.indexOf(pathSep, start);
      const segEnd = end === -1 ? len : end;
      if (segEnd > start) {
        const seg = start === 0 && segEnd === len ? path : path.slice(start, segEnd);
        const nxt = cur.findKey(seg, keySep);
        if (!nxt) return null;
        cur = nxt;
      }
      if (end === -1) break;
      start = end + 1;
    }
    return cur;
  }

  at(path: string, pathSep: string = PATH_SEP, keySep: string = KEY_SEP): Asset | null {
    return this.find(path, pathSep, keySep);
  }

  has(key: string): boolean {
    return this.findKey(key) !== null;
  }

  get<T = unknown>(pathOrIndex?: string | number, overlap: number = 0): T {
    if (pathOrIndex === undefined) return this._value as T;
    let ch: Asset | null;
    if (typeof pathOrIndex === "number") ch = this.child(pathOrIndex);
    else if (overlap !== 0) ch = this.child(pathOrIndex, overlap);
    else ch = this.find(pathOrIndex);
    return (ch ? ch._value : null) as T;
  }

  toNative(depth: number = -1, autoIgnore: boolean = true): unknown {
    return this.toData(depth).toNative(depth, autoIgnore);
  }

  dump(depth: number = -1, indent: number = 2): string {
    return this.toData(depth).dump(depth, indent);
  }

  tree(depth: number = -1, indent: number = 2): string {
    return this.dump(depth, indent);
  }

  pwd(): string {
    return this.path();
  }

  cd(path: string, pathSep: string = PATH_SEP, keySep: string = KEY_SEP): Asset | null {
    return this.find(path, pathSep, keySep);
  }

  up(levels: number = 1): Asset | null {
    return levels <= 0 ? this : this.parent(levels);
  }

  [Symbol.iterator](): Iterator<Asset> {
    return this._children[Symbol.iterator]();
  }
}

interface VDirNode {
  name: string;
  path: string;
  entries: Map<string, { shard?: Asset; sub?: VDirNode }>;
}

const EMPTY_ROOT_ASSET = new Asset("", null, []);

export class AssetMountTable {
  private _mounts = new Map<string, Asset>();
  private _virtualDirs: Map<string, Asset> | null = null;
  private _listeners: Array<(op: "mount" | "unmount", mountPath: string) => void> = [];

  private static _norm(path: string): string {
    return splitPath(path).join("/");
  }

  private _ensureVirtualDirs(): Map<string, Asset> {
    if (this._virtualDirs !== null) return this._virtualDirs;
    const dirs = new Map<string, Asset>();
    const rootBuilder: VDirNode = { name: "", path: "", entries: new Map() };

    for (const [mountPath, shard] of this._mounts) {
      if (mountPath === "") continue;
      const segs = mountPath.split("/");
      let cur = rootBuilder;
      for (let i = 0; i < segs.length; i++) {
        const seg = segs[i];
        let slot = cur.entries.get(seg);
        if (!slot) {
          slot = {};
          cur.entries.set(seg, slot);
        }
        if (i === segs.length - 1) {
          slot.shard = shard;
        } else {
          if (!slot.sub) {
            const subPath = cur.path ? `${cur.path}/${seg}` : seg;
            slot.sub = { name: seg, path: subPath, entries: new Map() };
          }
          cur = slot.sub;
        }
      }
    }

    const materialize = (node: VDirNode): Asset => {
      const list: Array<{ seg: string; target: Asset; isVirtual: boolean }> = [];
      for (const [seg, slot] of node.entries) {
        if (slot.shard && !slot.sub) {
          list.push({ seg, target: slot.shard, isVirtual: false });
        } else if (slot.sub) {
          const subAsset = materialize(slot.sub);
          list.push({ seg, target: slot.shard ?? subAsset, isVirtual: !slot.shard });
        }
      }
      const vdir = list.length === 0 ? EMPTY_ROOT_ASSET : Asset._virtualDir(node.name, list);
      dirs.set(node.path, vdir);
      return vdir;
    };

    materialize(rootBuilder);
    this._virtualDirs = dirs;
    return dirs;
  }

  mount(mountPath: string, shard: Asset): boolean {
    const norm = AssetMountTable._norm(mountPath);
    this._mounts.set(norm, shard);
    this._virtualDirs = null;
    for (const fn of [...this._listeners]) fn("mount", norm);
    return true;
  }

  unmount(mountPath: string): boolean {
    const norm = AssetMountTable._norm(mountPath);
    if (!this._mounts.delete(norm)) return false;
    this._virtualDirs = null;
    for (const fn of [...this._listeners]) fn("unmount", norm);
    return true;
  }

  unmountAll(): void {
    const keys = [...this._mounts.keys()];
    this._mounts.clear();
    this._virtualDirs = null;
    for (const k of keys) {
      for (const fn of [...this._listeners]) fn("unmount", k);
    }
  }

  mounted(mountPath: string): boolean {
    return this._mounts.has(AssetMountTable._norm(mountPath));
  }

  mounts(): string[] {
    return [...this._mounts.keys()];
  }

  find(path: string = ""): Asset | null {
    const norm = AssetMountTable._norm(path);
    let bestPrefix: string | null = null;
    let bestRel = "";
    for (const prefix of this._mounts.keys()) {
      if (prefix === "") {
        if (bestPrefix === null) {
          bestPrefix = "";
          bestRel = norm;
        }
      } else if (norm === prefix) {
        bestPrefix = prefix;
        bestRel = "";
        break;
      } else if (norm.startsWith(prefix + "/")) {
        if (bestPrefix === null || prefix.length > bestPrefix.length) {
          bestPrefix = prefix;
          bestRel = norm.slice(prefix.length + 1);
        }
      }
    }
    if (bestPrefix !== null) {
      const shard = this._mounts.get(bestPrefix)!;
      const found = bestRel ? shard.find(bestRel) : shard;
      if (found !== null) return found;
    }
    return this._ensureVirtualDirs().get(norm) ?? null;
  }

  onChange(fn: (op: "mount" | "unmount", mountPath: string) => void): Unsub {
    this._listeners.push(fn);
    return () => {
      const idx = this._listeners.indexOf(fn);
      if (idx >= 0) this._listeners.splice(idx, 1);
    };
  }
}

export const asset = new AssetMountTable();

export function a(path: string = ""): Asset | null {
  return asset.find(path);
}
