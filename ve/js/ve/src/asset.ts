/**
 * Pure TypeScript VE Asset layer — immutable read-only tree shards & mount table.
 *
 * Mirrors C++ ve::Asset BIN_HASH_THRESHOLD = 12 and unified VEBN v1 binary format:
 *   - All internal fields/helpers use native ES2022 `#private` slots (zero prototype leakage).
 *   - Leaves (0 children): zero array, zero Map.
 *   - Small nodes (1..12 children): pure { name, value, children[] } with zero Map (linear scan).
 *   - Large nodes (> 12 children): Map<string, Asset | Asset[]> direct pointer lookup.
 *   - Concise public API: `child` + `find` (`at` alias) + `cd` (`/`, `.`, `..`) + `search`.
 */

import { BIN_HASH_THRESHOLD, decodeBinRecords, encodeBinTree } from "./bin-format.js";
import { Data, KEY_SEP, PATH_SEP, parseKey, splitPath, toKey, type Unsub } from "./data.js";
import {
  type SearchOptions,
  formatTreeDump,
  formatValuePreview,
  searchNodeTree,
} from "./tree-util.js";

export interface AssetExportOptions {
  compress?: boolean;
  checksum?: boolean;
}

type AssetNameSlot = Asset | Asset[];
const EMPTY_ASSETS: readonly Asset[] = Object.freeze([]);
const ASSET_HASH_THRESHOLD = BIN_HASH_THRESHOLD;
const NODE_INSPECT = Symbol.for("nodejs.util.inspect.custom");

const VIRTUAL_DIR_TOKEN = Symbol("ve.asset.virtualDir");
interface VirtualDirSpec {
  readonly token: typeof VIRTUAL_DIR_TOKEN;
  readonly mountNames: readonly string[];
  readonly adoptFlags: readonly boolean[];
}

let createVirtualAssetDir!: (
  name: string,
  entries: Array<{ seg: string; target: Asset; isVirtual: boolean }>
) => Asset;

export class Asset {
  readonly #name: string;
  readonly #value: unknown;
  #parent: Asset | null = null;
  readonly #children: readonly Asset[];
  readonly #mountNames: readonly string[] | null;
  readonly #named: Map<string, AssetNameSlot> | null;
  readonly #hasOverlap: boolean;

  static {
    createVirtualAssetDir = (name, entries) => {
      const children = entries.map((e) => e.target);
      const spec: VirtualDirSpec = {
        token: VIRTUAL_DIR_TOKEN,
        mountNames: Object.freeze(entries.map((e) => e.seg)),
        adoptFlags: entries.map((e) => e.isVirtual),
      };
      return new Asset(name, null, children, spec);
    };
  }

  constructor(name: string, value: unknown, children: Asset[], internalSpec?: VirtualDirSpec) {
    this.#name = name;
    this.#value = value === undefined ? null : value;
    const isVirtual = internalSpec?.token === VIRTUAL_DIR_TOKEN;
    const mountNames = isVirtual ? internalSpec.mountNames : null;
    const adoptFlags = isVirtual ? internalSpec.adoptFlags : null;
    this.#mountNames = mountNames;

    const len = children.length;
    if (len === 0) {
      this.#children = EMPTY_ASSETS;
      this.#named = null;
      this.#hasOverlap = false;
      return;
    }
    const frozen = Object.freeze([...children]);
    this.#children = frozen;
    if (len <= ASSET_HASH_THRESHOLD) {
      for (let i = 0; i < len; i++) {
        if (!adoptFlags || adoptFlags[i]) frozen[i].#parent = this;
      }
      this.#named = null;
      this.#hasOverlap = false;
      return;
    }
    const map = new Map<string, AssetNameSlot>();
    let hasOverlap = false;
    for (let i = 0; i < len; i++) {
      const ch = frozen[i];
      if (!adoptFlags || adoptFlags[i]) ch.#parent = this;
      const nm = mountNames ? mountNames[i] : ch.#name;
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
    this.#named = map.size > 0 ? map : null;
    this.#hasOverlap = hasOverlap;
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
      (n) => n.#name,
      (n) => n.#value,
      (n) => n.#children,
      { autoIgnore: false, compress, checksum }
    );
  }

  toData(depth: number = -1): Data {
    const build = (node: Asset, overrideName: string | null, curDepth: number): Data => {
      const d = new Data(overrideName ?? node.#name, node.#value);
      if (curDepth !== 0 && node.#children.length > 0) {
        const next = curDepth < 0 ? -1 : curDepth - 1;
        const mnames = node.#mountNames;
        for (let i = 0; i < node.#children.length; i++) {
          d.insert(build(node.#children[i], mnames ? mnames[i] : null, next));
        }
      }
      return d;
    };
    return build(this, null, depth);
  }

  // --- read-only navigation & value access ---

  name(): string {
    return this.#name;
  }

  root(): Asset {
    let cur: Asset = this;
    while (cur.#parent !== null) cur = cur.#parent;
    return cur;
  }

  parent(level: number = 1): Asset | null {
    if (level < 0) return null;
    let cur: Asset | null = this;
    for (let i = 0; i < level; i++) {
      if (!cur) return null;
      cur = cur.#parent;
    }
    return cur;
  }

  isAncestorOf(other: Asset | null): boolean {
    let cur = other ? other.#parent : null;
    while (cur) {
      if (cur === this) return true;
      cur = cur.#parent;
    }
    return false;
  }

  first(): Asset | null {
    return this.#children.length > 0 ? this.#children[0] : null;
  }

  last(): Asset | null {
    return this.#children.length > 0 ? this.#children[this.#children.length - 1] : null;
  }

  sibling(offset: number): Asset | null {
    const p = this.#parent;
    if (!p) return null;
    const idx = p.#children.indexOf(this);
    if (idx < 0) return null;
    const target = idx + offset;
    return target >= 0 && target < p.#children.length ? p.#children[target] : null;
  }

  prev(): Asset | null {
    return this.sibling(-1);
  }

  next(): Asset | null {
    return this.sibling(1);
  }

  path(ancestor: Asset | null = null, pathSep: string = PATH_SEP): string {
    const parts: string[] = [];
    let cur: Asset | null = this;
    while (cur && cur !== ancestor && cur.#parent) {
      parts.push(cur.#parent.keyOf(cur));
      cur = cur.#parent;
    }
    parts.reverse();
    return parts.join(pathSep);
  }

  indexOf(child: Asset): number {
    return this.#children.indexOf(child);
  }

  keyOf(child: Asset, keySep: string = KEY_SEP): string {
    const children = this.#children;
    const pos = children.indexOf(child);
    if (pos < 0) return "";
    const mnames = this.#mountNames;
    const nm = mnames ? mnames[pos] : child.#name;
    if (!nm) return toKey("", pos, keySep);
    const named = this.#named;
    if (named !== null) {
      const slot = named.get(nm);
      if (slot === undefined || !Array.isArray(slot)) return nm;
      const ov = slot.indexOf(child);
      return toKey(nm, ov < 0 ? 0 : ov, keySep);
    }
    let total = 0;
    let rank = 0;
    for (let i = 0; i < children.length; i++) {
      if ((mnames ? mnames[i] : children[i].#name) === nm) {
        if (i === pos) rank = total;
        total++;
      }
    }
    return total <= 1 ? nm : toKey(nm, rank, keySep);
  }

  count(name?: string): number {
    const children = this.#children;
    if (name === undefined) return children.length;
    const mnames = this.#mountNames;
    if (name === "" || this.#named === null) {
      let c = 0;
      for (let i = 0; i < children.length; i++) {
        if ((mnames ? mnames[i] : children[i].#name) === name) c++;
      }
      return c;
    }
    const slot = this.#named.get(name);
    if (slot === undefined) return 0;
    return Array.isArray(slot) ? slot.length : 1;
  }

  size(): number {
    return this.#children.length;
  }

  empty(): boolean {
    return this.#children.length === 0;
  }

  child(key: number | string, overlap: number = 0): Asset | null {
    if (typeof key === "string") {
      if (key.length === 0) return this.child(overlap);
      const named = this.#named;
      if (named !== null) {
        const slot = named.get(key);
        if (slot === undefined) return null;
        if (!this.#hasOverlap || !Array.isArray(slot)) {
          return overlap === 0 || overlap === -1 ? (slot as Asset) : null;
        }
        const ov = overlap < 0 ? overlap + slot.length : overlap;
        return ov >= 0 && ov < slot.length ? slot[ov] : null;
      }
      const children = this.#children;
      const len = children.length;
      if (len === 0) return null;
      const mnames = this.#mountNames;
      if (overlap === 0) {
        for (let i = 0; i < len; i++) {
          if ((mnames ? mnames[i] : children[i].#name) === key) return children[i];
        }
        return null;
      }
      if (overlap > 0) {
        let seen = 0;
        for (let i = 0; i < len; i++) {
          if ((mnames ? mnames[i] : children[i].#name) === key) {
            if (seen === overlap) return children[i];
            seen++;
          }
        }
        return null;
      }
      let target = -1 - overlap;
      for (let i = len - 1; i >= 0; i--) {
        if ((mnames ? mnames[i] : children[i].#name) === key) {
          if (target === 0) return children[i];
          target--;
        }
      }
      return null;
    }
    const children = this.#children;
    const len = children.length;
    if (len === 0) return null;
    const idx = key < 0 ? key + len : key;
    return idx >= 0 && idx < len ? children[idx] : null;
  }

  children(name: string): Asset[];
  children(offset?: number, limit?: number): Asset[];
  children(...args: [string] | [number?, number?]): Asset[] {
    const children = this.#children;
    if (children.length === 0) return [];
    if (typeof args[0] === "string") {
      const name = args[0];
      if (name === "" || this.#named === null) {
        const mnames = this.#mountNames;
        if (mnames) {
          const out: Asset[] = [];
          for (let i = 0; i < children.length; i++) {
            if (mnames[i] === name) out.push(children[i]);
          }
          return out;
        }
        return children.filter((c) => c.#name === name);
      }
      const slot = this.#named.get(name);
      if (slot === undefined) return [];
      return Array.isArray(slot) ? [...slot] : [slot];
    }
    const rawOffset = args[0] ?? 0;
    const limit = args[1] ?? -1;
    if (limit === 0) return [];
    const n = children.length;
    const offset = rawOffset < 0 ? n + rawOffset : rawOffset;
    if (offset < 0 || offset >= n) return [];
    return limit < 0 ? children.slice(offset) : children.slice(offset, offset + limit);
  }

  childEntries(offset: number = 0, limit: number = -1): Array<{ key: string; asset: Asset }> {
    const n = this.#children.length;
    if (n === 0 || limit === 0) return [];
    const start = offset < 0 ? n + offset : offset;
    if (start < 0 || start >= n) return [];
    const end = limit < 0 ? n : Math.min(n, start + limit);
    const mnames = this.#mountNames;
    const seen = new Map<string, number>();
    const out: Array<{ key: string; asset: Asset }> = [];
    for (let i = 0; i < end; i++) {
      const ch = this.#children[i];
      const nm = mnames ? mnames[i] : ch.#name;
      let key: string;
      if (nm) {
        const ov = seen.get(nm) ?? 0;
        seen.set(nm, ov + 1);
        key = this.count(nm) > 1 ? `${nm}#${ov}` : nm;
      } else {
        key = `#${i}`;
      }
      if (i >= start) out.push({ key, asset: ch });
    }
    return out;
  }

  childNames(): string[] {
    const seen = new Set<string>();
    const out: string[] = [];
    const mnames = this.#mountNames;
    for (let i = 0; i < this.#children.length; i++) {
      const nm = mnames ? mnames[i] : this.#children[i].#name;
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

  #findKey(key: string, keySep: string = KEY_SEP): Asset | null {
    if (key.indexOf(keySep) === -1) {
      const named = this.#named;
      if (named !== null) {
        const slot = named.get(key);
        if (slot === undefined) return null;
        return this.#hasOverlap && Array.isArray(slot) ? slot[0] : (slot as Asset);
      }
      const children = this.#children;
      const mnames = this.#mountNames;
      for (let i = 0; i < children.length; i++) {
        if ((mnames ? mnames[i] : children[i].#name) === key) return children[i];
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
          const named = cur.#named;
          if (named !== null) {
            const slot = named.get(seg);
            if (slot === undefined) return null;
            cur = cur.#hasOverlap && Array.isArray(slot) ? slot[0] : (slot as Asset);
          } else {
            const children = cur.#children;
            const mnames = cur.#mountNames;
            const clen = children.length;
            let found: Asset | null = null;
            for (let i = 0; i < clen; i++) {
              if ((mnames ? mnames[i] : children[i].#name) === seg) {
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
        const nxt = cur.#findKey(seg, keySep);
        if (!nxt) return null;
        cur = nxt;
      }
      if (end === -1) break;
      start = end + 1;
    }
    return cur;
  }

  at(
    path: string | number,
    overlap: number = 0,
    pathSep: string = PATH_SEP,
    keySep: string = KEY_SEP
  ): Asset | null {
    if (typeof path === "number") return this.child(path);
    if (overlap !== 0) return this.child(path, overlap);
    return this.find(path, pathSep, keySep);
  }

  has(target: string | number | Asset, overlap: number = 0): boolean {
    if (target instanceof Asset) return this.indexOf(target) >= 0;
    if (typeof target === "number") return this.child(target) !== null;
    if (overlap !== 0) return this.child(target, overlap) !== null;
    return this.#findKey(target) !== null;
  }

  get<T = unknown>(): T;
  get<T = unknown>(path: string | number, defaultValue?: T): T;
  get<T = unknown>(path?: string | number, defaultValue?: T): T {
    const fallback = (defaultValue === undefined ? null : defaultValue) as T;
    if (path === undefined) {
      return (this.#value === null || this.#value === undefined ? fallback : this.#value) as T;
    }
    const ch = typeof path === "number" ? this.child(path) : this.find(path);
    return (ch && ch.#value !== null && ch.#value !== undefined ? ch.#value : fallback) as T;
  }

  toNative(depth: number = -1, autoIgnore: boolean = true): unknown {
    return this.toData(depth).toNative(depth, autoIgnore);
  }

  // --- search & debug / REPL navigation ---

  search(pattern: string, options: SearchOptions = {}): string[] {
    return searchNodeTree<Asset>(
      this,
      (n) => n.#name,
      (n) => n.#value,
      (n) => n.childEntries().map((e) => ({ key: e.key, child: e.asset })),
      pattern,
      options
    );
  }

  dump(depth: number = -1, indent: number = 2): string {
    const rootLabel = this.#parent ? this.#parent.keyOf(this) : this.#name || "/";
    return formatTreeDump<Asset>(
      this,
      rootLabel,
      (n) => n.#value,
      (n) => n.count(),
      (n) => n.childEntries().map((e) => ({ key: e.key, child: e.asset })),
      depth,
      indent
    );
  }

  tree(depth: number = -1, indent: number = 2): string {
    return this.dump(depth, indent);
  }

  pwd(): string {
    return this.path();
  }

  cd(path: string, pathSep: string = PATH_SEP, keySep: string = KEY_SEP): Asset | null {
    if (!path || path === ".") return this;
    let cur: Asset | null = path.startsWith(pathSep) ? this.root() : this;
    let start = path.startsWith(pathSep) ? pathSep.length : 0;
    const len = path.length;
    while (start < len && cur) {
      let end = path.indexOf(pathSep, start);
      if (end === -1) end = len;
      if (end > start) {
        const seg = path.slice(start, end);
        if (seg === ".") {
          // stay
        } else if (seg === "..") {
          cur = cur.#parent ?? cur;
        } else {
          cur = cur.#findKey(seg, keySep);
        }
      }
      start = end + 1;
    }
    return cur;
  }

  up(levels: number = 1): Asset | null {
    return levels <= 0 ? this : this.parent(levels);
  }

  toString(): string {
    const p = this.path();
    const label = p ? `/${p}` : this.#name || "/";
    const val = formatValuePreview(this.#value);
    const cnt = this.#children.length;
    if (cnt === 0) return `Asset(${label}${val ? ` = ${val}` : ""})`;
    const previewKeys = this.ls(0, 5);
    const more = cnt > 5 ? `, +${cnt - 5} more` : "";
    return `Asset(${label}${val ? ` = ${val}` : ""}) [${cnt}: ${previewKeys.join(", ")}${more}]`;
  }

  [NODE_INSPECT](): string {
    return this.toString();
  }

  [Symbol.iterator](): Iterator<Asset> {
    return this.#children[Symbol.iterator]();
  }
}

interface VDirNode {
  name: string;
  path: string;
  entries: Map<string, { shard?: Asset; sub?: VDirNode }>;
}

const EMPTY_ROOT_ASSET = new Asset("", null, []);

function normMountPath(path: string): string {
  return splitPath(path).join("/");
}

export class AssetMountTable {
  #mounts = new Map<string, Asset>();
  #virtualDirs: Map<string, Asset> | null = null;
  #listeners: Array<(op: "mount" | "unmount", mountPath: string) => void> = [];

  #ensureVirtualDirs(): Map<string, Asset> {
    if (this.#virtualDirs !== null) return this.#virtualDirs;
    const dirs = new Map<string, Asset>();
    const rootBuilder: VDirNode = { name: "", path: "", entries: new Map() };

    for (const [mountPath, shard] of this.#mounts) {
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
      const vdir = list.length === 0 ? EMPTY_ROOT_ASSET : createVirtualAssetDir(node.name, list);
      dirs.set(node.path, vdir);
      return vdir;
    };

    materialize(rootBuilder);
    this.#virtualDirs = dirs;
    return dirs;
  }

  mount(mountPath: string, shard: Asset): boolean {
    const norm = normMountPath(mountPath);
    this.#mounts.set(norm, shard);
    this.#virtualDirs = null;
    for (const fn of [...this.#listeners]) fn("mount", norm);
    return true;
  }

  unmount(mountPath: string): boolean {
    const norm = normMountPath(mountPath);
    if (!this.#mounts.delete(norm)) return false;
    this.#virtualDirs = null;
    for (const fn of [...this.#listeners]) fn("unmount", norm);
    return true;
  }

  unmountAll(): void {
    const keys = [...this.#mounts.keys()];
    this.#mounts.clear();
    this.#virtualDirs = null;
    for (const k of keys) {
      for (const fn of [...this.#listeners]) fn("unmount", k);
    }
  }

  mounted(mountPath: string): boolean {
    return this.#mounts.has(normMountPath(mountPath));
  }

  mounts(): string[] {
    return [...this.#mounts.keys()];
  }

  find(path: string = "", pathSep: string = PATH_SEP, keySep: string = KEY_SEP): Asset | null {
    const norm = splitPath(path, pathSep).join("/");
    let bestPrefix: string | null = null;
    let bestRel = "";
    for (const prefix of this.#mounts.keys()) {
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
      const shard = this.#mounts.get(bestPrefix)!;
      const found = bestRel ? shard.find(bestRel, "/", keySep) : shard;
      if (found !== null) return found;
    }
    return this.#ensureVirtualDirs().get(norm) ?? null;
  }

  onChange(fn: (op: "mount" | "unmount", mountPath: string) => void): Unsub {
    this.#listeners.push(fn);
    return () => {
      const idx = this.#listeners.indexOf(fn);
      if (idx >= 0) this.#listeners.splice(idx, 1);
    };
  }
}

export const asset = new AssetMountTable();

export function a(path: string = ""): Asset | null {
  return asset.find(path);
}
