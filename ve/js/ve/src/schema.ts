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
 *   - "bin"  : byte-for-byte compatible with C++ schema::BinS
 *              (MessagePack map {"_v": value, "_c": [[childName, childMap], ...]})
 */

import { COPY_DEFAULT, Data } from "./data.js";

const textEncoder = new TextEncoder();
const textDecoder = new TextDecoder();

// ============================================================================
// Minimal zero-dependency MessagePack codec (matches C++ ve/src/core/impl/bin.cpp)
// ============================================================================

function mpPack(val: unknown, chunks: Uint8Array[]): void {
  if (val === null || val === undefined) {
    chunks.push(new Uint8Array([0xc0]));
  } else if (typeof val === "boolean") {
    chunks.push(new Uint8Array([val ? 0xc3 : 0xc2]));
  } else if (typeof val === "bigint") {
    const b = new Uint8Array(9);
    const dv = new DataView(b.buffer);
    if (val >= 0n) {
      b[0] = 0xcf;
      dv.setBigUint64(1, val, false);
    } else {
      b[0] = 0xd3;
      dv.setBigInt64(1, val, false);
    }
    chunks.push(b);
  } else if (typeof val === "number") {
    if (Number.isInteger(val) && Number.isSafeInteger(val)) {
      if (val >= 0 && val <= 0x7f) {
        chunks.push(new Uint8Array([val]));
      } else if (val >= -32 && val < 0) {
        chunks.push(new Uint8Array([val & 0xff]));
      } else if (val >= 0 && val <= 0xff) {
        chunks.push(new Uint8Array([0xcc, val]));
      } else if (val >= 0 && val <= 0xffff) {
        const b = new Uint8Array(3);
        b[0] = 0xcd;
        new DataView(b.buffer).setUint16(1, val, false);
        chunks.push(b);
      } else if (val >= 0 && val <= 0xffffffff) {
        const b = new Uint8Array(5);
        b[0] = 0xce;
        new DataView(b.buffer).setUint32(1, val, false);
        chunks.push(b);
      } else if (val >= -128 && val < 0) {
        const b = new Uint8Array(2);
        b[0] = 0xd0;
        new DataView(b.buffer).setInt8(1, val);
        chunks.push(b);
      } else if (val >= -32768 && val < 0) {
        const b = new Uint8Array(3);
        b[0] = 0xd1;
        new DataView(b.buffer).setInt16(1, val, false);
        chunks.push(b);
      } else if (val >= -2147483648 && val < 0) {
        const b = new Uint8Array(5);
        b[0] = 0xd2;
        new DataView(b.buffer).setInt32(1, val, false);
        chunks.push(b);
      } else {
        const b = new Uint8Array(9);
        b[0] = 0xd3;
        new DataView(b.buffer).setBigInt64(1, BigInt(val), false);
        chunks.push(b);
      }
    } else {
      const b = new Uint8Array(9);
      b[0] = 0xcb;
      new DataView(b.buffer).setFloat64(1, val, false);
      chunks.push(b);
    }
  } else if (typeof val === "string") {
    const enc = textEncoder.encode(val);
    const n = enc.byteLength;
    if (n <= 31) {
      chunks.push(new Uint8Array([0xa0 | n]));
    } else if (n <= 0xff) {
      chunks.push(new Uint8Array([0xd9, n]));
    } else if (n <= 0xffff) {
      const h = new Uint8Array(3);
      h[0] = 0xda;
      new DataView(h.buffer).setUint16(1, n, false);
      chunks.push(h);
    } else {
      const h = new Uint8Array(5);
      h[0] = 0xdb;
      new DataView(h.buffer).setUint32(1, n, false);
      chunks.push(h);
    }
    chunks.push(enc);
  } else if (val instanceof Uint8Array) {
    const n = val.byteLength;
    if (n <= 0xff) {
      chunks.push(new Uint8Array([0xc4, n]));
    } else if (n <= 0xffff) {
      const h = new Uint8Array(3);
      h[0] = 0xc5;
      new DataView(h.buffer).setUint16(1, n, false);
      chunks.push(h);
    } else {
      const h = new Uint8Array(5);
      h[0] = 0xc6;
      new DataView(h.buffer).setUint32(1, n, false);
      chunks.push(h);
    }
    chunks.push(val);
  } else if (Array.isArray(val)) {
    const n = val.length;
    if (n <= 15) {
      chunks.push(new Uint8Array([0x90 | n]));
    } else if (n <= 0xffff) {
      const h = new Uint8Array(3);
      h[0] = 0xdc;
      new DataView(h.buffer).setUint16(1, n, false);
      chunks.push(h);
    } else {
      const h = new Uint8Array(5);
      h[0] = 0xdd;
      new DataView(h.buffer).setUint32(1, n, false);
      chunks.push(h);
    }
    for (const item of val) mpPack(item, chunks);
  } else if (typeof val === "object") {
    const entries = Object.entries(val as Record<string, unknown>);
    const n = entries.length;
    if (n <= 15) {
      chunks.push(new Uint8Array([0x80 | n]));
    } else if (n <= 0xffff) {
      const h = new Uint8Array(3);
      h[0] = 0xde;
      new DataView(h.buffer).setUint16(1, n, false);
      chunks.push(h);
    } else {
      const h = new Uint8Array(5);
      h[0] = 0xdf;
      new DataView(h.buffer).setUint32(1, n, false);
      chunks.push(h);
    }
    for (const [k, v] of entries) {
      mpPack(k, chunks);
      mpPack(v, chunks);
    }
  } else {
    mpPack(String(val), chunks);
  }
}

function mpEncode(val: unknown): Uint8Array {
  const chunks: Uint8Array[] = [];
  mpPack(val, chunks);
  let total = 0;
  for (const c of chunks) total += c.byteLength;
  const out = new Uint8Array(total);
  let off = 0;
  for (const c of chunks) {
    out.set(c, off);
    off += c.byteLength;
  }
  return out;
}

function mpUnpack(buf: Uint8Array, dv: DataView, pos: number): [unknown, number] {
  const b = buf[pos++];
  if (b <= 0x7f) return [b, pos];
  if (b >= 0xe0) return [b - 256, pos];
  if (b >= 0x80 && b <= 0x8f) return mpUnpackMap(buf, dv, pos, b & 0x0f);
  if (b >= 0x90 && b <= 0x9f) return mpUnpackArray(buf, dv, pos, b & 0x0f);
  if (b >= 0xa0 && b <= 0xbf) {
    const n = b & 0x1f;
    return [textDecoder.decode(buf.subarray(pos, pos + n)), pos + n];
  }
  switch (b) {
    case 0xc0:
      return [null, pos];
    case 0xc2:
      return [false, pos];
    case 0xc3:
      return [true, pos];
    case 0xc4: {
      const n = buf[pos++];
      return [buf.slice(pos, pos + n), pos + n];
    }
    case 0xc5: {
      const n = dv.getUint16(pos, false);
      return [buf.slice(pos + 2, pos + 2 + n), pos + 2 + n];
    }
    case 0xc6: {
      const n = dv.getUint32(pos, false);
      return [buf.slice(pos + 4, pos + 4 + n), pos + 4 + n];
    }
    case 0xca:
      return [dv.getFloat32(pos, false), pos + 4];
    case 0xcb:
      return [dv.getFloat64(pos, false), pos + 8];
    case 0xcc:
      return [buf[pos], pos + 1];
    case 0xcd:
      return [dv.getUint16(pos, false), pos + 2];
    case 0xce:
      return [dv.getUint32(pos, false), pos + 4];
    case 0xcf: {
      const big = dv.getBigUint64(pos, false);
      return [big <= BigInt(Number.MAX_SAFE_INTEGER) ? Number(big) : big, pos + 8];
    }
    case 0xd0:
      return [dv.getInt8(pos), pos + 1];
    case 0xd1:
      return [dv.getInt16(pos, false), pos + 2];
    case 0xd2:
      return [dv.getInt32(pos, false), pos + 4];
    case 0xd3: {
      const big = dv.getBigInt64(pos, false);
      const val =
        big >= BigInt(Number.MIN_SAFE_INTEGER) && big <= BigInt(Number.MAX_SAFE_INTEGER)
          ? Number(big)
          : big;
      return [val, pos + 8];
    }
    case 0xd9: {
      const n = buf[pos++];
      return [textDecoder.decode(buf.subarray(pos, pos + n)), pos + n];
    }
    case 0xda: {
      const n = dv.getUint16(pos, false);
      return [textDecoder.decode(buf.subarray(pos + 2, pos + 2 + n)), pos + 2 + n];
    }
    case 0xdb: {
      const n = dv.getUint32(pos, false);
      return [textDecoder.decode(buf.subarray(pos + 4, pos + 4 + n)), pos + 4 + n];
    }
    case 0xdc: {
      const n = dv.getUint16(pos, false);
      return mpUnpackArray(buf, dv, pos + 2, n);
    }
    case 0xdd: {
      const n = dv.getUint32(pos, false);
      return mpUnpackArray(buf, dv, pos + 4, n);
    }
    case 0xde: {
      const n = dv.getUint16(pos, false);
      return mpUnpackMap(buf, dv, pos + 2, n);
    }
    case 0xdf: {
      const n = dv.getUint32(pos, false);
      return mpUnpackMap(buf, dv, pos + 4, n);
    }
    default:
      throw new Error(`Unsupported MessagePack tag: 0x${b.toString(16)}`);
  }
}

function mpUnpackArray(buf: Uint8Array, dv: DataView, pos: number, count: number): [unknown[], number] {
  const out: unknown[] = [];
  for (let i = 0; i < count; i++) {
    const [v, nextPos] = mpUnpack(buf, dv, pos);
    out.push(v);
    pos = nextPos;
  }
  return [out, pos];
}

function mpUnpackMap(
  buf: Uint8Array,
  dv: DataView,
  pos: number,
  count: number
): [Record<string, unknown>, number] {
  const out: Record<string, unknown> = {};
  for (let i = 0; i < count; i++) {
    const [k, p1] = mpUnpack(buf, dv, pos);
    const [v, p2] = mpUnpack(buf, dv, p1);
    out[String(k)] = v;
    pos = p2;
  }
  return [out, pos];
}

// ============================================================================
// Built-in schema formats: JsonFormat & BinFormat (matches C++ ve::schema)
// ============================================================================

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
}

export class BinFormat implements SchemaFormat<Uint8Array, BinSchemaOptions> {
  fromData(node: Data, opts: BinSchemaOptions = {}): Uint8Array {
    const autoIgnore = opts.autoIgnore ?? true;
    const packNode = (d: Data): Record<string, unknown> => {
      const m: Record<string, unknown> = {};
      const v = d.get();
      if (v !== null && v !== undefined) m._v = v;
      const visible = d
        .children()
        .filter((c) => !(autoIgnore && c.name().startsWith("_")));
      if (visible.length > 0) {
        m._c = visible.map((c) => [c.name(), packNode(c)]);
      }
      return m;
    };
    return mpEncode(packNode(node));
  }

  toData(node: Data, raw: Uint8Array, copyFlags: number = COPY_DEFAULT): boolean {
    if (raw.byteLength === 0) return false;
    const dv = new DataView(raw.buffer, raw.byteOffset, raw.byteLength);
    const [obj] = mpUnpack(raw, dv, 0);
    if (!obj || typeof obj !== "object" || Array.isArray(obj)) return false;

    const build = (name: string, m: Record<string, unknown>): Data => {
      const cur = new Data(name, m._v === undefined ? null : m._v);
      if (Array.isArray(m._c)) {
        for (const item of m._c) {
          if (Array.isArray(item) && item.length === 2 && item[1] && typeof item[1] === "object") {
            cur.insert(build(String(item[0]), item[1] as Record<string, unknown>));
          }
        }
      }
      return cur;
    };

    const tmp = build(node.name(), obj as Record<string, unknown>);
    node.copy(tmp, copyFlags);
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
