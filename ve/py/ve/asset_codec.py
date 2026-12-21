"""Pluggable binary codec for VE Asset read-only tree shards.

Format VEAB v1 (little-endian, compact flat node table + string/value payload):
  Header (16 bytes):
    magic[4]       = b"VEAB"
    version(u16)   = 1
    flags(u16)     = 0
    node_count(u32)
    str_size(u32)
  String pool: UTF-8 bytes of unique names (deduplicated)
  Nodes[node_count] (in pre-order DFS):
    parent_id(i32) (-1 for root)
    name_off(u32), name_len(u32)
    val_type(u8): 0=null, 1=bool, 2=int64, 3=float64, 4=str, 5=bytes, 6=json
    payload:
      0: 0 bytes
      1: u8 (0/1)
      2: i64
      3: f64
      4: u32 len + utf8 bytes
      5: u32 len + raw bytes
      6: u32 len + utf8 json bytes (lists/dicts stored as own value)

Isolated here so C++/JS/Py can swap to the finalized VEA binary spec in one file.
"""

from __future__ import annotations

import json
import struct
from typing import Any, Dict, List, Protocol, Tuple

MAGIC = b"VEAB"
VERSION = 1

T_NULL = 0
T_BOOL = 1
T_INT = 2
T_DOUBLE = 3
T_STRING = 4
T_BYTES = 5
T_JSON = 6


class AssetCodec(Protocol):
    def encode(self, records: List[Tuple[int, str, Any]]) -> bytes: ...
    def decode(self, raw: bytes) -> List[Tuple[int, str, Any]]: ...


class VeabCodec:
    """Default cross-language binary codec shared identically by Python and JS."""

    def encode(self, records: List[Tuple[int, str, Any]]) -> bytes:
        str_pool = bytearray()
        str_map: Dict[str, Tuple[int, int]] = {}
        body = bytearray()

        for parent_id, name, val in records:
            if name not in str_map:
                enc = name.encode("utf-8")
                str_map[name] = (len(str_pool), len(enc))
                str_pool.extend(enc)
            name_off, name_len = str_map[name]

            if val is None:
                body.extend(struct.pack("<iIIB", parent_id, name_off, name_len, T_NULL))
            elif type(val) is bool:
                body.extend(struct.pack("<iIIBB", parent_id, name_off, name_len, T_BOOL, 1 if val else 0))
            elif isinstance(val, int):
                body.extend(struct.pack("<iIIBq", parent_id, name_off, name_len, T_INT, val))
            elif isinstance(val, float):
                body.extend(struct.pack("<iIIBd", parent_id, name_off, name_len, T_DOUBLE, val))
            elif isinstance(val, str):
                b = val.encode("utf-8")
                body.extend(struct.pack("<iIIBI", parent_id, name_off, name_len, T_STRING, len(b)))
                body.extend(b)
            elif isinstance(val, (bytes, bytearray, memoryview)):
                b = bytes(val)
                body.extend(struct.pack("<iIIBI", parent_id, name_off, name_len, T_BYTES, len(b)))
                body.extend(b)
            else:
                b = json.dumps(val, ensure_ascii=False, separators=(",", ":")).encode("utf-8")
                body.extend(struct.pack("<iIIBI", parent_id, name_off, name_len, T_JSON, len(b)))
                body.extend(b)

        header = struct.pack("<4sHHII", MAGIC, VERSION, 0, len(records), len(str_pool))
        return bytes(header) + bytes(str_pool) + bytes(body)

    def decode(self, raw: bytes) -> List[Tuple[int, str, Any]]:
        mv = memoryview(raw)
        if len(mv) < 16:
            raise ValueError("Invalid VEAB buffer: too short")
        magic, version, _flags, node_count, str_size = struct.unpack_from("<4sHHII", mv, 0)
        if magic != MAGIC or version != VERSION:
            raise ValueError(f"Unsupported asset binary header: {magic!r} v{version}")

        str_start = 16
        str_end = str_start + str_size
        if str_end > len(mv):
            raise ValueError("Invalid VEAB buffer: truncated string pool")
        str_pool = bytes(mv[str_start:str_end])

        pos = str_end
        records: List[Tuple[int, str, Any]] = []
        for _ in range(node_count):
            parent_id, name_off, name_len, val_type = struct.unpack_from("<iIIB", mv, pos)
            pos += 13
            name = str_pool[name_off : name_off + name_len].decode("utf-8")

            if val_type == T_NULL:
                val: Any = None
            elif val_type == T_BOOL:
                val = bool(mv[pos])
                pos += 1
            elif val_type == T_INT:
                (val,) = struct.unpack_from("<q", mv, pos)
                pos += 8
            elif val_type == T_DOUBLE:
                (val,) = struct.unpack_from("<d", mv, pos)
                pos += 8
            elif val_type == T_STRING:
                (n,) = struct.unpack_from("<I", mv, pos)
                pos += 4
                val = bytes(mv[pos : pos + n]).decode("utf-8")
                pos += n
            elif val_type == T_BYTES:
                (n,) = struct.unpack_from("<I", mv, pos)
                pos += 4
                val = bytes(mv[pos : pos + n])
                pos += n
            elif val_type == T_JSON:
                (n,) = struct.unpack_from("<I", mv, pos)
                pos += 4
                val = json.loads(bytes(mv[pos : pos + n]).decode("utf-8"))
                pos += n
            else:
                raise ValueError(f"Unknown VEAB value type: {val_type}")

            records.append((parent_id, name, val))
        return records


DEFAULT_CODEC = VeabCodec()
