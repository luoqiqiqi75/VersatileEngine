"""Independent VE Schema layer for cross-language serialization (C++ / Python / JS).

Aligned with C++ ve/include/ve/core/schema.h:
  - schema.from_data(fmt, node, **opts)
  - schema.to_data(fmt, node, raw, copy_flags=COPY_DEFAULT)
  - schema.register(name, format_handler)

Built-in formats (zero third-party dependencies):
  - "json" : aligns with C++ schema::JsonS
  - "bin"  : byte-for-byte unified with C++ schema::BinS and ve::Asset
             (VEBN v1 flat indexed binary tree, optional transparent RFC 1952 GZIP)
"""

from __future__ import annotations

import json
from typing import Any, Dict, List, Optional, Protocol, Union

from .bin_format import decode_bin_records, encode_bin_tree
from .data import COPY_DEFAULT, Data


class SchemaFormat(Protocol):
    def from_data(self, node: Data, **opts: Any) -> Any: ...
    def to_data(self, node: Data, raw: Any, copy_flags: int = COPY_DEFAULT) -> bool: ...


class _JsonFormat:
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


class _BinFormat:
    """Unified VEBN v1 binary schema shared by C++ BinS/Asset, Python, and JS (optional GZIP)."""

    def from_data(
        self,
        node: Data,
        *,
        auto_ignore: bool = True,
        compress: bool = False,
        checksum: bool = False,
    ) -> bytes:
        return encode_bin_tree(
            node,
            lambda n: n.name(),
            lambda n: n.get(),
            lambda n: n.children(),
            auto_ignore=auto_ignore,
            compress=compress,
            checksum=checksum,
        )

    def to_data(
        self,
        node: Data,
        raw: Union[bytes, bytearray, memoryview],
        copy_flags: int = COPY_DEFAULT,
    ) -> bool:
        try:
            records = decode_bin_records(raw)
        except ValueError:
            return False
        if not records:
            return False

        # Bottom-up construction from BFS table (zero recursion)
        built: List[Optional[Data]] = [None] * len(records)
        for idx in range(len(records) - 1, -1, -1):
            nm, val, ch_start, ch_count = records[idx]
            cur = Data(nm, val)
            if ch_count > 0:
                for ci in range(ch_start, ch_start + ch_count):
                    child_node = built[ci]
                    if child_node is not None:
                        cur.insert(child_node)
            built[idx] = cur

        root_tmp = built[0]
        if root_tmp is None:
            return False
        node.copy(root_tmp, copy_flags)
        return True


class SchemaRegistry:
    def __init__(self) -> None:
        self._formats: Dict[str, SchemaFormat] = {}
        self.register("json", _JsonFormat())
        self.register("bin", _BinFormat())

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
