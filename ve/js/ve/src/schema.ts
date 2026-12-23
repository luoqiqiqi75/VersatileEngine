/**
 * Independent VE Schema layer for cross-language serialization (C++ / Python / JS).
 *
 * Aligned with C++ ve/cpp/include/ve/core/schema.h:
 *   - schema.fromData(fmt, node, opts?)
 *   - schema.toData(fmt, node, raw, copyFlags?)
 *   - schema.register(name, formatHandler)
 *
 * Built-in formats (zero third-party dependencies):
 *   - "json" : aligns with C++ schema::JsonS
 *   - "bin"  : byte-for-byte unified with C++ schema::BinS and ve::Asset
 *              (VEBN v1 flat indexed binary tree, optional transparent RFC 1952 GZIP)
 *   - "xml"  : aligns with C++ schema::XmlS (`@attr` children <-> XML attributes, value <-> text)
 *   - "md"   : aligns with C++ schema::MdS (ATX headings <-> child hierarchy, `_title` / `_level`)
 */

import { decodeBinRecords, encodeBinTree } from "./bin-format.js";
import { COPY_DEFAULT, Data } from "./data.js";
import {
  type MdSchemaOptions,
  type XmlSchemaOptions,
  exportMdTree,
  exportXmlTree,
  importMdTree,
  importXmlTree,
} from "./text-formats.js";

export type { MdSchemaOptions, XmlSchemaOptions } from "./text-formats.js";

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

class JsonFormat implements SchemaFormat<string, JsonSchemaOptions> {
  fromData(node: Data, opts: JsonSchemaOptions = {}): string {
    const val = node.toNative(opts.depth ?? -1, opts.autoIgnore ?? true);
    const indent = opts.indent ?? 2;
    return indent > 0 ? JSON.stringify(val, null, indent) : JSON.stringify(val);
  }

  toData(node: Data, raw: string | Uint8Array, copyFlags: number = COPY_DEFAULT): boolean {
    try {
      const text = typeof raw === "string" ? raw : textDecoder.decode(raw);
      node.fromNative(JSON.parse(text), copyFlags);
      return true;
    } catch {
      return false;
    }
  }
}

export interface BinSchemaOptions {
  autoIgnore?: boolean;
  compress?: boolean;
  checksum?: boolean;
}

class BinFormat implements SchemaFormat<Uint8Array, BinSchemaOptions> {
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

    const built = new Array<Data>(records.length);
    for (let idx = records.length - 1; idx >= 0; idx--) {
      const rec = records[idx];
      const cur = new Data(rec.name, rec.value);
      if (rec.childCount > 0) {
        const ch = new Array<Data>(rec.childCount);
        for (let i = 0; i < rec.childCount; i++) {
          ch[i] = built[rec.childStart + i];
        }
        cur.insert(ch);
      }
      built[idx] = cur;
    }

    node.copy(built[0], copyFlags);
    return true;
  }
}

class XmlFormat implements SchemaFormat<string, XmlSchemaOptions> {
  fromData(node: Data, opts: XmlSchemaOptions = {}): string {
    return exportXmlTree(node, opts);
  }

  toData(node: Data, raw: string | Uint8Array, copyFlags: number = COPY_DEFAULT): boolean {
    const text = typeof raw === "string" ? raw : textDecoder.decode(raw);
    return importXmlTree(node, text, copyFlags);
  }
}

class MdFormat implements SchemaFormat<string, MdSchemaOptions> {
  fromData(node: Data, opts: MdSchemaOptions = {}): string {
    return exportMdTree(node, opts);
  }

  toData(node: Data, raw: string | Uint8Array, copyFlags: number = COPY_DEFAULT): boolean {
    const text = typeof raw === "string" ? raw : textDecoder.decode(raw);
    return importMdTree(node, text, copyFlags);
  }
}

export class SchemaRegistry {
  #formats = new Map<string, SchemaFormat<any, any>>();

  constructor() {
    this.register("json", new JsonFormat());
    this.register("bin", new BinFormat());
    this.register("xml", new XmlFormat());
    this.register("md", new MdFormat());
  }

  register(name: string, fmt: SchemaFormat<any, any>): void {
    this.#formats.set(name.toLowerCase(), fmt);
  }

  has(name: string): boolean {
    return this.#formats.has(name.toLowerCase());
  }

  formats(): string[] {
    return [...this.#formats.keys()].sort();
  }

  fromData<T = unknown>(name: string, node: Data, opts?: Record<string, unknown>): T {
    const fmt = this.#formats.get(name.toLowerCase());
    if (!fmt) throw new Error(`Unknown schema format: ${name}`);
    return fmt.fromData(node, opts) as T;
  }

  toData(name: string, node: Data, raw: unknown, copyFlags: number = COPY_DEFAULT): boolean {
    const fmt = this.#formats.get(name.toLowerCase());
    if (!fmt) throw new Error(`Unknown schema format: ${name}`);
    return fmt.toData(node, raw, copyFlags);
  }
}

export const schema = new SchemaRegistry();
