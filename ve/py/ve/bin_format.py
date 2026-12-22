"""Unified cross-language VE Binary Tree format ("bin" / magic "VEBN" v1).

Shared identically by C++ (ve::schema::BinS & ve::Asset), Python (ve.schema "bin" & ve.Asset),
and TypeScript/JS (ve.schema "bin" & ve.Asset), with optional transparent RFC 1952 GZIP
outer compression and automatic magic-byte detection on import.

Layout (little-endian, 8-byte aligned, zero pointers):
  - BinHeader (128 B): magic="VEBN", version=1, header_size=128, endian=1, record_size=40, ...
  - BinNodeRecord[node_count] (40 B each, BFS order -> contiguous direct children)
  - BinHashEntry[hash_entry_count] (8 B each, FNV-1a32 open addressing for >12 children)
  - StringPool (deduplicated UTF-8 node names, 8-byte aligned)
  - PayloadPool (UTF-8 strings, raw bytes, MessagePack LIST/DICT payloads, 8-byte aligned)
"""

from __future__ import annotations

from collections import deque
import gzip
import struct
from typing import Any, Callable, Dict, List, Sequence, Tuple, Union

BIN_MAGIC = b"VEBN"
BIN_VERSION = 1
BIN_HEADER_SIZE = 128
BIN_ENDIAN_LE = 1
BIN_RECORD_SIZE = 40
BIN_FLAG_CHECKSUM = 0x0001
BIN_INVALID_IDX = 0xFFFFFFFF
BIN_HASH_THRESHOLD = 12

BIN_NONE = 0
BIN_BOOL = 1
BIN_INT = 2
BIN_DOUBLE = 3
BIN_STRING = 4
BIN_BYTES = 5
BIN_LIST = 6
BIN_DICT = 7

_HDR_STRUCT = struct.Struct("<4sHHBBHIQIIQQQQQ56s")
_REC_STRUCT = struct.Struct("<IIIIIIIBBHQ")
_HASH_STRUCT = struct.Struct("<II")
_U32_STRUCT = struct.Struct("<I")
_I64_AS_U64 = struct.Struct("<q")
_U64_STRUCT = struct.Struct("<Q")
_F64_STRUCT = struct.Struct("<d")

_INT64_MIN = -(1 << 63)
_INT64_MAX = (1 << 63) - 1


def is_gzip(raw: Union[bytes, bytearray, memoryview]) -> bool:
    return len(raw) >= 18 and raw[0] == 0x1F and raw[1] == 0x8B and raw[2] == 0x08


def align_up8(v: int) -> int:
    return (v + 7) & ~7


def fnv1a32(data: Union[bytes, bytearray, memoryview]) -> int:
    h = 2166136261
    for b in data:
        h = ((h ^ b) * 16777619) & 0xFFFFFFFF
    return h


def hash_name_non_zero(name_bytes: bytes) -> int:
    h = fnv1a32(name_bytes)
    return 1 if h == 0 else h


# ============================================================================
# Minimal zero-dependency MessagePack codec for Var payloads (matches C++ bin.cpp)
# ============================================================================


def mp_pack(val: Any, out: bytearray) -> None:
    if val is None:
        out.append(0xC0)
    elif type(val) is bool:
        out.append(0xC3 if val else 0xC2)
    elif isinstance(val, int):
        if 0 <= val <= 0x7F:
            out.append(val)
        elif -32 <= val < 0:
            out.append(val & 0xFF)
        elif 0 <= val <= 0xFF:
            out.extend(struct.pack(">BB", 0xCC, val))
        elif 0 <= val <= 0xFFFF:
            out.extend(struct.pack(">BH", 0xCD, val))
        elif 0 <= val <= 0xFFFFFFFF:
            out.extend(struct.pack(">BI", 0xCE, val))
        elif 0 <= val <= 0xFFFFFFFFFFFFFFFF:
            out.extend(struct.pack(">BQ", 0xCF, val))
        elif -128 <= val < 0:
            out.extend(struct.pack(">Bb", 0xD0, val))
        elif -32768 <= val < 0:
            out.extend(struct.pack(">Bh", 0xD1, val))
        elif -2147483648 <= val < 0:
            out.extend(struct.pack(">Bi", 0xD2, val))
        elif _INT64_MIN <= val < 0:
            out.extend(struct.pack(">Bq", 0xD3, val))
        else:
            mp_pack(str(val), out)
    elif isinstance(val, float):
        out.extend(struct.pack(">Bd", 0xCB, val))
    elif isinstance(val, str):
        b = val.encode("utf-8")
        n = len(b)
        if n <= 31:
            out.append(0xA0 | n)
        elif n <= 0xFF:
            out.extend(struct.pack(">BB", 0xD9, n))
        elif n <= 0xFFFF:
            out.extend(struct.pack(">BH", 0xDA, n))
        else:
            out.extend(struct.pack(">BI", 0xDB, n))
        out.extend(b)
    elif isinstance(val, (bytes, bytearray, memoryview)):
        b = bytes(val)
        n = len(b)
        if n <= 0xFF:
            out.extend(struct.pack(">BB", 0xC4, n))
        elif n <= 0xFFFF:
            out.extend(struct.pack(">BH", 0xC5, n))
        else:
            out.extend(struct.pack(">BI", 0xC6, n))
        out.extend(b)
    elif isinstance(val, (list, tuple)):
        n = len(val)
        if n <= 15:
            out.append(0x90 | n)
        elif n <= 0xFFFF:
            out.extend(struct.pack(">BH", 0xDC, n))
        else:
            out.extend(struct.pack(">BI", 0xDD, n))
        for item in val:
            mp_pack(item, out)
    elif isinstance(val, dict):
        n = len(val)
        if n <= 15:
            out.append(0x80 | n)
        elif n <= 0xFFFF:
            out.extend(struct.pack(">BH", 0xDE, n))
        else:
            out.extend(struct.pack(">BI", 0xDF, n))
        for k, v in val.items():
            mp_pack(str(k), out)
            mp_pack(v, out)
    else:
        mp_pack(str(val), out)


def mp_unpack(buf: memoryview, pos: int) -> Tuple[Any, int]:
    b = buf[pos]
    pos += 1
    if b <= 0x7F:
        return b, pos
    if b >= 0xE0:
        return b - 256, pos
    if 0x80 <= b <= 0x8F:
        return _mp_unpack_map(buf, pos, b & 0x0F)
    if 0x90 <= b <= 0x9F:
        return _mp_unpack_array(buf, pos, b & 0x0F)
    if 0xA0 <= b <= 0xBF:
        n = b & 0x1F
        return bytes(buf[pos : pos + n]).decode("utf-8"), pos + n
    if b == 0xC0:
        return None, pos
    if b == 0xC2:
        return False, pos
    if b == 0xC3:
        return True, pos
    if b == 0xC4:
        n = buf[pos]
        return bytes(buf[pos + 1 : pos + 1 + n]), pos + 1 + n
    if b == 0xC5:
        (n,) = struct.unpack_from(">H", buf, pos)
        return bytes(buf[pos + 2 : pos + 2 + n]), pos + 2 + n
    if b == 0xC6:
        (n,) = struct.unpack_from(">I", buf, pos)
        return bytes(buf[pos + 4 : pos + 4 + n]), pos + 4 + n
    if b == 0xCA:
        (v,) = struct.unpack_from(">f", buf, pos)
        return v, pos + 4
    if b == 0xCB:
        (v,) = struct.unpack_from(">d", buf, pos)
        return v, pos + 8
    if b == 0xCC:
        return buf[pos], pos + 1
    if b == 0xCD:
        (v,) = struct.unpack_from(">H", buf, pos)
        return v, pos + 2
    if b == 0xCE:
        (v,) = struct.unpack_from(">I", buf, pos)
        return v, pos + 4
    if b == 0xCF:
        (v,) = struct.unpack_from(">Q", buf, pos)
        return v, pos + 8
    if b == 0xD0:
        (v,) = struct.unpack_from(">b", buf, pos)
        return v, pos + 1
    if b == 0xD1:
        (v,) = struct.unpack_from(">h", buf, pos)
        return v, pos + 2
    if b == 0xD2:
        (v,) = struct.unpack_from(">i", buf, pos)
        return v, pos + 4
    if b == 0xD3:
        (v,) = struct.unpack_from(">q", buf, pos)
        return v, pos + 8
    if b == 0xD9:
        n = buf[pos]
        return bytes(buf[pos + 1 : pos + 1 + n]).decode("utf-8"), pos + 1 + n
    if b == 0xDA:
        (n,) = struct.unpack_from(">H", buf, pos)
        return bytes(buf[pos + 2 : pos + 2 + n]).decode("utf-8"), pos + 2 + n
    if b == 0xDB:
        (n,) = struct.unpack_from(">I", buf, pos)
        return bytes(buf[pos + 4 : pos + 4 + n]).decode("utf-8"), pos + 4 + n
    if b == 0xDC:
        (n,) = struct.unpack_from(">H", buf, pos)
        return _mp_unpack_array(buf, pos + 2, n)
    if b == 0xDD:
        (n,) = struct.unpack_from(">I", buf, pos)
        return _mp_unpack_array(buf, pos + 4, n)
    if b == 0xDE:
        (n,) = struct.unpack_from(">H", buf, pos)
        return _mp_unpack_map(buf, pos + 2, n)
    if b == 0xDF:
        (n,) = struct.unpack_from(">I", buf, pos)
        return _mp_unpack_map(buf, pos + 4, n)
    raise ValueError(f"Unsupported MessagePack tag: 0x{b:02x}")


def _mp_unpack_array(buf: memoryview, pos: int, count: int) -> Tuple[List[Any], int]:
    out: List[Any] = []
    for _ in range(count):
        v, pos = mp_unpack(buf, pos)
        out.append(v)
    return out, pos


def _mp_unpack_map(buf: memoryview, pos: int, count: int) -> Tuple[Dict[str, Any], int]:
    out: Dict[str, Any] = {}
    for _ in range(count):
        k, pos = mp_unpack(buf, pos)
        v, pos = mp_unpack(buf, pos)
        out[str(k)] = v
    return out, pos


# ============================================================================
# Unified VEBN v1 Encoder & Decoder
# ============================================================================


def encode_bin_tree(
    root: Any,
    get_name: Callable[[Any], str],
    get_val: Callable[[Any], Any],
    get_children: Callable[[Any], Sequence[Any]],
    *,
    auto_ignore: bool = False,
    compress: bool = False,
    checksum: bool = False,
) -> bytes:
    """Encode any VE node tree (Data or Asset) into a bit-exact VEBN v1 binary image."""
    string_pool = bytearray()
    payload_pool = bytearray()
    # name -> (offset, byte_len, non_zero_fnv1a32)
    name_cache: Dict[str, Tuple[int, int, int]] = {"": (0, 0, 1)}

    def intern_name(nm: str) -> Tuple[int, int, int]:
        cached = name_cache.get(nm)
        if cached is not None:
            return cached
        enc = nm.encode("utf-8")
        off = len(string_pool)
        string_pool.extend(enc)
        entry = (off, len(enc), hash_name_non_zero(enc))
        name_cache[nm] = entry
        return entry

    def encode_val(v: Any) -> Tuple[int, int]:
        if v is None:
            return BIN_NONE, 0
        if type(v) is bool:
            return BIN_BOOL, (1 if v else 0)
        if isinstance(v, int):
            if _INT64_MIN <= v <= _INT64_MAX:
                return BIN_INT, (v & 0xFFFFFFFFFFFFFFFF)
            s_bytes = str(v).encode("utf-8")
            off = len(payload_pool)
            payload_pool.extend(_U32_STRUCT.pack(len(s_bytes)))
            payload_pool.extend(s_bytes)
            return BIN_STRING, off
        if isinstance(v, float):
            (bits,) = _U64_STRUCT.unpack(_F64_STRUCT.pack(v))
            return BIN_DOUBLE, bits
        if isinstance(v, str):
            s_bytes = v.encode("utf-8")
            off = len(payload_pool)
            payload_pool.extend(_U32_STRUCT.pack(len(s_bytes)))
            payload_pool.extend(s_bytes)
            return BIN_STRING, off
        if isinstance(v, (bytes, bytearray, memoryview)):
            b = bytes(v)
            off = len(payload_pool)
            payload_pool.extend(_U32_STRUCT.pack(len(b)))
            payload_pool.extend(b)
            return BIN_BYTES, off
        if isinstance(v, (list, tuple)):
            mp = bytearray()
            mp_pack(v, mp)
            off = len(payload_pool)
            payload_pool.extend(_U32_STRUCT.pack(len(mp)))
            payload_pool.extend(mp)
            return BIN_LIST, off
        if isinstance(v, dict):
            mp = bytearray()
            mp_pack(v, mp)
            off = len(payload_pool)
            payload_pool.extend(_U32_STRUCT.pack(len(mp)))
            payload_pool.extend(mp)
            return BIN_DICT, off
        s_bytes = str(v).encode("utf-8")
        off = len(payload_pool)
        payload_pool.extend(_U32_STRUCT.pack(len(s_bytes)))
        payload_pool.extend(s_bytes)
        return BIN_STRING, off

    # BFS allocation guarantees contiguous direct children in nodes[]
    bfs_nodes: List[Tuple[Any, int]] = [(root, BIN_INVALID_IDX)]
    child_ranges: List[Tuple[int, List[Any]]] = []
    q: deque[int] = deque([0])

    while q:
        cur_id = q.popleft()
        cur_node, _ = bfs_nodes[cur_id]
        raw_ch = get_children(cur_node)
        if auto_ignore:
            ch = [c for c in raw_ch if not get_name(c).startswith("_")]
        else:
            ch = list(raw_ch)
        ch_count = len(ch)
        ch_start = len(bfs_nodes) if ch_count > 0 else 0
        # Ensure child_ranges is indexed by cur_id (BFS processes 0, 1, 2... strictly in order)
        child_ranges.append((ch_start, ch))
        for c in ch:
            cid = len(bfs_nodes)
            bfs_nodes.append((c, cur_id))
            q.append(cid)

    node_count = len(bfs_nodes)
    records_buf = bytearray(node_count * BIN_RECORD_SIZE)
    hash_entries: List[Tuple[int, int]] = []

    for nid in range(node_count):
        node_obj, parent_id = bfs_nodes[nid]
        ch_start, ch = child_ranges[nid]
        ch_count = len(ch)
        nm = get_name(node_obj)
        name_off, name_len, _ = intern_name(nm)
        val_type, val_payload = encode_val(get_val(node_obj))

        hash_off = BIN_INVALID_IDX
        hash_pow2 = 0

        if ch_count > BIN_HASH_THRESHOLD:
            named_children: List[Tuple[int, int]] = []
            for i, c in enumerate(ch):
                cnm = get_name(c)
                if cnm:
                    _, _, ch_hash = intern_name(cnm)
                    named_children.append((ch_hash, ch_start + i))
            named_count = len(named_children)
            if named_count > 0:
                pow2 = 5
                while pow2 < 30 and (1 << pow2) < named_count * 2:
                    pow2 += 1
                cap = 1 << pow2
                mask = cap - 1
                table_off = len(hash_entries)
                table: List[Tuple[int, int]] = [(0, 0)] * cap
                for ch_hash, target_idx in named_children:
                    slot = ch_hash & mask
                    while table[slot][0] != 0:
                        slot = (slot + 1) & mask
                    table[slot] = (ch_hash, target_idx)
                hash_entries.extend(table)
                hash_off = table_off
                hash_pow2 = pow2

        _REC_STRUCT.pack_into(
            records_buf,
            nid * BIN_RECORD_SIZE,
            nid,
            parent_id,
            name_off,
            name_len,
            ch_start,
            ch_count,
            hash_off,
            val_type,
            0,
            hash_pow2,
            val_payload,
        )

    nodes_bytes = len(records_buf)
    hash_table_off = align_up8(BIN_HEADER_SIZE + nodes_bytes)
    hash_entry_count = len(hash_entries)
    hash_bytes = hash_entry_count * 8
    str_off = align_up8(hash_table_off + hash_bytes)
    str_size = len(string_pool)
    pay_off = align_up8(str_off + str_size)
    pay_size = len(payload_pool)
    total_size = align_up8(pay_off + pay_size)

    image = bytearray(total_size)
    image[BIN_HEADER_SIZE : BIN_HEADER_SIZE + nodes_bytes] = records_buf

    if hash_entry_count > 0:
        pos = hash_table_off
        for h_val, c_idx in hash_entries:
            _HASH_STRUCT.pack_into(image, pos, h_val, c_idx)
            pos += 8

    if str_size > 0:
        image[str_off : str_off + str_size] = string_pool

    if pay_size > 0:
        image[pay_off : pay_off + pay_size] = payload_pool

    flags = BIN_FLAG_CHECKSUM if checksum else 0
    csum = fnv1a32(memoryview(image)[BIN_HEADER_SIZE:total_size]) if checksum else 0

    _HDR_STRUCT.pack_into(
        image,
        0,
        BIN_MAGIC,
        BIN_VERSION,
        BIN_HEADER_SIZE,
        BIN_ENDIAN_LE,
        BIN_RECORD_SIZE,
        flags,
        csum,
        total_size,
        node_count,
        hash_entry_count,
        hash_table_off,
        str_off,
        str_size,
        pay_off,
        pay_size,
        b"\x00" * 56,
    )

    out_bytes = bytes(image)
    if compress:
        return gzip.compress(out_bytes, compresslevel=6, mtime=0)
    return out_bytes


def decode_bin_records(
    raw: Union[bytes, bytearray, memoryview],
) -> List[Tuple[str, Any, int, int]]:
    """Validate and decode a VEBN v1 (or GZIP-wrapped VEBN v1) buffer into flat BFS tuples:
    returns [(name, value, child_start, child_count), ...].
    Raises ValueError on corrupt/invalid input.
    """
    if len(raw) == 0:
        raise ValueError("Empty VE bin buffer")
    if is_gzip(raw):
        try:
            raw = gzip.decompress(bytes(raw))
        except Exception as exc:
            raise ValueError(f"Invalid GZIP VE bin stream: {exc}") from exc

    mv = memoryview(raw)
    size = len(mv)
    if size < BIN_HEADER_SIZE:
        raise ValueError("Invalid VEBN buffer: smaller than 128-byte header")

    (
        magic,
        version,
        header_size,
        endian,
        record_size,
        flags,
        expected_checksum,
        file_size,
        node_count,
        hash_entry_count,
        hash_table_off,
        str_off,
        str_size,
        pay_off,
        pay_size,
        _reserved,
    ) = _HDR_STRUCT.unpack_from(mv, 0)

    if magic != BIN_MAGIC:
        raise ValueError(f"Invalid VEBN magic: {magic!r}")
    if version != BIN_VERSION or header_size != BIN_HEADER_SIZE:
        raise ValueError(f"Unsupported VEBN version/header: v{version} ({header_size}B)")
    if endian != BIN_ENDIAN_LE or record_size != BIN_RECORD_SIZE:
        raise ValueError(f"Unsupported VEBN endian/record_size: endian={endian} rec={record_size}")
    if file_size != size or node_count == 0:
        raise ValueError("Truncated or mismatched VEBN file_size / node_count")

    nodes_end = BIN_HEADER_SIZE + node_count * BIN_RECORD_SIZE
    if nodes_end > file_size:
        raise ValueError("VEBN node records exceed file bounds")
    if (hash_table_off & 7) != 0 or hash_table_off < nodes_end or hash_table_off > file_size:
        raise ValueError("Invalid VEBN hash_table_off")
    hash_end = hash_table_off + hash_entry_count * 8
    if hash_end > file_size:
        raise ValueError("VEBN hash table exceeds file bounds")
    if (str_off & 7) != 0 or str_off < hash_end or str_off + str_size > file_size:
        raise ValueError("Invalid VEBN string pool bounds")
    if (pay_off & 7) != 0 or pay_off < str_off + str_size or pay_off + pay_size > file_size:
        raise ValueError("Invalid VEBN payload pool bounds")

    if flags & BIN_FLAG_CHECKSUM:
        actual_csum = fnv1a32(mv[BIN_HEADER_SIZE:file_size])
        if actual_csum != expected_checksum:
            raise ValueError("VEBN FNV-1a checksum mismatch")

    str_pool = mv[str_off : str_off + str_size]
    pay_pool = mv[pay_off : pay_off + pay_size]
    name_decode_cache: Dict[Tuple[int, int], str] = {}

    nodes: List[Tuple[str, Any, int, int]] = []
    rec_pos = BIN_HEADER_SIZE

    for expected_id in range(node_count):
        (
            self_id,
            parent_id,
            name_off,
            name_len,
            ch_start,
            ch_count,
            _hash_off,
            val_type,
            _rec_flags,
            _hash_pow2,
            val_payload,
        ) = _REC_STRUCT.unpack_from(mv, rec_pos)
        rec_pos += BIN_RECORD_SIZE

        if self_id != expected_id:
            raise ValueError("Corrupt VEBN record self_id")
        if expected_id == 0 and parent_id != BIN_INVALID_IDX:
            raise ValueError("Corrupt VEBN root parent_id")
        if ch_count > 0 and (ch_start <= expected_id or ch_start + ch_count > node_count):
            raise ValueError("Corrupt VEBN child range")

        if name_len == 0:
            name = ""
        else:
            if name_off + name_len > str_size:
                raise ValueError("Corrupt VEBN name offset")
            key = (name_off, name_len)
            cached_nm = name_decode_cache.get(key)
            if cached_nm is None:
                cached_nm = bytes(str_pool[name_off : name_off + name_len]).decode("utf-8")
                name_decode_cache[key] = cached_nm
            name = cached_nm

        if val_type == BIN_NONE:
            val: Any = None
        elif val_type == BIN_BOOL:
            val = val_payload != 0
        elif val_type == BIN_INT:
            (val,) = _I64_AS_U64.unpack(_U64_STRUCT.pack(val_payload))
        elif val_type == BIN_DOUBLE:
            (val,) = _F64_STRUCT.unpack(_U64_STRUCT.pack(val_payload))
        elif val_type == BIN_STRING:
            if val_payload + 4 > pay_size:
                raise ValueError("Corrupt VEBN string payload")
            (slen,) = _U32_STRUCT.unpack_from(pay_pool, val_payload)
            s_start = val_payload + 4
            if s_start + slen > pay_size:
                raise ValueError("Truncated VEBN string payload")
            val = bytes(pay_pool[s_start : s_start + slen]).decode("utf-8")
        elif val_type == BIN_BYTES:
            if val_payload + 4 > pay_size:
                raise ValueError("Corrupt VEBN bytes payload")
            (blen,) = _U32_STRUCT.unpack_from(pay_pool, val_payload)
            b_start = val_payload + 4
            if b_start + blen > pay_size:
                raise ValueError("Truncated VEBN bytes payload")
            val = bytes(pay_pool[b_start : b_start + blen])
        elif val_type in (BIN_LIST, BIN_DICT):
            if val_payload + 4 > pay_size:
                raise ValueError("Corrupt VEBN container payload")
            (mlen,) = _U32_STRUCT.unpack_from(pay_pool, val_payload)
            m_start = val_payload + 4
            if m_start + mlen > pay_size:
                raise ValueError("Truncated VEBN container payload")
            val, _ = mp_unpack(pay_pool[m_start : m_start + mlen], 0)
        else:
            raise ValueError(f"Unknown VEBN value type: {val_type}")

        nodes.append((name, val, ch_start, ch_count))

    return nodes
