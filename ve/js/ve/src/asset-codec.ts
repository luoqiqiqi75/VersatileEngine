/**
 * Pluggable binary codec for VE Asset read-only tree shards (VEAB v1).
 * Byte-for-byte identical with Python ve/py/ve/asset_codec.py.
 */

const MAGIC = [0x56, 0x45, 0x41, 0x42]; // "VEAB"
const VERSION = 1;

const T_NULL = 0;
const T_BOOL = 1;
const T_INT = 2;
const T_DOUBLE = 3;
const T_STRING = 4;
const T_BYTES = 5;
const T_JSON = 6;

const textEncoder = new TextEncoder();
const textDecoder = new TextDecoder();

export type AssetRecord = [parentId: number, name: string, value: unknown];

export interface AssetCodec {
  encode(records: AssetRecord[]): Uint8Array;
  decode(raw: Uint8Array): AssetRecord[];
}

export class VeabCodec implements AssetCodec {
  encode(records: AssetRecord[]): Uint8Array {
    const strChunks: Uint8Array[] = [];
    const strMap = new Map<string, [number, number]>();
    let strSize = 0;

    const bodyChunks: Uint8Array[] = [];
    let bodySize = 0;

    const pushBody = (buf: Uint8Array) => {
      bodyChunks.push(buf);
      bodySize += buf.byteLength;
    };

    for (const [parentId, name, val] of records) {
      let entry = strMap.get(name);
      if (!entry) {
        const enc = textEncoder.encode(name);
        entry = [strSize, enc.byteLength];
        strMap.set(name, entry);
        strChunks.push(enc);
        strSize += enc.byteLength;
      }
      const [nameOff, nameLen] = entry;

      if (val === null || val === undefined) {
        const b = new Uint8Array(13);
        const dv = new DataView(b.buffer);
        dv.setInt32(0, parentId, true);
        dv.setUint32(4, nameOff, true);
        dv.setUint32(8, nameLen, true);
        dv.setUint8(12, T_NULL);
        pushBody(b);
      } else if (typeof val === "boolean") {
        const b = new Uint8Array(14);
        const dv = new DataView(b.buffer);
        dv.setInt32(0, parentId, true);
        dv.setUint32(4, nameOff, true);
        dv.setUint32(8, nameLen, true);
        dv.setUint8(12, T_BOOL);
        dv.setUint8(13, val ? 1 : 0);
        pushBody(b);
      } else if (typeof val === "bigint" || (typeof val === "number" && Number.isInteger(val) && Number.isSafeInteger(val))) {
        const b = new Uint8Array(21);
        const dv = new DataView(b.buffer);
        dv.setInt32(0, parentId, true);
        dv.setUint32(4, nameOff, true);
        dv.setUint32(8, nameLen, true);
        dv.setUint8(12, T_INT);
        dv.setBigInt64(13, typeof val === "bigint" ? val : BigInt(val), true);
        pushBody(b);
      } else if (typeof val === "number") {
        const b = new Uint8Array(21);
        const dv = new DataView(b.buffer);
        dv.setInt32(0, parentId, true);
        dv.setUint32(4, nameOff, true);
        dv.setUint32(8, nameLen, true);
        dv.setUint8(12, T_DOUBLE);
        dv.setFloat64(13, val, true);
        pushBody(b);
      } else if (typeof val === "string") {
        const payload = textEncoder.encode(val);
        const hdr = new Uint8Array(17);
        const dv = new DataView(hdr.buffer);
        dv.setInt32(0, parentId, true);
        dv.setUint32(4, nameOff, true);
        dv.setUint32(8, nameLen, true);
        dv.setUint8(12, T_STRING);
        dv.setUint32(13, payload.byteLength, true);
        pushBody(hdr);
        pushBody(payload);
      } else if (val instanceof Uint8Array) {
        const hdr = new Uint8Array(17);
        const dv = new DataView(hdr.buffer);
        dv.setInt32(0, parentId, true);
        dv.setUint32(4, nameOff, true);
        dv.setUint32(8, nameLen, true);
        dv.setUint8(12, T_BYTES);
        dv.setUint32(13, val.byteLength, true);
        pushBody(hdr);
        pushBody(val);
      } else {
        const payload = textEncoder.encode(JSON.stringify(val));
        const hdr = new Uint8Array(17);
        const dv = new DataView(hdr.buffer);
        dv.setInt32(0, parentId, true);
        dv.setUint32(4, nameOff, true);
        dv.setUint32(8, nameLen, true);
        dv.setUint8(12, T_JSON);
        dv.setUint32(13, payload.byteLength, true);
        pushBody(hdr);
        pushBody(payload);
      }
    }

    const out = new Uint8Array(16 + strSize + bodySize);
    const hdv = new DataView(out.buffer);
    out.set(MAGIC, 0);
    hdv.setUint16(4, VERSION, true);
    hdv.setUint16(6, 0, true);
    hdv.setUint32(8, records.length, true);
    hdv.setUint32(12, strSize, true);

    let offset = 16;
    for (const c of strChunks) {
      out.set(c, offset);
      offset += c.byteLength;
    }
    for (const c of bodyChunks) {
      out.set(c, offset);
      offset += c.byteLength;
    }
    return out;
  }

  decode(raw: Uint8Array): AssetRecord[] {
    if (raw.byteLength < 16) throw new Error("Invalid VEAB buffer: too short");
    const dv = new DataView(raw.buffer, raw.byteOffset, raw.byteLength);
    for (let i = 0; i < 4; i++) {
      if (raw[i] !== MAGIC[i]) throw new Error("Unsupported asset binary magic");
    }
    const version = dv.getUint16(4, true);
    if (version !== VERSION) throw new Error(`Unsupported VEAB version: ${version}`);
    const nodeCount = dv.getUint32(8, true);
    const strSize = dv.getUint32(12, true);
    const strStart = 16;
    const strEnd = strStart + strSize;
    if (strEnd > raw.byteLength) throw new Error("Invalid VEAB buffer: truncated string pool");
    const strPool = raw.subarray(strStart, strEnd);

    let pos = strEnd;
    const records: AssetRecord[] = [];
    for (let i = 0; i < nodeCount; i++) {
      const parentId = dv.getInt32(pos, true);
      const nameOff = dv.getUint32(pos + 4, true);
      const nameLen = dv.getUint32(pos + 8, true);
      const valType = dv.getUint8(pos + 12);
      pos += 13;

      const name = textDecoder.decode(strPool.subarray(nameOff, nameOff + nameLen));
      let val: unknown = null;

      switch (valType) {
        case T_NULL:
          val = null;
          break;
        case T_BOOL:
          val = dv.getUint8(pos) !== 0;
          pos += 1;
          break;
        case T_INT: {
          const big = dv.getBigInt64(pos, true);
          pos += 8;
          val =
            big >= BigInt(Number.MIN_SAFE_INTEGER) && big <= BigInt(Number.MAX_SAFE_INTEGER)
              ? Number(big)
              : big;
          break;
        }
        case T_DOUBLE:
          val = dv.getFloat64(pos, true);
          pos += 8;
          break;
        case T_STRING: {
          const len = dv.getUint32(pos, true);
          pos += 4;
          val = textDecoder.decode(raw.subarray(pos, pos + len));
          pos += len;
          break;
        }
        case T_BYTES: {
          const len = dv.getUint32(pos, true);
          pos += 4;
          val = raw.slice(pos, pos + len);
          pos += len;
          break;
        }
        case T_JSON: {
          const len = dv.getUint32(pos, true);
          pos += 4;
          val = JSON.parse(textDecoder.decode(raw.subarray(pos, pos + len)));
          pos += len;
          break;
        }
        default:
          throw new Error(`Unknown VEAB value type: ${valType}`);
      }

      records.push([parentId, name, val]);
    }
    return records;
  }
}

export const DEFAULT_CODEC: AssetCodec = new VeabCodec();
