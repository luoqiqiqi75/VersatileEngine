"""Pure Python VE Asset layer — immutable read-only tree shards and mount table.

Mirrors C++ ve::Asset BIN_HASH_THRESHOLD = 12 and unified VEBN v1 binary format:
  - Leaf nodes (0 children): zero dict (_named = None, _children = ()).
  - Small nodes (1..12 children): zero dict (_named = None), linear scan over tuple.
  - Large nodes (> 12 children): dict mapping name -> child Asset (or tuple on overlap).
"""

from __future__ import annotations

from pathlib import Path
from typing import Any, Callable, Dict, Iterator, List, Optional, Tuple, Union

from .bin_format import BIN_HASH_THRESHOLD, decode_bin_records, encode_bin_tree
from .data import Data, KEY_SEP, PATH_SEP, parse_key, split_path, to_key

AssetNameSlot = Union["Asset", Tuple["Asset", ...]]
ASSET_HASH_THRESHOLD = BIN_HASH_THRESHOLD


class Asset:
    """Immutable read-only tree node matching the read surface of ve::Asset / ve::Data."""

    __slots__ = ("_name", "_value", "_parent", "_children", "_named")

    def __init__(
        self,
        name: str,
        value: Any,
        children: Tuple["Asset", ...],
        parent: Optional["Asset"] = None,
    ) -> None:
        self._name: str = name
        self._value: Any = value
        self._parent: Optional[Asset] = parent
        self._children: Tuple[Asset, ...] = children
        n = len(children)
        if n == 0:
            self._named: Optional[Dict[str, AssetNameSlot]] = None
            return
        if n <= ASSET_HASH_THRESHOLD:
            for ch in children:
                ch._parent = self
            self._named = None
            return
        idx: Dict[str, Any] = {}
        for ch in children:
            ch._parent = self
            nm = ch._name
            if nm:
                existing = idx.get(nm)
                if existing is None:
                    idx[nm] = ch
                elif type(existing) is list:
                    existing.append(ch)
                else:
                    idx[nm] = [existing, ch]
        for k, v in idx.items():
            if type(v) is list:
                idx[k] = tuple(v)
        self._named = idx if idx else None

    # --- factories ---

    @classmethod
    def from_data(cls, root: Data, *, auto_ignore: bool = False) -> "Asset":
        def _build(node: Data) -> Asset:
            ch = tuple(
                _build(c)
                for c in node
                if not (auto_ignore and c.name().startswith("_"))
            )
            return cls(node.name(), node.get(), ch)

        return _build(root)

    @classmethod
    def from_native(cls, obj: Any, name: str = "") -> "Asset":
        tmp = Data(name)
        tmp.from_native(obj)
        return cls.from_data(tmp)

    @classmethod
    def from_bytes(cls, raw: Union[bytes, bytearray, memoryview]) -> "Asset":
        records = decode_bin_records(raw)
        if not records:
            return cls("", None, ())
        # Bottom-up construction from BFS table (zero recursion)
        built: List[Optional[Asset]] = [None] * len(records)
        for idx in range(len(records) - 1, -1, -1):
            nm, val, ch_start, ch_count = records[idx]
            if ch_count > 0:
                ch = tuple(built[ci] for ci in range(ch_start, ch_start + ch_count))  # type: ignore[misc]
            else:
                ch = ()
            built[idx] = cls(nm, val, ch)
        return built[0]  # type: ignore[return-value]

    @classmethod
    def open(cls, filepath: Union[str, Path]) -> "Asset":
        return cls.from_bytes(Path(filepath).read_bytes())

    def to_bytes(self, *, compress: bool = False, checksum: bool = False) -> bytes:
        return encode_bin_tree(
            self,
            lambda n: n._name,
            lambda n: n._value,
            lambda n: n._children,
            auto_ignore=False,
            compress=compress,
            checksum=checksum,
        )

    def save(
        self,
        filepath: Union[str, Path],
        *,
        compress: bool = False,
        checksum: bool = False,
    ) -> None:
        Path(filepath).write_bytes(self.to_bytes(compress=compress, checksum=checksum))

    def to_data(self, depth: int = -1) -> Data:
        def _build(node: Asset, cur_depth: int) -> Data:
            d_node = Data(node._name, node._value)
            if cur_depth != 0 and node._children:
                nxt = -1 if cur_depth < 0 else cur_depth - 1
                for ch in node._children:
                    d_node.insert(_build(ch, nxt))
            return d_node

        return _build(self, depth)

    # --- read-only navigation & value access ---

    def name(self) -> str:
        return self._name

    def parent(self, level: int = 1) -> Optional["Asset"]:
        cur: Optional[Asset] = self
        for _ in range(level):
            if cur is None:
                return None
            cur = cur._parent
        return cur

    def path(self, ancestor: Optional["Asset"] = None, path_sep: str = PATH_SEP) -> str:
        parts: List[str] = []
        cur: Optional[Asset] = self
        while cur is not None and cur is not ancestor and cur._parent is not None:
            parts.append(cur._parent.key_of(cur))
            cur = cur._parent
        parts.reverse()
        return path_sep.join(parts)

    def index_of(self, child: "Asset") -> int:
        try:
            return self._children.index(child)
        except ValueError:
            return -1

    def key_of(self, child: "Asset", key_sep: str = KEY_SEP) -> str:
        pos = self.index_of(child)
        if pos < 0:
            return ""
        nm = child._name
        if not nm:
            return to_key("", pos, key_sep)
        named = self._named
        if named is not None:
            slot = named.get(nm)
            if slot is None or type(slot) is Asset:
                return nm
            overlap = slot.index(child) if child in slot else 0
            return to_key(nm, overlap, key_sep)
        total = 0
        rank = 0
        for i, ch in enumerate(self._children):
            if ch._name == nm:
                if i == pos:
                    rank = total
                total += 1
        return nm if total <= 1 else to_key(nm, rank, key_sep)

    def count(self, name: Optional[str] = None) -> int:
        children = self._children
        if name is None:
            return len(children)
        if name == "" or self._named is None:
            return sum(1 for c in children if c._name == name)
        slot = self._named.get(name)
        if slot is None:
            return 0
        return 1 if type(slot) is Asset else len(slot)

    def size(self) -> int:
        return len(self._children)

    def empty(self) -> bool:
        return not self._children

    def child(self, key_or_index: Union[int, str], overlap: int = 0) -> Optional["Asset"]:
        children = self._children
        if not children:
            return None
        if isinstance(key_or_index, int):
            idx = key_or_index
            if idx < 0:
                idx += len(children)
            if 0 <= idx < len(children):
                return children[idx]
            return None
        if key_or_index == "":
            return self.child(overlap)
        named = self._named
        if named is not None:
            slot = named.get(key_or_index)
            if slot is None:
                return None
            if type(slot) is Asset:
                return slot if overlap == 0 or overlap == -1 else None
            if overlap < 0:
                overlap += len(slot)
            if 0 <= overlap < len(slot):
                return slot[overlap]
            return None
        if overlap == 0:
            for ch in children:
                if ch._name == key_or_index:
                    return ch
            return None
        if overlap > 0:
            seen = 0
            for ch in children:
                if ch._name == key_or_index:
                    if seen == overlap:
                        return ch
                    seen += 1
            return None
        target = -1 - overlap
        for ch in reversed(children):
            if ch._name == key_or_index:
                if target == 0:
                    return ch
                target -= 1
        return None

    def children(
        self,
        name_or_offset: Union[str, int] = 0,
        limit: int = -1,
    ) -> List["Asset"]:
        children = self._children
        if not children:
            return []
        if isinstance(name_or_offset, str):
            if name_or_offset == "" or self._named is None:
                return [c for c in children if c._name == name_or_offset]
            slot = self._named.get(name_or_offset)
            if slot is None:
                return []
            return [slot] if type(slot) is Asset else list(slot)
        n = len(children)
        offset = name_or_offset
        if offset < 0:
            offset = max(0, n + offset)
        if offset >= n:
            return []
        if limit < 0:
            return list(children[offset:])
        return list(children[offset : offset + limit])

    def child_entries(self, offset: int = 0, limit: int = -1) -> List[Tuple[str, "Asset"]]:
        children = self._children
        if not children:
            return []
        n = len(children)
        if offset < 0:
            offset = max(0, n + offset)
        if offset >= n:
            return []
        end = n if limit < 0 else min(n, offset + limit)
        seen: Dict[str, int] = {}
        out: List[Tuple[str, Asset]] = []
        for i, ch in enumerate(children):
            nm = ch._name
            if nm:
                ov = seen.get(nm, 0)
                seen[nm] = ov + 1
                key = nm if ov == 0 else f"{nm}#{ov}"
            else:
                key = f"#{i}"
            if offset <= i < end:
                out.append((key, ch))
        return out

    def child_names(self) -> List[str]:
        seen = set()
        out: List[str] = []
        for ch in self._children:
            if ch._name and ch._name not in seen:
                seen.add(ch._name)
                out.append(ch._name)
        return out

    def children_names(self) -> List[str]:
        return self.child_names()

    def ls(self, offset: int = 0, limit: int = -1) -> List[str]:
        return [k for k, _ in self.child_entries(offset, limit)]

    def keys(self, offset: int = 0, limit: int = -1) -> List[str]:
        return self.ls(offset, limit)

    def find_key(self, key: str, key_sep: str = KEY_SEP) -> Optional["Asset"]:
        if key_sep not in key:
            named = self._named
            if named is not None:
                slot = named.get(key)
                if slot is None:
                    return None
                return slot if type(slot) is Asset else slot[0]
            for ch in self._children:
                if ch._name == key:
                    return ch
            return None
        name, idx = parse_key(key, key_sep)
        return self.child(idx) if not name else self.child(name, idx)

    def find(self, path: str, path_sep: str = PATH_SEP, key_sep: str = KEY_SEP) -> Optional["Asset"]:
        if not path:
            return self
        cur: Asset = self
        if key_sep not in path:
            for seg in path.split(path_sep):
                if not seg:
                    continue
                named = cur._named
                if named is not None:
                    slot = named.get(seg)
                    if slot is None:
                        return None
                    cur = slot if type(slot) is Asset else slot[0]
                else:
                    for ch in cur._children:
                        if ch._name == seg:
                            cur = ch
                            break
                    else:
                        return None
            return cur
        for seg in path.split(path_sep):
            if not seg:
                continue
            if key_sep not in seg:
                named = cur._named
                if named is not None:
                    slot = named.get(seg)
                    if slot is None:
                        return None
                    cur = slot if type(slot) is Asset else slot[0]
                else:
                    for ch in cur._children:
                        if ch._name == seg:
                            cur = ch
                            break
                    else:
                        return None
            else:
                nxt = cur.find_key(seg, key_sep)
                if nxt is None:
                    return None
                cur = nxt
        return cur

    at = find

    def has(self, key: str) -> bool:
        return self.find_key(key) is not None

    def get(
        self,
        path_or_index: Optional[Union[str, int]] = None,
        overlap: int = 0,
        default: Any = None,
    ) -> Any:
        if path_or_index is None:
            return default if self._value is None else self._value
        if isinstance(path_or_index, int):
            ch = self.child(path_or_index)
        elif overlap != 0:
            ch = self.child(path_or_index, overlap)
        else:
            ch = self.find(path_or_index)
        if ch is None or ch._value is None:
            return default
        return ch._value

    def to_native(self, depth: int = -1, auto_ignore: bool = True) -> Any:
        return self.to_data(depth).to_native(depth, auto_ignore)

    def dump(self, depth: int = -1, indent: int = 2) -> str:
        return self.to_data(depth).dump(depth, indent)

    def tree(self, depth: int = -1, indent: int = 2) -> str:
        return self.dump(depth, indent)

    def pwd(self) -> str:
        return self.path()

    def cd(self, path: str, path_sep: str = PATH_SEP, key_sep: str = KEY_SEP) -> Optional["Asset"]:
        return self.find(path, path_sep, key_sep)

    def up(self, levels: int = 1) -> Optional["Asset"]:
        return self if levels <= 0 else self.parent(levels)

    def __iter__(self) -> Iterator["Asset"]:
        return iter(self._children)

    def __len__(self) -> int:
        return len(self._children)

    def __getitem__(self, key: Union[int, str]) -> Optional["Asset"]:
        if isinstance(key, int):
            return self.child(key)
        return self.find_key(key)

    def __repr__(self) -> str:
        return f"Asset(name={self._name!r}, value={self._value!r}, count={len(self._children)})"


class AssetMountTable:
    """Global read-only Asset mount table with longest-prefix lookup (symmetric with ve::asset)."""

    def __init__(self) -> None:
        self._mounts: Dict[str, Asset] = {}
        self._listeners: List[Callable[[str, str], None]] = []

    @staticmethod
    def _norm(path: str) -> str:
        return "/".join(split_path(path))

    def mount(self, mount_path: str, shard: Asset) -> bool:
        norm = self._norm(mount_path)
        self._mounts[norm] = shard
        for fn in list(self._listeners):
            fn("mount", norm)
        return True

    def unmount(self, mount_path: str) -> bool:
        norm = self._norm(mount_path)
        if norm not in self._mounts:
            return False
        del self._mounts[norm]
        for fn in list(self._listeners):
            fn("unmount", norm)
        return True

    def unmount_all(self) -> None:
        keys = list(self._mounts.keys())
        self._mounts.clear()
        for k in keys:
            for fn in list(self._listeners):
                fn("unmount", k)

    def mounted(self, mount_path: str) -> bool:
        return self._norm(mount_path) in self._mounts

    def mounts(self) -> List[str]:
        return list(self._mounts.keys())

    def get_shard(self, mount_path: str) -> Optional[Asset]:
        return self._mounts.get(self._norm(mount_path))

    def find(self, path: str) -> Optional[Asset]:
        norm = self._norm(path)
        best_prefix: Optional[str] = None
        best_rel = ""
        for prefix in self._mounts:
            if prefix == "":
                if best_prefix is None:
                    best_prefix = ""
                    best_rel = norm
            elif norm == prefix:
                best_prefix = prefix
                best_rel = ""
                break
            elif norm.startswith(prefix + "/"):
                if best_prefix is None or len(prefix) > len(best_prefix):
                    best_prefix = prefix
                    best_rel = norm[len(prefix) + 1 :]
        if best_prefix is None:
            return None
        shard = self._mounts[best_prefix]
        return shard if not best_rel else shard.find(best_rel)

    def on_change(self, fn: Callable[[str, str], None]) -> Callable[[], None]:
        self._listeners.append(fn)

        def unsub() -> None:
            if fn in self._listeners:
                self._listeners.remove(fn)

        return unsub


asset = AssetMountTable()


def a(path: str = "") -> Optional[Asset]:
    """Global read-only Asset lookup (longest-prefix mount match), symmetric with ve::a(path)."""
    return asset.find(path)
