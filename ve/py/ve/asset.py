"""Pure Python VE Asset layer — immutable read-only tree shards and mount table."""

from __future__ import annotations

from pathlib import Path
from typing import Any, Callable, Dict, Iterator, List, Optional, Tuple, Union

from .asset_codec import AssetCodec, DEFAULT_CODEC
from .data import Data, KEY_SEP, PATH_SEP, parse_key, split_path, to_key


class Asset:
    """Immutable read-only tree node matching the read surface of ve::Asset / ve::Data."""

    __slots__ = ("_name", "_value", "_parent", "_children", "_name_index")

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
        idx: Dict[str, Tuple[int, ...]] = {}
        tmp: Dict[str, List[int]] = {}
        for i, ch in enumerate(children):
            ch._parent = self
            if ch._name:
                tmp.setdefault(ch._name, []).append(i)
        for k, v in tmp.items():
            idx[k] = tuple(v)
        self._name_index: Dict[str, Tuple[int, ...]] = idx

    # --- factories ---

    @classmethod
    def from_data(cls, root: Data) -> "Asset":
        def _build(node: Data) -> Asset:
            ch = tuple(_build(c) for c in node.children())
            return cls(node.name(), node.get(), ch)

        return _build(root)

    @classmethod
    def from_native(cls, obj: Any, name: str = "") -> "Asset":
        tmp = Data(name)
        tmp.from_native(obj)
        return cls.from_data(tmp)

    @classmethod
    def from_bytes(cls, raw: bytes, codec: AssetCodec = DEFAULT_CODEC) -> "Asset":
        records = codec.decode(raw)
        if not records:
            return cls("", None, ())
        children_by_parent: List[List[int]] = [[] for _ in range(len(records))]
        for i, (parent_id, _name, _val) in enumerate(records):
            if parent_id >= 0:
                children_by_parent[parent_id].append(i)

        def _build(idx: int) -> Asset:
            _p, name, val = records[idx]
            ch = tuple(_build(ci) for ci in children_by_parent[idx])
            return cls(name, val, ch)

        return _build(0)

    @classmethod
    def open(cls, filepath: Union[str, Path], codec: AssetCodec = DEFAULT_CODEC) -> "Asset":
        return cls.from_bytes(Path(filepath).read_bytes(), codec)

    def to_bytes(self, codec: AssetCodec = DEFAULT_CODEC) -> bytes:
        records: List[Tuple[int, str, Any]] = []

        def _walk(node: Asset, parent_id: int) -> None:
            my_id = len(records)
            records.append((parent_id, node._name, node._value))
            for ch in node._children:
                _walk(ch, my_id)

        _walk(self, -1)
        return codec.encode(records)

    def save(self, filepath: Union[str, Path], codec: AssetCodec = DEFAULT_CODEC) -> None:
        Path(filepath).write_bytes(self.to_bytes(codec))

    def to_data(self, depth: int = -1) -> Data:
        def _build(node: Asset, cur_depth: int) -> Data:
            d_node = Data(node._name, node._value)
            if cur_depth != 0:
                nxt = -1 if cur_depth < 0 else cur_depth - 1
                for ch in node._children:
                    d_node.insert(_build(ch, nxt))
            return d_node

        return _build(self, depth)

    # --- read-only navigation & value access (mirrors Data read API) ---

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
        if not child._name:
            return to_key("", pos, key_sep)
        positions = self._name_index.get(child._name, ())
        overlap = positions.index(pos) if pos in positions else 0
        return to_key(child._name, overlap, key_sep)

    def count(self, name: Optional[str] = None) -> int:
        if name is None:
            return len(self._children)
        if name == "":
            return sum(1 for c in self._children if c._name == "")
        return len(self._name_index.get(name, ()))

    def size(self) -> int:
        return len(self._children)

    def empty(self) -> bool:
        return len(self._children) == 0

    def child(self, key_or_index: Union[int, str], overlap: int = 0) -> Optional["Asset"]:
        if isinstance(key_or_index, int):
            idx = key_or_index
            if idx < 0:
                idx += len(self._children)
            if 0 <= idx < len(self._children):
                return self._children[idx]
            return None
        if key_or_index == "":
            return self.child(overlap)
        positions = self._name_index.get(key_or_index)
        if not positions:
            return None
        if overlap < 0:
            overlap += len(positions)
        if 0 <= overlap < len(positions):
            return self._children[positions[overlap]]
        return None

    def children(
        self,
        name_or_offset: Union[str, int] = 0,
        limit: int = -1,
    ) -> List["Asset"]:
        if isinstance(name_or_offset, str):
            if name_or_offset == "":
                return [c for c in self._children if c._name == ""]
            return [self._children[i] for i in self._name_index.get(name_or_offset, ())]
        n = len(self._children)
        offset = name_or_offset
        if offset < 0:
            offset = max(0, n + offset)
        if offset >= n:
            return []
        if limit < 0:
            return list(self._children[offset:])
        return list(self._children[offset : offset + limit])

    def child_entries(self, offset: int = 0, limit: int = -1) -> List[Tuple[str, "Asset"]]:
        n = len(self._children)
        if offset < 0:
            offset = max(0, n + offset)
        if offset >= n:
            return []
        end = n if limit < 0 else min(n, offset + limit)
        seen: Dict[str, int] = {}
        out: List[Tuple[str, Asset]] = []
        for i, ch in enumerate(self._children):
            if ch._name:
                ov = seen.get(ch._name, 0)
                seen[ch._name] = ov + 1
                key = to_key(ch._name, ov)
            else:
                key = to_key("", i)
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
        name, idx = parse_key(key, key_sep)
        return self.child(idx) if not name else self.child(name, idx)

    def find(self, path: str, path_sep: str = PATH_SEP, key_sep: str = KEY_SEP) -> Optional["Asset"]:
        cur: Optional[Asset] = self
        for seg in split_path(path, path_sep):
            if cur is None:
                return None
            cur = cur.find_key(seg, key_sep)
        return cur

    at = find  # Read-only: at() is observational on Asset, matching C++ Node<Asset>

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
