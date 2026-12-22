/**
 * Independent VE Schema layer for cross-language serialization (C++ / Python / JS).
 *
 * Aligned with C++ ve/include/ve/core/schema.h:
 *   - schema.fromData(fmt, node, opts?)
 *   - schema.toData(fmt, node, raw, copyFlags?)
 *   - schema.register(name, formatHandler)
 *
 * Built-in formats (zero third-party dependencies):
 *   - "json" : aligns with C++ schema::JsonS
 *   - "bin"  : byte-for-byte unified with C++ schema::BinS and ve::Asset
 *              (VEBN v1 flat indexed binary tree, optional transparent RFC 1952 GZIP)
 */

import { decodeBinRecords, encodeBinTree } from "./bin-format.js";
import { COPY_DEFAULT, Data } from "./data.js";

const textDecoder = new TextDecoder();

export interface SchemaFormat<T = unknown, O = Record<string, unknown>> {
  fromData(node: Data, opts?: O): T;
  toData(node: Data, raw: T, copyFlags?: number): boolean;
}

export interface JsonSchemaOptions {
  indent?: number;
  depth?: number;
  autoIgnore?: boolean;
}

export class JsonFormat implements SchemaFormat<string, JsonSchemaOptions> {
  fromData(node: Data, opts: JsonSchemaOptions = {}): string {
    const val = node.toNative(opts.depth ?? -1, opts.autoIgnore ?? true);
    const indent = opts.indent ?? 2;
    return indent > 0 ? JSON.stringify(val, null, indent) : JSON.stringify(val);
  }

  toData(node: Data, raw: string | Uint8Array, copyFlags: number = COPY_DEFAULT): boolean {
    const text = typeof raw === "string" ? raw : textDecoder.decode(raw);
    node.fromNative(JSON.parse(text), copyFlags);
    return true;
  }
}

export interface BinSchemaOptions {
  autoIgnore?: boolean;
  compress?: boolean;
  checksum?: boolean;
}

export class BinFormat implements SchemaFormat<Uint8Array, BinSchemaOptions> {
  fromData(node: Data, opts: BinSchemaOptions = {}): Uint8Array {
    return encodeBinTree(
      node,
      (n) => n.name(),
      (n) => n.get(),
      (n) => n.children(),
      {
        autoIgnore: opts.autoIgnore ?? true,
        compress: opts.compress ?? false,
        checksum: opts.checksum ?? false,
      }
    );
  }

  toData(
    node: Data,
    raw: Uint8Array | ArrayBuffer,
    copyFlags: number = COPY_DEFAULT
  ): boolean {
    let records;
    try {
      records = decodeBinRecords(raw);
    } catch {
      return false;
    }
    if (records.length === 0) return false;

    // Bottom-up construction from BFS table (zero recursion)
    const built = new Array<Data>(records.length);
    for (let idx = records.length - 1; idx >= 0; idx--) {
      const rec = records[idx];
      const cur = new Data(rec.name, rec.value);
      for (let ci = rec.childStart; ci < rec.childStart + rec.childCount; ci++) {
        cur.insert(built[ci]);
      }
      built[idx] = cur;
    }

    node.copy(built[0], copyFlags);
    return true;
  }
}

export class SchemaRegistry {
  private _formats = new Map<string, SchemaFormat<any, any>>();

  constructor() {
    this.register("json", new JsonFormat());
    this.register("bin", new BinFormat());
  }

  register(name: string, fmt: SchemaFormat<any, any>): void {
    this._formats.set(name.toLowerCase(), fmt);
  }

  has(name: string): boolean {
    return this._formats.has(name.toLowerCase());
  }

  formats(): string[] {
    return [...this._formats.keys()].sort();
  }

  fromData<T = unknown>(name: string, node: Data, opts?: Record<string, unknown>): T {
    const fmt = this._formats.get(name.toLowerCase());
    if (!fmt) throw new Error(`Unknown schema format: ${name}`);
    return fmt.fromData(node, opts) as T;
  }

  toData(name: string, node: Data, raw: unknown, copyFlags: number = COPY_DEFAULT): boolean {
    const fmt = this._formats.get(name.toLowerCase());
    if (!fmt) throw new Error(`Unknown schema format: ${name}`);
    return fmt.toData(node, raw, copyFlags);
  }
}

export const schema = new SchemaRegistry();
