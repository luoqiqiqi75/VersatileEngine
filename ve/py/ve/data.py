"""Pure Python VE Data layer — reactive ordered tree with signal bubbling."""

from __future__ import annotations

from contextlib import contextmanager
from dataclasses import dataclass
from enum import IntFlag
import asyncio
from typing import Any, Callable, Dict, Iterator, List, Optional, Sequence, Tuple, Union, TYPE_CHECKING

if TYPE_CHECKING:
    from .asset import Asset

PATH_SEP = "/"
KEY_SEP = "#"

DATA_CHANGED = 0xFFFF0010
DATA_ADDED = 0xFFFF0011
DATA_REMOVED = 0xFFFF0012
DATA_ACTIVATED = 0xFFFF001F


class CopyFlag(IntFlag):
    INSERT = 0x01
    REMOVE = 0x02
    UPDATE = 0x04
    REPLACE = 0x08
    DEFAULT = INSERT | REPLACE
    STRICT = DEFAULT | REMOVE


COPY_INSERT = CopyFlag.INSERT
COPY_REMOVE = CopyFlag.REMOVE
COPY_UPDATE = CopyFlag.UPDATE
COPY_REPLACE = CopyFlag.REPLACE
COPY_DEFAULT = CopyFlag.DEFAULT
COPY_STRICT = CopyFlag.STRICT


@dataclass(frozen=True)
class DataEvent:
    signal: int
    source: "Data"
    target: "Data"
    path: str
    op: str
    value: Any = None
    old_value: Any = None
    key: str = ""
    index: int = -1
    overlap: int = 0
    origin: Optional[str] = None


def parse_key(key: str, key_sep: str = KEY_SEP) -> Tuple[str, int]:
    """Parse 'name', 'name#N', or '#N' into (name, index)."""
    if not key:
        return ("", 0)
    pos = key.rfind(key_sep)
    if pos == -1:
        return (key, 0)
    suffix = key[pos + 1 :]
    if suffix and (suffix.isdigit() or (suffix.startswith("-") and suffix[1:].isdigit())):
        return (key[:pos], int(suffix))
    return (key, 0)


def to_key(name: str, index: int = 0, key_sep: str = KEY_SEP) -> str:
    if not name:
        return f"{key_sep}{index}"
    return name if index == 0 else f"{name}{key_sep}{index}"


def split_path(path: str, path_sep: str = PATH_SEP) -> List[str]:
    if not path:
        return []
    return [seg for seg in path.split(path_sep) if seg]


def _values_equal(a: Any, b: Any) -> bool:
    if type(a) is bool or type(b) is bool:
        return type(a) is type(b) and a == b
    return a == b


class _BatchState:
    def __init__(self) -> None:
        self.depth: int = 0
        self.origin: Optional[str] = None
        self.flush_hooks: List[Callable[[], None]] = []

    def add_flush_hook(self, fn: Callable[[], None]) -> Callable[[], None]:
        self.flush_hooks.append(fn)

        def remove() -> None:
            if fn in self.flush_hooks:
                self.flush_hooks.remove(fn)

        return remove

    def notify_flush(self) -> None:
        for fn in list(self.flush_hooks):
            fn()


_batch_state = _BatchState()


@contextmanager
def batch(origin: Optional[str] = None) -> Iterator[None]:
    """Coalesce remote sync frames while mutating many Data nodes."""
    prev_origin = _batch_state.origin
    if origin is not None:
        _batch_state.origin = origin
    _batch_state.depth += 1
    try:
        yield
    finally:
        _batch_state.depth -= 1
        if _batch_state.depth == 0:
            _batch_state.origin = None
            _batch_state.notify_flush()
        else:
            _batch_state.origin = prev_origin


def current_batch_depth() -> int:
    return _batch_state.depth


def current_origin() -> Optional[str]:
    return _batch_state.origin


def add_batch_flush_hook(fn: Callable[[], None]) -> Callable[[], None]:
    return _batch_state.add_flush_hook(fn)


class Data:
    """Mutable reactive ordered tree node aligned with C++ ve::Data."""

    __slots__ = (
        "_name",
        "_value",
        "_parent",
        "_children",
        "_name_index",
        "_watching",
        "_silent",
        "_listeners",
        "_index_dirty",
    )

    def __init__(self, name: str = "", value: Any = None) -> None:
        self._name: str = name
        self._value: Any = value
        self._parent: Optional[Data] = None
        self._children: List[Data] = []
        self._name_index: Dict[str, List[int]] = {}
        self._watching: bool = False
        self._silent: bool = False
        self._listeners: Dict[int, List[Callable[..., Any]]] = {}
        self._index_dirty: bool = False

    # --- identity & navigation ---

    def name(self) -> str:
        return self._name

    def parent(self, level: int = 1) -> Optional["Data"]:
        cur: Optional[Data] = self
        for _ in range(level):
            if cur is None:
                return None
            cur = cur._parent
        return cur

    def is_ancestor_of(self, other: Optional["Data"]) -> bool:
        cur = other._parent if other is not None else None
        while cur is not None:
            if cur is self:
                return True
            cur = cur._parent
        return False

    def path(self, ancestor: Optional["Data"] = None, path_sep: str = PATH_SEP) -> str:
        parts: List[str] = []
        cur: Optional[Data] = self
        while cur is not None and cur is not ancestor and cur._parent is not None:
            parts.append(cur._parent.key_of(cur))
            cur = cur._parent
        parts.reverse()
        return path_sep.join(parts)

    def _ensure_index(self) -> None:
        if not self._index_dirty:
            return
        idx: Dict[str, List[int]] = {}
        for i, ch in enumerate(self._children):
            if ch._name:
                idx.setdefault(ch._name, []).append(i)
        self._name_index = idx
        self._index_dirty = False

    def index_of(self, child: "Data") -> int:
        try:
            return self._children.index(child)
        except ValueError:
            return -1

    def key_of(self, child: "Data", key_sep: str = KEY_SEP) -> str:
        pos = self.index_of(child)
        if pos < 0:
            return ""
        if not child._name:
            return to_key("", pos, key_sep)
        self._ensure_index()
        positions = self._name_index.get(child._name, [])
        overlap = positions.index(pos) if pos in positions else 0
        return to_key(child._name, overlap, key_sep)

    # --- children read ---

    def count(self, name: Optional[str] = None) -> int:
        if name is None:
            return len(self._children)
        if name == "":
            return sum(1 for c in self._children if c._name == "")
        self._ensure_index()
        return len(self._name_index.get(name, ()))

    def size(self) -> int:
        return len(self._children)

    def empty(self) -> bool:
        return len(self._children) == 0

    def child(self, key_or_index: Union[int, str], overlap: int = 0) -> Optional["Data"]:
        if isinstance(key_or_index, int):
            idx = key_or_index
            if idx < 0:
                idx += len(self._children)
            if 0 <= idx < len(self._children):
                return self._children[idx]
            return None
        name = key_or_index
        if name == "":
            return self.child(overlap)
        self._ensure_index()
        positions = self._name_index.get(name)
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
    ) -> List["Data"]:
        if isinstance(name_or_offset, str):
            self._ensure_index()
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

    def child_entries(self, offset: int = 0, limit: int = -1) -> List[Tuple[str, "Data"]]:
        self._ensure_index()
        n = len(self._children)
        if offset < 0:
            offset = max(0, n + offset)
        if offset >= n:
            return []
        end = n if limit < 0 else min(n, offset + limit)
        # Precompute overlap rank for each index in O(N)
        seen: Dict[str, int] = {}
        out: List[Tuple[str, Data]] = []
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
        """Alias for child_names()."""
        return self.child_names()

    def ls(self, offset: int = 0, limit: int = -1) -> List[str]:
        """List direct child keys in insertion order (matches VE REPL `ls`)."""
        return [k for k, _ in self.child_entries(offset, limit)]

    def keys(self, offset: int = 0, limit: int = -1) -> List[str]:
        """Alias for ls()."""
        return self.ls(offset, limit)

    def has(self, key: str) -> bool:
        return self.find_key(key) is not None

    def first(self) -> Optional["Data"]:
        return self._children[0] if self._children else None

    def last(self) -> Optional["Data"]:
        return self._children[-1] if self._children else None

    def sibling(self, offset: int) -> Optional["Data"]:
        if self._parent is None:
            return None
        idx = self._parent.index_of(self)
        if idx < 0:
            return None
        target = idx + offset
        if 0 <= target < len(self._parent._children):
            return self._parent._children[target]
        return None

    def prev(self) -> Optional["Data"]:
        return self.sibling(-1)

    def next(self) -> Optional["Data"]:
        return self.sibling(1)

    def __iter__(self) -> Iterator["Data"]:
        return iter(self._children)

    def __len__(self) -> int:
        return len(self._children)

    def __getitem__(self, key: Union[int, str]) -> Optional["Data"]:
        if isinstance(key, int):
            return self.child(key)
        return self.find_key(key)

    # --- key & path lookup (2x2: find/get read-only, at/set mutating) ---

    def find_key(self, key: str, key_sep: str = KEY_SEP) -> Optional["Data"]:
        name, idx = parse_key(key, key_sep)
        return self.child(idx) if not name else self.child(name, idx)

    def at_key(self, key_or_index: Union[int, str], overlap: int = 0, key_sep: str = KEY_SEP) -> "Data":
        if isinstance(key_or_index, int):
            idx = key_or_index
            if idx < 0:
                idx = max(0, len(self._children) + idx)
            while len(self._children) <= idx:
                self.append("")
            return self._children[idx]
        if overlap != 0:
            name, idx = key_or_index, overlap
        else:
            name, idx = parse_key(key_or_index, key_sep)
        if not name:
            if idx < 0:
                idx = max(0, len(self._children) + idx)
            while len(self._children) <= idx:
                self.append("")
            return self._children[idx]
        existing = self.child(name, idx)
        if existing is not None:
            return existing
        cur_cnt = self.count(name)
        target_cnt = idx + 1
        last_node: Optional[Data] = None
        for _ in range(target_cnt - cur_cnt):
            last_node = self.append(name)
        assert last_node is not None
        return last_node

    def find(self, path: str, path_sep: str = PATH_SEP, key_sep: str = KEY_SEP) -> Optional["Data"]:
        cur: Optional[Data] = self
        for seg in split_path(path, path_sep):
            if cur is None:
                return None
            cur = cur.find_key(seg, key_sep)
        return cur

    def at(
        self,
        path_or_index: Union[str, int],
        overlap: int = 0,
        path_sep: str = PATH_SEP,
        key_sep: str = KEY_SEP,
    ) -> "Data":
        if isinstance(path_or_index, int):
            return self.at_key(path_or_index)
        if overlap != 0:
            return self.at_key(path_or_index, overlap, key_sep)
        cur: Data = self
        for seg in split_path(path_or_index, path_sep):
            cur = cur.at_key(seg, 0, key_sep)
        return cur

    # --- value get / set / update ---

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

    def set(self, path_or_value: Any, value: Any = _batch_state) -> "Data":
        """set(value) writes own value; set(path, value) writes child at path (auto-creates)."""
        if value is _batch_state:
            old = self._value
            self._value = path_or_value
            self._emit_change(DATA_CHANGED, "set", value=self._value, old_value=old)
            return self
        target = self.at(path_or_value)
        target.set(value)
        return self

    def update(self, path_or_value: Any, value: Any = _batch_state) -> bool:
        """Write only if value differs; suppresses DATA_CHANGED when unchanged."""
        if value is _batch_state:
            if _values_equal(self._value, path_or_value):
                return False
            self.set(path_or_value)
            return True
        target = self.at(path_or_value)
        return target.update(value)

    # --- child mutations ---

    def insert(self, child: "Data", index: int = -1) -> bool:
        if child is self or child.is_ancestor_of(self):
            return False
        if child._parent is not None:
            child._parent.take(child)
        n = len(self._children)
        if index < 0:
            pos = max(0, n + index + 1)
        else:
            pos = min(n, index)
        child._parent = self
        self._children.insert(pos, child)
        if pos == n and not self._index_dirty:
            if child._name:
                self._name_index.setdefault(child._name, []).append(pos)
        else:
            self._index_dirty = True
        key = self.key_of(child)
        self._emit_change(DATA_ADDED, "add", key=key, index=pos, overlap=0, value=child)
        return True

    def append(self, name: str = "", overlap: int = 0) -> "Data":
        if overlap > 0:
            return self.at_key(name, overlap)
        node = Data(name)
        self.insert(node, -1)
        return node

    def take(self, target: Union["Data", int, str], overlap: int = 0) -> Optional["Data"]:
        node = target if isinstance(target, Data) else self.child(target, overlap)
        if node is None or node._parent is not self:
            return None
        pos = self.index_of(node)
        if pos < 0:
            return None
        key = self.key_of(node)
        self._children.pop(pos)
        node._parent = None
        self._index_dirty = True
        self._emit_change(DATA_REMOVED, "remove", key=key, index=pos, overlap=0, old_value=node)
        return node

    def remove(self, target: Union["Data", int, str], overlap: Optional[int] = None) -> bool:
        if isinstance(target, str) and overlap is None:
            matches = self.children(target)
            if not matches:
                return False
            for m in reversed(matches):
                self.take(m)
            return True
        taken = self.take(target, 0 if overlap is None else overlap)
        return taken is not None

    def erase(self, path: str) -> bool:
        node = self.find(path)
        if node is None or node._parent is None:
            return False
        return node._parent.take(node) is not None

    def rm(self, target: Union["Data", int, str]) -> bool:
        """Short alias for erase/remove (matches VE REPL `rm`)."""
        if isinstance(target, str) and (PATH_SEP in target or KEY_SEP in target):
            return self.erase(target)
        return self.remove(target)

    def clear(self) -> None:
        if not self._children:
            return
        cnt = len(self._children)
        for ch in self._children:
            ch._parent = None
        self._children.clear()
        self._name_index.clear()
        self._index_dirty = False
        self._emit_change(DATA_REMOVED, "clear", key="#0", index=0, overlap=cnt - 1)

    # --- copy / tree conversion / asset import ---

    def copy(self, other: "Data", copy_flags: int = COPY_DEFAULT, depth: int = -1) -> "Data":
        """Synchronize this Data node from another Data node preserving existing node identity."""
        do_insert = bool(copy_flags & COPY_INSERT)
        do_remove = bool(copy_flags & COPY_REMOVE)
        do_update = bool(copy_flags & COPY_UPDATE)
        do_replace = bool(copy_flags & COPY_REPLACE)

        if depth != 0:
            other_entries = other.child_entries()
            other_keys = {k for k, _ in other_entries}

            if do_remove:
                to_remove = [ch for k, ch in self.child_entries() if k not in other_keys]
                for ch in to_remove:
                    self.take(ch)

            next_depth = -1 if depth < 0 else depth - 1
            for k, src_child in other_entries:
                dst_child = self.find_key(k)
                if dst_child is None:
                    if not do_insert:
                        continue
                    dst_child = self.append(src_child._name)
                dst_child.copy(src_child, copy_flags, next_depth)

        if do_replace or self._value is None:
            if do_update:
                self.update(other._value)
            else:
                self.set(other._value)
        return self

    def from_asset(self, src: "Asset", copy_flags: int = COPY_DEFAULT, depth: int = -1) -> "Data":
        tmp = src.to_data(depth)
        return self.copy(tmp, copy_flags, depth)

    def to_native(self, depth: int = -1, auto_ignore: bool = True) -> Any:
        """Convert this Data node or subtree to native Python dict / list / scalar."""
        if depth == 0 or not self._children:
            return self._value
        visible = [c for c in self._children if not (auto_ignore and c._name.startswith("_"))]
        if not visible:
            return self._value
        next_depth = -1 if depth < 0 else depth - 1
        if all(c._name == "" for c in visible):
            return [c.to_native(next_depth, auto_ignore) for c in visible]
        out: Dict[str, Any] = {}
        seen: Dict[str, int] = {}
        for i, c in enumerate(visible):
            if c._name:
                ov = seen.get(c._name, 0)
                seen[c._name] = ov + 1
                key = to_key(c._name, ov)
            else:
                key = to_key("", i)
            out[key] = c.to_native(next_depth, auto_ignore)
        return out

    def from_native(self, val: Any, copy_flags: int = COPY_DEFAULT) -> "Data":
        """Import any native Python value (scalar, list, or nested dict) into this Data node."""
        tmp = _native_to_data(self._name, val)
        return self.copy(tmp, copy_flags)

    def to_wire_tree(self, depth: int = -1, auto_ignore: bool = False) -> List[Any]:
        """Compact lossless array wire format: [name] | [name, val] | [name, val, [children...]]."""
        if depth != 0 and self._children:
            next_depth = -1 if depth < 0 else depth - 1
            ch = [
                c.to_wire_tree(next_depth, auto_ignore)
                for c in self._children
                if not (auto_ignore and c._name.startswith("_"))
            ]
            if ch:
                return [self._name, self._value, ch]
        if self._value is None:
            return [self._name]
        return [self._name, self._value]

    @classmethod
    def from_wire_tree(cls, wire: Union[List[Any], Dict[str, Any]]) -> "Data":
        if isinstance(wire, list):
            name = wire[0] if len(wire) > 0 else ""
            val = wire[1] if len(wire) > 1 else None
            node = cls(name, val)
            if len(wire) > 2 and wire[2]:
                for ch_wire in wire[2]:
                    child = cls.from_wire_tree(ch_wire)
                    child._parent = node
                    node._children.append(child)
                node._index_dirty = True
            return node
        # Legacy dict fallback
        node = cls(wire.get("n", ""), wire.get("v", None))
        for ch_wire in wire.get("c", ()):
            child = cls.from_wire_tree(ch_wire)
            child._parent = node
            node._children.append(child)
        node._index_dirty = True
        return node

    def dump(self, depth: int = -1, indent: int = 2) -> str:
        """Lossless debug text tree aligned with C++ ve::Data::dump()."""
        lines: List[str] = []

        def _walk(node: Data, level: int, key_label: str) -> None:
            pad = " " * (level * indent)
            val_str = "" if node._value is None else f" = {node._value!r}"
            lines.append(f"{pad}{key_label}{val_str}")
            if depth >= 0 and level >= depth:
                return
            for k, ch in node.child_entries():
                _walk(ch, level + 1, k)

        root_label = self._parent.key_of(self) if self._parent is not None else (self._name or "/")
        _walk(self, 0, root_label)
        return "\n".join(lines)

    def tree(self, depth: int = -1, indent: int = 2) -> str:
        """Short alias for dump() (matches VE REPL `tree`)."""
        return self.dump(depth, indent)

    def pwd(self) -> str:
        return self.path()

    def cd(self, path: str, path_sep: str = PATH_SEP, key_sep: str = KEY_SEP) -> Optional["Data"]:
        return self.find(path, path_sep, key_sep)

    def up(self, levels: int = 1) -> Optional["Data"]:
        return self if levels <= 0 else self.parent(levels)

    def mk(self, path: str, path_sep: str = PATH_SEP, key_sep: str = KEY_SEP) -> "Data":
        return self.at(path, 0, path_sep, key_sep)

    def mk_path(self, path: str, path_sep: str = PATH_SEP, key_sep: str = KEY_SEP) -> "Data":
        return self.at(path, 0, path_sep, key_sep)

    def cp(self, other: "Data", copy_flags: int = COPY_DEFAULT, depth: int = -1) -> "Data":
        return self.copy(other, copy_flags, depth)

    # --- signals & bubbling ---

    def is_watching(self) -> bool:
        return self._watching

    def watch(self, on: bool = True) -> "Data":
        self._watching = on
        return self

    def watch_all(self, on: bool = True) -> "Data":
        self._watching = on
        for ch in self._children:
            ch.watch_all(on)
        return self

    def is_silent(self) -> bool:
        return self._silent

    def silent(self, on: bool = True) -> "Data":
        self._silent = on
        return self

    def silent_all(self, on: bool = True) -> "Data":
        self._silent = on
        for ch in self._children:
            ch.silent_all(on)
        return self

    def on(self, signal: int, fn: Callable[..., Any]) -> Callable[[], None]:
        lst = self._listeners.setdefault(signal, [])
        lst.append(fn)

        def unsub() -> None:
            cur = self._listeners.get(signal)
            if cur and fn in cur:
                cur.remove(fn)

        return unsub

    connect = on

    def once(self, signal: int, fn: Callable[..., Any]) -> Callable[[], None]:
        unsub_ref: List[Callable[[], None]] = []

        def wrapper(*args: Any) -> None:
            if unsub_ref:
                unsub_ref[0]()
            fn(*args)

        unsub = self.on(signal, wrapper)
        unsub_ref.append(unsub)
        return unsub

    def on_changed(self, fn: Callable[..., Any]) -> Callable[[], None]:
        return self.on(DATA_CHANGED, fn)

    def on_added(self, fn: Callable[..., Any]) -> Callable[[], None]:
        return self.on(DATA_ADDED, fn)

    def on_removed(self, fn: Callable[..., Any]) -> Callable[[], None]:
        return self.on(DATA_REMOVED, fn)

    def on_activated(self, fn: Callable[..., Any]) -> Callable[[], None]:
        return self.on(DATA_ACTIVATED, fn)

    def then(self) -> "asyncio.Future[DataEvent]":
        """Await the next DATA_CHANGED event on this node."""
        loop = asyncio.get_running_loop()
        fut: asyncio.Future[DataEvent] = loop.create_future()

        def handler(ev: DataEvent) -> None:
            if not fut.done():
                fut.set_result(ev)

        unsub = self.once(DATA_CHANGED, handler)
        fut.add_done_callback(lambda _: unsub())
        return fut

    def activate(self, signal: int, source: Optional["Data"] = None, event: Optional[DataEvent] = None) -> None:
        src = source or self
        ev = event or DataEvent(
            signal=signal,
            source=src,
            target=self,
            path=src.path(),
            op="activate",
            value=src._value,
            origin=current_origin(),
        )
        cur: Optional[Data] = self
        while cur is not None:
            if cur._silent:
                break
            if cur._watching:
                cur._dispatch(DATA_ACTIVATED, ev)
            cur = cur._parent

    def _dispatch(self, signal: int, ev: DataEvent) -> None:
        listeners = self._listeners.get(signal)
        if not listeners:
            return
        for fn in list(listeners):
            fn(ev)

    def _emit_change(
        self,
        signal: int,
        op: str,
        *,
        value: Any = None,
        old_value: Any = None,
        key: str = "",
        index: int = -1,
        overlap: int = 0,
    ) -> None:
        if self._silent:
            return
        ev = DataEvent(
            signal=signal,
            source=self,
            target=self,
            path=self.path(),
            op=op,
            value=value,
            old_value=old_value,
            key=key,
            index=index,
            overlap=overlap,
            origin=current_origin(),
        )
        self._dispatch(signal, ev)
        self.activate(signal, self, ev)

    def __repr__(self) -> str:
        return f"Data(path={self.path()!r}, value={self._value!r}, count={len(self._children)})"


def _native_to_data(name: str, obj: Any) -> Data:
    node = Data(name)
    if isinstance(obj, dict):
        for k, v in obj.items():
            ch = _native_to_data(str(k), v)
            ch._parent = node
            node._children.append(ch)
        node._index_dirty = True
    elif isinstance(obj, list):
        for v in obj:
            ch = _native_to_data("", v)
            ch._parent = node
            node._children.append(ch)
        node._index_dirty = True
    else:
        node._value = obj
    return node


_global_root = Data("")


class _DataNamespace:
    @staticmethod
    def root() -> Data:
        return _global_root

    @staticmethod
    def reset() -> Data:
        global _global_root
        _global_root = Data("")
        return _global_root


data = _DataNamespace()


def d(path: str = "", auto_create: bool = True) -> Optional[Data]:
    """Global mutable Data accessor, symmetric with C++ ve::d(path)."""
    if not path:
        return _global_root
    return _global_root.at(path) if auto_create else _global_root.find(path)
