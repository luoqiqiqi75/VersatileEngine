/**
 * Unified cross-language VE Binary Tree format ("bin" / magic "VEBN" v1).
 *
 * Shared identically by C++ (ve::schema::BinS & ve::Asset), Python (ve.schema "bin" & ve.Asset),
 * and TypeScript/JS (ve.schema "bin" & ve.Asset), with optional transparent RFC 1952 GZIP
 * outer compression and automatic magic-byte detection on import.
 *
 * Pure TypeScript, synchronous, zero external dependencies (works identically in Browser & Node.js).
 */

const textEncoder = new TextEncoder();
const textDecoder = new TextDecoder();

export const BIN_MAGIC = [0x56, 0x45, 0x42, 0x4e] as const; // "VEBN"
export const BIN_VERSION = 1;
export const BIN_HEADER_SIZE = 128;
export const BIN_ENDIAN_LE = 1;
export const BIN_RECORD_SIZE = 40;
export const BIN_FLAG_CHECKSUM = 0x0001;
export const BIN_INVALID_IDX = 0xffffffff;
export const BIN_HASH_THRESHOLD = 12;

export const BIN_NONE = 0;
export const BIN_BOOL = 1;
export const BIN_INT = 2;
export const BIN_DOUBLE = 3;
export const BIN_STRING = 4;
export const BIN_BYTES = 5;
export const BIN_LIST = 6;
export const BIN_DICT = 7;

const MIN_SAFE_BIG = BigInt(Number.MIN_SAFE_INTEGER);
const MAX_SAFE_BIG = BigInt(Number.MAX_SAFE_INTEGER);
const INT64_MIN_BIG = -(1n << 63n);
const INT64_MAX_BIG = (1n << 63n) - 1n;

export function alignUp8(v: number): number {
  return (v + 7) & ~7;
}

export function fnv1a32(buf: Uint8Array): number {
  let h = 0x811c9dc5;
  for (let i = 0; i < buf.byteLength; i++) {
    h = Math.imul(h ^ buf[i], 0x01000193);
  }
  return h >>> 0;
}

export function hashNameNonZero(bytes: Uint8Array): number {
  const h = fnv1a32(bytes);
  return h === 0 ? 1 : h;
}

// ============================================================================
// Self-contained RFC 1952 GZIP / RFC 1951 DEFLATE (Browser + Node, 0 deps)
// ============================================================================

const CRC32_TABLE = (() => {
  const t = new Uint32Array(256);
  for (let i = 0; i < 256; i++) {
    let c = i;
    for (let k = 0; k < 8; k++) {
      c = c & 1 ? 0xedb88320 ^ (c >>> 1) : c >>> 1;
    }
    t[i] = c >>> 0;
  }
  return t;
})();

function crc32(buf: Uint8Array): number {
  let c = 0xffffffff;
  for (let i = 0; i < buf.byteLength; i++) {
    c = CRC32_TABLE[(c ^ buf[i]) & 0xff] ^ (c >>> 8);
  }
  return (c ^ 0xffffffff) >>> 0;
}

export function isGzip(buf: Uint8Array): boolean {
  return buf.byteLength >= 18 && buf[0] === 0x1f && buf[1] === 0x8b && buf[2] === 0x08;
}

const LEN_BASE = [
  3, 4, 5, 6, 7, 8, 9, 10, 11, 13, 15, 17, 19, 23, 27, 31,
  35, 43, 51, 59, 67, 83, 99, 115, 131, 163, 195, 227, 258,
];
const LEN_EXTRA = [
  0, 0, 0, 0, 0, 0, 0, 0, 1, 1, 1, 1, 2, 2, 2, 2,
  3, 3, 3, 3, 4, 4, 4, 4, 5, 5, 5, 5, 0,
];
const DIST_BASE = [
  1, 2, 3, 4, 5, 7, 9, 13, 17, 25, 33, 49, 65, 97, 129, 193,
  257, 385, 513, 769, 1025, 1537, 2049, 3073, 4097, 6145, 8193, 12289, 16385, 24577,
];
const DIST_EXTRA = [
  0, 0, 0, 0, 1, 1, 2, 2, 3, 3, 4, 4, 5, 5, 6, 6,
  7, 7, 8, 8, 9, 9, 10, 10, 11, 11, 12, 12, 13, 13,
];
const CL_ORDER = [16, 17, 18, 0, 8, 7, 9, 6, 10, 5, 11, 4, 12, 3, 13, 2, 14, 1, 15];

class BitReader {
  readonly data: Uint8Array;
  readonly size: number;
  pos = 0;
  bitBuf = 0;
  bitCnt = 0;

  constructor(data: Uint8Array) {
    this.data = data;
    this.size = data.byteLength;
  }

  refill(): void {
    // Keep bitCnt <= 31 strictly so JS 32-bit shifts never wrap!
    while (this.bitCnt < 24 && this.pos < this.size) {
      this.bitBuf |= this.data[this.pos++] << this.bitCnt;
      this.bitCnt += 8;
    }
  }

  readBits(n: number): number {
    if (n === 0) return 0;
    this.refill();
    if (this.bitCnt < n) throw new Error("Truncated GZIP DEFLATE bitstream");
    const out = this.bitBuf & ((1 << n) - 1);
    this.bitBuf >>>= n;
    this.bitCnt -= n;
    return out;
  }

  alignByte(): void {
    const drop = this.bitCnt & 7;
    if (drop > 0) {
      this.bitBuf >>>= drop;
      this.bitCnt -= drop;
    }
  }

  bytePos(): number {
    return this.pos - (this.bitCnt >> 3);
  }
}

class HuffTable {
  private static readonly FAST_BITS = 9;
  private static readonly MAX_BITS = 15;
  readonly fast = new Uint16Array(1 << HuffTable.FAST_BITS);
  readonly count = new Uint16Array(HuffTable.MAX_BITS + 1);
  readonly symbols = new Uint16Array(320);
  maxLen = 0;

  build(lengths: Uint8Array, numSyms: number): void {
    this.fast.fill(0);
    this.count.fill(0);
    this.maxLen = 0;
    for (let i = 0; i < numSyms; i++) {
      const l = lengths[i];
      if (l > HuffTable.MAX_BITS) throw new Error("Invalid Huffman code length");
      if (l > 0) {
        this.count[l]++;
        if (l > this.maxLen) this.maxLen = l;
      }
    }
    if (this.maxLen === 0) return;

    let left = 1;
    for (let l = 1; l <= HuffTable.MAX_BITS; l++) {
      left = (left << 1) - this.count[l];
      if (left < 0) throw new Error("Oversubscribed Huffman tree");
    }

    const offsets = new Uint16Array(HuffTable.MAX_BITS + 1);
    const nextCode = new Uint16Array(HuffTable.MAX_BITS + 1);
    let code = 0;
    for (let l = 1; l <= HuffTable.MAX_BITS; l++) {
      offsets[l] = offsets[l - 1] + this.count[l - 1];
      code = (code + this.count[l - 1]) << 1;
      nextCode[l] = code;
    }

    for (let sym = 0; sym < numSyms; sym++) {
      const l = lengths[sym];
      if (l === 0) continue;
      this.symbols[offsets[l]++] = sym;
      const c = nextCode[l]++;
      if (l <= HuffTable.FAST_BITS) {
        let rev = 0;
        for (let b = 0; b < l; b++) rev = (rev << 1) | ((c >>> b) & 1);
        const entry = (l << 12) | sym;
        const step = 1 << l;
        for (let idx = rev; idx < 1 << HuffTable.FAST_BITS; idx += step) {
          this.fast[idx] = entry;
        }
      }
    }
  }

  decode(br: BitReader): number {
    if (this.maxLen === 0) throw new Error("Empty Huffman table");
    br.refill();
    const f = this.fast[br.bitBuf & ((1 << HuffTable.FAST_BITS) - 1)];
    if (f !== 0) {
      const len = f >>> 12;
      if (br.bitCnt < len) throw new Error("Truncated Huffman symbol");
      br.bitBuf >>>= len;
      br.bitCnt -= len;
      return f & 0x0fff;
    }
    let code = 0;
    let first = 0;
    let index = 0;
    for (let len = 1; len <= this.maxLen; len++) {
      if (br.bitCnt < len) throw new Error("Truncated Huffman code");
      code = (code << 1) | ((br.bitBuf >>> (len - 1)) & 1);
      const cnt = this.count[len];
      if (code - first < cnt) {
        br.bitBuf >>>= len;
        br.bitCnt -= len;
        return this.symbols[index + (code - first)];
      }
      index += cnt;
      first = (first + cnt) << 1;
    }
    throw new Error("Invalid Huffman code");
  }
}

let FIXED_LIT: HuffTable | null = null;
let FIXED_DIST: HuffTable | null = null;

function ensureFixedTables(): [HuffTable, HuffTable] {
  if (!FIXED_LIT || !FIXED_DIST) {
    const ll = new Uint8Array(288);
    for (let i = 0; i <= 143; i++) ll[i] = 8;
    for (let i = 144; i <= 255; i++) ll[i] = 9;
    for (let i = 256; i <= 279; i++) ll[i] = 7;
    for (let i = 280; i <= 287; i++) ll[i] = 8;
    const dl = new Uint8Array(32);
    dl.fill(5);
    FIXED_LIT = new HuffTable();
    FIXED_LIT.build(ll, 288);
    FIXED_DIST = new HuffTable();
    FIXED_DIST.build(dl, 32);
  }
  return [FIXED_LIT, FIXED_DIST];
}

export function gzipDecompress(src: Uint8Array): Uint8Array {
  if (!isGzip(src)) throw new Error("Not a valid GZIP stream");
  const len = src.byteLength;
  const flg = src[3];
  if ((flg & 0xe0) !== 0) throw new Error("Unsupported reserved GZIP flags");

  let pos = 10;
  if (flg & 0x04) {
    if (pos + 2 > len) throw new Error("Truncated GZIP FEXTRA");
    const xlen = src[pos] | (src[pos + 1] << 8);
    pos += 2 + xlen;
  }
  if (flg & 0x08) {
    while (pos < len && src[pos] !== 0) pos++;
    pos++;
  }
  if (flg & 0x10) {
    while (pos < len && src[pos] !== 0) pos++;
    pos++;
  }
  if (flg & 0x02) pos += 2;
  if (pos + 8 > len) throw new Error("Truncated GZIP header/trailer");

  const dvTrailer = new DataView(src.buffer, src.byteOffset + len - 8, 8);
  const expectedCrc = dvTrailer.getUint32(0, true);
  const expectedISize = dvTrailer.getUint32(4, true);

  const initCap =
    expectedISize > 0 && expectedISize <= 256 * 1024 * 1024 ? expectedISize : Math.max(256, len * 2);
  let out = new Uint8Array(initCap);
  let outLen = 0;

  const ensureCap = (extra: number): void => {
    if (outLen + extra <= out.byteLength) return;
    let nextCap = out.byteLength * 2;
    while (nextCap < outLen + extra) nextCap *= 2;
    const grown = new Uint8Array(nextCap);
    grown.set(out.subarray(0, outLen));
    out = grown;
  };

  const br = new BitReader(src.subarray(pos, len - 8));
  let bfinal = 0;

  while (!bfinal) {
    bfinal = br.readBits(1);
    const btype = br.readBits(2);

    if (btype === 0) {
      br.alignByte();
      const blen = br.readBits(16);
      const nlen = br.readBits(16);
      if ((blen ^ 0xffff) !== nlen) throw new Error("Corrupt stored DEFLATE block length");
      const curByte = br.bytePos();
      if (curByte + blen > br.size) throw new Error("Truncated stored DEFLATE block");
      br.pos = curByte + blen;
      br.bitBuf = 0;
      br.bitCnt = 0;
      ensureCap(blen);
      out.set(br.data.subarray(curByte, curByte + blen), outLen);
      outLen += blen;
      continue;
    }

    let litTab: HuffTable;
    let distTab: HuffTable;

    if (btype === 1) {
      [litTab, distTab] = ensureFixedTables();
    } else if (btype === 2) {
      const hlit = br.readBits(5) + 257;
      const hdist = br.readBits(5) + 1;
      const hclen = br.readBits(4) + 4;
      if (hlit > 286 || hdist > 30) throw new Error("Invalid dynamic Huffman counts");

      const clLens = new Uint8Array(19);
      for (let i = 0; i < hclen; i++) clLens[CL_ORDER[i]] = br.readBits(3);
      const clTab = new HuffTable();
      clTab.build(clLens, 19);

      const total = hlit + hdist;
      const lens = new Uint8Array(total);
      let idx = 0;
      while (idx < total) {
        const sym = clTab.decode(br);
        if (sym <= 15) {
          lens[idx++] = sym;
        } else if (sym === 16) {
          if (idx === 0) throw new Error("Invalid repeat length code 16");
          const rep = br.readBits(2) + 3;
          if (idx + rep > total) throw new Error("Overflow in repeat code 16");
          const prev = lens[idx - 1];
          for (let k = 0; k < rep; k++) lens[idx++] = prev;
        } else if (sym === 17) {
          const rep = br.readBits(3) + 3;
          if (idx + rep > total) throw new Error("Overflow in repeat code 17");
          idx += rep;
        } else if (sym === 18) {
          const rep = br.readBits(7) + 11;
          if (idx + rep > total) throw new Error("Overflow in repeat code 18");
          idx += rep;
        } else {
          throw new Error("Invalid code-length Huffman symbol");
        }
      }
      if (lens[256] === 0) throw new Error("Missing end-of-block symbol in dynamic Huffman tree");
      litTab = new HuffTable();
      litTab.build(lens.subarray(0, hlit), hlit);
      distTab = new HuffTable();
      distTab.build(lens.subarray(hlit, total), hdist);
    } else {
      throw new Error("Invalid DEFLATE block type 3");
    }

    while (true) {
      const sym = litTab.decode(br);
      if (sym < 256) {
        ensureCap(1);
        out[outLen++] = sym;
      } else if (sym === 256) {
        break;
      } else {
        const lIdx = sym - 257;
        if (lIdx >= 29) throw new Error("Invalid match length symbol");
        const matchLen = LEN_BASE[lIdx] + br.readBits(LEN_EXTRA[lIdx]);
        const dSym = distTab.decode(br);
        if (dSym >= 30) throw new Error("Invalid match distance symbol");
        const matchDist = DIST_BASE[dSym] + br.readBits(DIST_EXTRA[dSym]);
        if (matchDist === 0 || matchDist > outLen) throw new Error("Invalid LZ77 back-reference distance");

        ensureCap(matchLen);
        const startOff = outLen - matchDist;
        if (matchDist >= matchLen) {
          out.copyWithin(outLen, startOff, startOff + matchLen);
          outLen += matchLen;
        } else {
          for (let k = 0; k < matchLen; k++) {
            out[outLen++] = out[startOff + k];
          }
        }
      }
    }
  }

  const result = outLen === out.byteLength ? out : out.subarray(0, outLen);
  const actualCrc = crc32(result);
  const actualISize = outLen >>> 0;
  if (actualCrc !== expectedCrc || actualISize !== expectedISize) {
    throw new Error("GZIP CRC32 or ISIZE verification failed");
  }
  return result;
}

export function gzipCompress(src: Uint8Array): Uint8Array {
  const len = src.byteLength;
  let out = new Uint8Array(Math.max(128, (len >>> 1) + 64));
  let outPos = 0;
  let bitBuf = 0;
  let bitCnt = 0;

  const ensureOut = (extra: number): void => {
    if (outPos + extra <= out.byteLength) return;
    let next = out.byteLength * 2;
    while (next < outPos + extra) next *= 2;
    const grown = new Uint8Array(next);
    grown.set(out.subarray(0, outPos));
    out = grown;
  };

  // 10-byte RFC 1952 GZIP header
  out.set([0x1f, 0x8b, 0x08, 0x00, 0, 0, 0, 0, 0x00, 0xff], 0);
  outPos = 10;

  const writeBits = (val: number, n: number): void => {
    bitBuf |= (val & ((1 << n) - 1)) << bitCnt;
    bitCnt += n;
    if (bitCnt >= 8) {
      ensureOut(4);
      while (bitCnt >= 8) {
        out[outPos++] = bitBuf & 0xff;
        bitBuf >>>= 8;
        bitCnt -= 8;
      }
    }
  };

  const writeHuffMSB = (code: number, n: number): void => {
    let rev = 0;
    for (let b = 0; b < n; b++) rev = (rev << 1) | ((code >>> b) & 1);
    writeBits(rev, n);
  };

  const emitFixedLitLen = (sym: number): void => {
    if (sym <= 143) writeHuffMSB(0x30 + sym, 8);
    else if (sym <= 255) writeHuffMSB(0x190 + (sym - 144), 9);
    else if (sym <= 279) writeHuffMSB(sym - 256, 7);
    else writeHuffMSB(0xc0 + (sym - 280), 8);
  };

  // Single BFINAL=1, BTYPE=01 (Fixed Huffman) block
  writeBits(1, 1);
  writeBits(1, 2);

  const HASH_BITS = 15;
  const HASH_SIZE = 1 << HASH_BITS;
  const WIN_SIZE = 32768;
  const WIN_MASK = WIN_SIZE - 1;

  const head = new Int32Array(HASH_SIZE).fill(-1);
  const prev = new Int32Array(WIN_SIZE).fill(-1);

  const hash4 = (p: number): number => {
    const v = src[p] | (src[p + 1] << 8) | (src[p + 2] << 16) | (src[p + 3] << 24);
    return Math.imul(v, 0x1e35a7bd) >>> (32 - HASH_BITS);
  };

  let i = 0;
  while (i < len) {
    let bestLen = 0;
    let bestDist = 0;

    if (i + 4 <= len) {
      const h = hash4(i);
      let cand = head[h];
      prev[i & WIN_MASK] = cand;
      head[h] = i;

      let chain = 0;
      const maxLen = Math.min(258, len - i);
      while (cand >= 0 && chain < 32) {
        const dist = i - cand;
        if (dist > WIN_SIZE) break;
        if (
          src[cand + bestLen] === src[i + bestLen] &&
          src[cand] === src[i] &&
          src[cand + 1] === src[i + 1] &&
          src[cand + 2] === src[i + 2] &&
          src[cand + 3] === src[i + 3]
        ) {
          let mlen = 4;
          while (mlen < maxLen && src[cand + mlen] === src[i + mlen]) mlen++;
          if (mlen > bestLen) {
            bestLen = mlen;
            bestDist = dist;
            if (mlen === maxLen) break;
          }
        }
        cand = prev[cand & WIN_MASK];
        chain++;
      }
    }

    if (bestLen >= 4) {
      let lSym = 285;
      let lEb = 0;
      let lEv = 0;
      if (bestLen !== 258) {
        for (let k = 27; k >= 0; k--) {
          if (bestLen >= LEN_BASE[k]) {
            lSym = 257 + k;
            lEb = LEN_EXTRA[k];
            lEv = bestLen - LEN_BASE[k];
            break;
          }
        }
      }
      let dSym = 0;
      let dEb = 0;
      let dEv = 0;
      for (let k = 29; k >= 0; k--) {
        if (bestDist >= DIST_BASE[k]) {
          dSym = k;
          dEb = DIST_EXTRA[k];
          dEv = bestDist - DIST_BASE[k];
          break;
        }
      }

      emitFixedLitLen(lSym);
      if (lEb > 0) writeBits(lEv, lEb);
      writeHuffMSB(dSym, 5);
      if (dEb > 0) writeBits(dEv, dEb);

      const endStep = i + bestLen;
      i++;
      while (i < endStep) {
        if (i + 4 <= len) {
          const h = hash4(i);
          prev[i & WIN_MASK] = head[h];
          head[h] = i;
        }
        i++;
      }
    } else {
      emitFixedLitLen(src[i]);
      i++;
    }
  }

  emitFixedLitLen(256);
  if (bitCnt > 0) {
    ensureOut(1);
    out[outPos++] = bitBuf & 0xff;
    bitBuf = 0;
    bitCnt = 0;
  }

  ensureOut(8);
  const dv = new DataView(out.buffer, outPos, 8);
  dv.setUint32(0, crc32(src), true);
  dv.setUint32(4, len >>> 0, true);
  outPos += 8;

  return out.slice(0, outPos);
}

// ============================================================================
// Minimal zero-dependency MessagePack codec for Var payloads (matches C++ bin.cpp)
// ============================================================================

export function mpEncode(val: unknown): Uint8Array {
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
    if (!Object.is(val, -0) && Number.isInteger(val) && Number.isSafeInteger(val)) {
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

export function mpUnpack(buf: Uint8Array, dv: DataView, pos: number): [unknown, number] {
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
      return [big <= MAX_SAFE_BIG ? Number(big) : big, pos + 8];
    }
    case 0xd0:
      return [dv.getInt8(pos), pos + 1];
    case 0xd1:
      return [dv.getInt16(pos, false), pos + 2];
    case 0xd2:
      return [dv.getInt32(pos, false), pos + 4];
    case 0xd3: {
      const big = dv.getBigInt64(pos, false);
      return [big >= MIN_SAFE_BIG && big <= MAX_SAFE_BIG ? Number(big) : big, pos + 8];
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
// Unified VEBN v1 Encoder & Decoder
// ============================================================================

export interface BinEncodeOptions {
  autoIgnore?: boolean;
  compress?: boolean;
  checksum?: boolean;
}

export interface DecodedBinRecord {
  name: string;
  value: unknown;
  childStart: number;
  childCount: number;
}

export function encodeBinTree<N>(
  root: N,
  getName: (n: N) => string,
  getVal: (n: N) => unknown,
  getChildren: (n: N) => readonly N[],
  opts: BinEncodeOptions = {}
): Uint8Array {
  const autoIgnore = opts.autoIgnore ?? false;
  const compress = opts.compress ?? false;
  const checksum = opts.checksum ?? false;

  const strChunks: Uint8Array[] = [];
  let strSize = 0;
  const nameCache = new Map<string, [number, number, number]>();
  nameCache.set("", [0, 0, 1]);

  const internName = (nm: string): [number, number, number] => {
    const cached = nameCache.get(nm);
    if (cached !== undefined) return cached;
    const enc = textEncoder.encode(nm);
    const entry: [number, number, number] = [strSize, enc.byteLength, hashNameNonZero(enc)];
    nameCache.set(nm, entry);
    strChunks.push(enc);
    strSize += enc.byteLength;
    return entry;
  };

  const payChunks: Uint8Array[] = [];
  let paySize = 0;
  const pushPayloadWithLen = (bytes: Uint8Array): number => {
    const off = paySize;
    const lenBuf = new Uint8Array(4);
    new DataView(lenBuf.buffer).setUint32(0, bytes.byteLength, true);
    payChunks.push(lenBuf);
    paySize += 4;
    if (bytes.byteLength > 0) {
      payChunks.push(bytes);
      paySize += bytes.byteLength;
    }
    return off;
  };

  // BFS allocation guarantees contiguous direct children in nodes[]
  const bfsNodes: N[] = [root];
  const bfsParents: number[] = [BIN_INVALID_IDX];
  const childStarts: number[] = [];
  const childLists: N[][] = [];

  for (let curId = 0; curId < bfsNodes.length; curId++) {
    const curNode = bfsNodes[curId];
    const rawCh = getChildren(curNode);
    const ch: N[] = [];
    for (let i = 0; i < rawCh.length; i++) {
      const c = rawCh[i];
      if (autoIgnore && getName(c).startsWith("_")) continue;
      ch.push(c);
    }
    const chStart = ch.length > 0 ? bfsNodes.length : 0;
    childStarts.push(chStart);
    childLists.push(ch);
    for (let i = 0; i < ch.length; i++) {
      bfsNodes.push(ch[i]);
      bfsParents.push(curId);
    }
  }

  const nodeCount = bfsNodes.length;
  const recordsBuf = new Uint8Array(nodeCount * BIN_RECORD_SIZE);
  const recDv = new DataView(recordsBuf.buffer);

  const hashHashes: number[] = [];
  const hashIndices: number[] = [];

  for (let nid = 0; nid < nodeCount; nid++) {
    const nodeObj = bfsNodes[nid];
    const parentId = bfsParents[nid];
    const chStart = childStarts[nid];
    const ch = childLists[nid];
    const chCount = ch.length;

    const [nameOff, nameLen] = internName(getName(nodeObj));
    const v = getVal(nodeObj);

    const recOff = nid * BIN_RECORD_SIZE;
    let valType = BIN_NONE;

    if (v === null || v === undefined) {
      valType = BIN_NONE;
      recDv.setBigUint64(recOff + 32, 0n, true);
    } else if (typeof v === "boolean") {
      valType = BIN_BOOL;
      recDv.setBigUint64(recOff + 32, v ? 1n : 0n, true);
    } else if (typeof v === "bigint") {
      if (v >= INT64_MIN_BIG && v <= INT64_MAX_BIG) {
        valType = BIN_INT;
        recDv.setBigInt64(recOff + 32, v, true);
      } else {
        valType = BIN_STRING;
        const off = pushPayloadWithLen(textEncoder.encode(v.toString()));
        recDv.setBigUint64(recOff + 32, BigInt(off), true);
      }
    } else if (typeof v === "number") {
      if (!Object.is(v, -0) && Number.isInteger(v) && Number.isSafeInteger(v)) {
        valType = BIN_INT;
        recDv.setBigInt64(recOff + 32, BigInt(v), true);
      } else {
        valType = BIN_DOUBLE;
        recDv.setFloat64(recOff + 32, v, true);
      }
    } else if (typeof v === "string") {
      valType = BIN_STRING;
      const off = pushPayloadWithLen(textEncoder.encode(v));
      recDv.setBigUint64(recOff + 32, BigInt(off), true);
    } else if (v instanceof Uint8Array) {
      valType = BIN_BYTES;
      const off = pushPayloadWithLen(v);
      recDv.setBigUint64(recOff + 32, BigInt(off), true);
    } else if (Array.isArray(v)) {
      valType = BIN_LIST;
      const off = pushPayloadWithLen(mpEncode(v));
      recDv.setBigUint64(recOff + 32, BigInt(off), true);
    } else if (typeof v === "object") {
      valType = BIN_DICT;
      const off = pushPayloadWithLen(mpEncode(v));
      recDv.setBigUint64(recOff + 32, BigInt(off), true);
    } else {
      valType = BIN_STRING;
      const off = pushPayloadWithLen(textEncoder.encode(String(v)));
      recDv.setBigUint64(recOff + 32, BigInt(off), true);
    }

    let hashOff = BIN_INVALID_IDX;
    let hashPow2 = 0;

    if (chCount > BIN_HASH_THRESHOLD) {
      const namedHashes: number[] = [];
      const namedTargets: number[] = [];
      for (let i = 0; i < chCount; i++) {
        const cnm = getName(ch[i]);
        if (cnm.length > 0) {
          const [, , h] = internName(cnm);
          namedHashes.push(h);
          namedTargets.push(chStart + i);
        }
      }
      const namedCount = namedHashes.length;
      if (namedCount > 0) {
        let pow2 = 5;
        while (pow2 < 30 && 2 ** pow2 < namedCount * 2) pow2++;
        const cap = 1 << pow2;
        const mask = cap - 1;
        const tableOff = hashHashes.length;
        for (let s = 0; s < cap; s++) {
          hashHashes.push(0);
          hashIndices.push(0);
        }
        for (let i = 0; i < namedCount; i++) {
          const h = namedHashes[i];
          let slot = h & mask;
          while (hashHashes[tableOff + slot] !== 0) {
            slot = (slot + 1) & mask;
          }
          hashHashes[tableOff + slot] = h;
          hashIndices[tableOff + slot] = namedTargets[i];
        }
        hashOff = tableOff;
        hashPow2 = pow2;
      }
    }

    recDv.setUint32(recOff + 0, nid, true);
    recDv.setUint32(recOff + 4, parentId, true);
    recDv.setUint32(recOff + 8, nameOff, true);
    recDv.setUint32(recOff + 12, nameLen, true);
    recDv.setUint32(recOff + 16, chStart, true);
    recDv.setUint32(recOff + 20, chCount, true);
    recDv.setUint32(recOff + 24, hashOff, true);
    recDv.setUint8(recOff + 28, valType);
    recDv.setUint8(recOff + 29, 0);
    recDv.setUint16(recOff + 30, hashPow2, true);
  }

  const nodesBytes = recordsBuf.byteLength;
  const hashEntryCount = hashHashes.length;
  const hashTableOff = alignUp8(BIN_HEADER_SIZE + nodesBytes);
  const hashBytes = hashEntryCount * 8;
  const strOff = alignUp8(hashTableOff + hashBytes);
  const payOff = alignUp8(strOff + strSize);
  const totalSize = alignUp8(payOff + paySize);

  const image = new Uint8Array(totalSize);
  const imgDv = new DataView(image.buffer);

  image.set(recordsBuf, BIN_HEADER_SIZE);

  for (let i = 0; i < hashEntryCount; i++) {
    const off = hashTableOff + i * 8;
    imgDv.setUint32(off, hashHashes[i], true);
    imgDv.setUint32(off + 4, hashIndices[i], true);
  }

  let sCursor = strOff;
  for (const chunk of strChunks) {
    image.set(chunk, sCursor);
    sCursor += chunk.byteLength;
  }

  let pCursor = payOff;
  for (const chunk of payChunks) {
    image.set(chunk, pCursor);
    pCursor += chunk.byteLength;
  }

  const flags = checksum ? BIN_FLAG_CHECKSUM : 0;
  const csum = checksum ? fnv1a32(image.subarray(BIN_HEADER_SIZE, totalSize)) : 0;

  image.set(BIN_MAGIC, 0);
  imgDv.setUint16(4, BIN_VERSION, true);
  imgDv.setUint16(6, BIN_HEADER_SIZE, true);
  imgDv.setUint8(8, BIN_ENDIAN_LE);
  imgDv.setUint8(9, BIN_RECORD_SIZE);
  imgDv.setUint16(10, flags, true);
  imgDv.setUint32(12, csum, true);
  imgDv.setBigUint64(16, BigInt(totalSize), true);
  imgDv.setUint32(24, nodeCount, true);
  imgDv.setUint32(28, hashEntryCount, true);
  imgDv.setBigUint64(32, BigInt(hashTableOff), true);
  imgDv.setBigUint64(40, BigInt(strOff), true);
  imgDv.setBigUint64(48, BigInt(strSize), true);
  imgDv.setBigUint64(56, BigInt(payOff), true);
  imgDv.setBigUint64(64, BigInt(paySize), true);

  return compress ? gzipCompress(image) : image;
}

export function decodeBinRecords(input: Uint8Array | ArrayBuffer): DecodedBinRecord[] {
  let raw = input instanceof Uint8Array ? input : new Uint8Array(input);
  if (raw.byteLength === 0) throw new Error("Empty VE bin buffer");
  if (isGzip(raw)) {
    raw = gzipDecompress(raw);
  }
  const size = raw.byteLength;
  if (size < BIN_HEADER_SIZE) {
    throw new Error("Invalid VEBN buffer: smaller than 128-byte header");
  }

  const dv = new DataView(raw.buffer, raw.byteOffset, raw.byteLength);
  for (let i = 0; i < 4; i++) {
    if (raw[i] !== BIN_MAGIC[i]) throw new Error("Invalid VEBN magic");
  }
  const version = dv.getUint16(4, true);
  const headerSize = dv.getUint16(6, true);
  const endian = dv.getUint8(8);
  const recordSize = dv.getUint8(9);
  const flags = dv.getUint16(10, true);
  const expectedChecksum = dv.getUint32(12, true);
  const fileSize = Number(dv.getBigUint64(16, true));
  const nodeCount = dv.getUint32(24, true);
  const hashEntryCount = dv.getUint32(28, true);
  const hashTableOff = Number(dv.getBigUint64(32, true));
  const strOff = Number(dv.getBigUint64(40, true));
  const strSize = Number(dv.getBigUint64(48, true));
  const payOff = Number(dv.getBigUint64(56, true));
  const paySize = Number(dv.getBigUint64(64, true));

  if (version !== BIN_VERSION || headerSize !== BIN_HEADER_SIZE) {
    throw new Error(`Unsupported VEBN version/header: v${version} (${headerSize}B)`);
  }
  if (endian !== BIN_ENDIAN_LE || recordSize !== BIN_RECORD_SIZE) {
    throw new Error(`Unsupported VEBN endian/record_size: endian=${endian} rec=${recordSize}`);
  }
  if (fileSize !== size || nodeCount === 0) {
    throw new Error("Truncated or mismatched VEBN file_size / node_count");
  }

  const nodesEnd = BIN_HEADER_SIZE + nodeCount * BIN_RECORD_SIZE;
  if (nodesEnd > fileSize) throw new Error("VEBN node records exceed file bounds");
  if ((hashTableOff & 7) !== 0 || hashTableOff < nodesEnd || hashTableOff > fileSize) {
    throw new Error("Invalid VEBN hash_table_off");
  }
  const hashEnd = hashTableOff + hashEntryCount * 8;
  if (hashEnd > fileSize) throw new Error("VEBN hash table exceeds file bounds");
  if ((strOff & 7) !== 0 || strOff < hashEnd || strOff + strSize > fileSize) {
    throw new Error("Invalid VEBN string pool bounds");
  }
  if ((payOff & 7) !== 0 || payOff < strOff + strSize || payOff + paySize > fileSize) {
    throw new Error("Invalid VEBN payload pool bounds");
  }

  if (flags & BIN_FLAG_CHECKSUM) {
    const actualChecksum = fnv1a32(raw.subarray(BIN_HEADER_SIZE, fileSize));
    if (actualChecksum !== expectedChecksum) {
      throw new Error("VEBN FNV-1a checksum mismatch");
    }
  }

  const strPool = raw.subarray(strOff, strOff + strSize);
  const payPool = raw.subarray(payOff, payOff + paySize);
  const payDv = new DataView(payPool.buffer, payPool.byteOffset, payPool.byteLength);
  const nameCache = new Map<number, string>();

  const out: DecodedBinRecord[] = new Array(nodeCount);

  for (let expectedId = 0; expectedId < nodeCount; expectedId++) {
    const recOff = BIN_HEADER_SIZE + expectedId * BIN_RECORD_SIZE;
    const selfId = dv.getUint32(recOff + 0, true);
    const parentId = dv.getUint32(recOff + 4, true);
    const nameOff = dv.getUint32(recOff + 8, true);
    const nameLen = dv.getUint32(recOff + 12, true);
    const childStart = dv.getUint32(recOff + 16, true);
    const childCount = dv.getUint32(recOff + 20, true);
    const valType = dv.getUint8(recOff + 28);

    if (selfId !== expectedId) throw new Error("Corrupt VEBN record self_id");
    if (expectedId === 0 && parentId !== BIN_INVALID_IDX) {
      throw new Error("Corrupt VEBN root parent_id");
    }
    if (childCount > 0 && (childStart <= expectedId || childStart + childCount > nodeCount)) {
      throw new Error("Corrupt VEBN child range");
    }

    let name = "";
    if (nameLen > 0) {
      if (nameOff + nameLen > strSize) throw new Error("Corrupt VEBN name offset");
      let cached = nameCache.get(nameOff);
      if (cached === undefined) {
        cached = textDecoder.decode(strPool.subarray(nameOff, nameOff + nameLen));
        nameCache.set(nameOff, cached);
      }
      name = cached;
    }

    let value: unknown = null;
    switch (valType) {
      case BIN_NONE:
        value = null;
        break;
      case BIN_BOOL:
        value = dv.getBigUint64(recOff + 32, true) !== 0n;
        break;
      case BIN_INT: {
        const big = dv.getBigInt64(recOff + 32, true);
        value = big >= MIN_SAFE_BIG && big <= MAX_SAFE_BIG ? Number(big) : big;
        break;
      }
      case BIN_DOUBLE:
        value = dv.getFloat64(recOff + 32, true);
        break;
      case BIN_STRING: {
        const pOff = Number(dv.getBigUint64(recOff + 32, true));
        if (pOff + 4 > paySize) throw new Error("Corrupt VEBN string payload");
        const slen = payDv.getUint32(pOff, true);
        if (pOff + 4 + slen > paySize) throw new Error("Truncated VEBN string payload");
        value = textDecoder.decode(payPool.subarray(pOff + 4, pOff + 4 + slen));
        break;
      }
      case BIN_BYTES: {
        const pOff = Number(dv.getBigUint64(recOff + 32, true));
        if (pOff + 4 > paySize) throw new Error("Corrupt VEBN bytes payload");
        const blen = payDv.getUint32(pOff, true);
        if (pOff + 4 + blen > paySize) throw new Error("Truncated VEBN bytes payload");
        value = payPool.slice(pOff + 4, pOff + 4 + blen);
        break;
      }
      case BIN_LIST:
      case BIN_DICT: {
        const pOff = Number(dv.getBigUint64(recOff + 32, true));
        if (pOff + 4 > paySize) throw new Error("Corrupt VEBN container payload");
        const mlen = payDv.getUint32(pOff, true);
        if (pOff + 4 + mlen > paySize) throw new Error("Truncated VEBN container payload");
        const sub = payPool.subarray(pOff + 4, pOff + 4 + mlen);
        const subDv = new DataView(sub.buffer, sub.byteOffset, sub.byteLength);
        [value] = mpUnpack(sub, subDv, 0);
        break;
      }
      default:
        throw new Error(`Unknown VEBN value type: ${valType}`);
    }

    out[expectedId] = { name, value, childStart, childCount };
  }

  return out;
}
