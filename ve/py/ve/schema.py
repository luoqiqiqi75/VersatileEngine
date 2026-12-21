"""Independent VE Schema layer for cross-language serialization (C++ / Python / JS).

Aligned with C++ ve/include/ve/core/schema.h:
  - schema.from_data(fmt, node, **opts)
  - schema.to_data(fmt, node, raw, copy_flags=COPY_DEFAULT)
  - schema.register(name, format_handler)

Built-in formats (zero third-party dependencies):
  - "json" : aligns with C++ schema::JsonS
  - "bin"  : byte-for-byte compatible with C++ schema::BinS
             (MessagePack map {"_v": value, "_c": [[child_name, child_map], ...]})
"""

from __future__ import annotations

import json
import struct
from typing import Any, Callable, Dict, List, Optional, Protocol, Tuple, Union

from .data import COPY_DEFAULT, Data


# ============================================================================
# Minimal zero-dependency MessagePack codec (matches C++ ve/src/core/impl/bin.cpp)
# ============================================================================


def _mp_pack(val: Any, out: bytearray) -> None:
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
        else:
            out.extend(struct.pack(">Bq", 0xD3, val))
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
            _mp_pack(item, out)
    elif isinstance(val, dict):
        n = len(val)
        if n <= 15:
            out.append(0x80 | n)
        elif n <= 0xFFFF:
            out.extend(struct.pack(">BH", 0xDE, n))
        else:
            out.extend(struct.pack(">BI", 0xDF, n))
        for k, v in val.items():
            _mp_pack(str(k), out)
            _mp_pack(v, out)
    else:
        _mp_pack(str(val), out)


def _mp_unpack(buf: memoryview, pos: int) -> Tuple[Any, int]:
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
        v, pos = _mp_unpack(buf, pos)
        out.append(v)
    return out, pos


def _mp_unpack_map(buf: memoryview, pos: int, count: int) -> Tuple[Dict[str, Any], int]:
    out: Dict[str, Any] = {}
    for _ in range(count):
        k, pos = _mp_unpack(buf, pos)
        v, pos = _mp_unpack(buf, pos)
        out[str(k)] = v
    return out, pos


# ============================================================================
# Built-in schema formats: JsonS & BinS (matches C++ ve::schema)
# ============================================================================


class SchemaFormat(Protocol):
    def from_data(self, node: Data, **opts: Any) -> Any: ...
    def to_data(self, node: Data, raw: Any, copy_flags: int = COPY_DEFAULT) -> bool: ...


class JsonFormat:
    def from_data(
        self,
        node: Data,
        *,
        indent: Optional[int] = 2,
        depth: int = -1,
        auto_ignore: bool = True,
    ) -> str:
        val = node.to_native(depth=depth, auto_ignore=auto_ignore)
        if indent is None or indent <= 0:
            return json.dumps(val, ensure_ascii=False, separators=(",", ":"))
        return json.dumps(val, ensure_ascii=False, indent=indent)

    def to_data(self, node: Data, raw: Union[str, bytes], copy_flags: int = COPY_DEFAULT) -> bool:
        text = raw.decode("utf-8") if isinstance(raw, (bytes, bytearray)) else raw
        parsed = json.loads(text)
        node.from_native(parsed, copy_flags)
        return True


class BinFormat:
    """Lossless binary schema compatible with C++ ve::schema::BinS (MessagePack {_v, _c})."""

    def from_data(self, node: Data, *, auto_ignore: bool = True) -> bytes:
        def _pack_node(d: Data) -> Dict[str, Any]:
            m: Dict[str, Any] = {}
            v = d.get()
            if v is not None:
                m["_v"] = v
            visible = [
                c for c in d.children() if not (auto_ignore and c.name().startswith("_"))
            ]
            if visible:
                m["_c"] = [[c.name(), _pack_node(c)] for c in visible]
            return m

        out = bytearray()
        _mp_pack(_pack_node(node), out)
        return bytes(out)

    def to_data(self, node: Data, raw: Union[bytes, bytearray, memoryview], copy_flags: int = COPY_DEFAULT) -> bool:
        mv = memoryview(raw)
        if len(mv) == 0:
            return False
        obj, _ = _mp_unpack(mv, 0)
        if not isinstance(obj, dict):
            return False

        def _build(name: str, m: Dict[str, Any]) -> Data:
            cur = Data(name, m.get("_v", None))
            for item in m.get("_c", ()):
                if isinstance(item, list) and len(item) == 2 and isinstance(item[1], dict):
                    cur.insert(_build(str(item[0]), item[1]))
            return cur

        tmp = _build(node.name(), obj)
        node.copy(tmp, copy_flags)
        return True


class SchemaRegistry:
    def __init__(self) -> None:
        self._formats: Dict[str, SchemaFormat] = {}
        self.register("json", JsonFormat())
        self.register("bin", BinFormat())

    def register(self, name: str, fmt: SchemaFormat) -> None:
        self._formats[name.lower()] = fmt

    def has(self, name: str) -> bool:
        return name.lower() in self._formats

    def formats(self) -> List[str]:
        return sorted(self._formats.keys())

    def from_data(self, name: str, node: Data, **opts: Any) -> Any:
        fmt = self._formats.get(name.lower())
        if fmt is None:
            raise KeyError(f"Unknown schema format: {name}")
        return fmt.from_data(node, **opts)

    def to_data(self, name: str, node: Data, raw: Any, copy_flags: int = COPY_DEFAULT) -> bool:
        fmt = self._formats.get(name.lower())
        if fmt is None:
            raise KeyError(f"Unknown schema format: {name}")
        return fmt.to_data(node, raw, copy_flags)


schema = SchemaRegistry()
