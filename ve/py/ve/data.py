"""Pure Python VE Data layer — reactive ordered tree with signal bubbling.

Optimized for CPython memory and hot-path speed:
  - Leaf nodes allocate zero child lists, name-index dicts, or listener dicts.
  - Unique child names store raw int indices (upgrading to List[int] only on same-name overlap).
  - Mutations skip path/key/DataEvent allocation when no listener or watching ancestor exists.
  - find(path) inlines the common named-segment lookup without nested call overhead.
"""

from __future__ import annotations

import asyncio
from contextlib import contextmanager
from dataclasses import dataclass
from enum import IntFlag
from typing import Any, Callable, Dict, Iterator, List, Optional, Tuple, Union, TYPE_CHECKING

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

_EMPTY_CHILDREN: Tuple["Data", ...] = ()
_UNSET = object()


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
    if a is b:
        return True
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


NameSlot = Union[int, List[int]]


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
        "_has_overlap",
    )

    def __init__(self, name: str = "", value: Any = None) -> None:
        self._name: str = name
        self._value: Any = value
        self._parent: Optional[Data] = None
        self._children: Optional[List[Data]] = None
        self._name_index: Optional[Dict[str, NameSlot]] = None
        self._watching: bool = False
        self._silent: bool = False
        self._listeners: Optional[Dict[int, List[Callable[..., Any]]]] = None
        self._index_dirty: bool = False
        self._has_overlap: bool = False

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

    def _ensure_index(self) -> Optional[Dict[str, NameSlot]]:
        children = self._children
        if not children:
            self._name_index = None
            self._index_dirty = False
            self._has_overlap = False
            return None
        if not self._index_dirty and self._name_index is not None:
            return self._name_index
        idx: Dict[str, NameSlot] = {}
        has_overlap = False
        for i, ch in enumerate(children):
            nm = ch._name
            if nm:
                existing = idx.get(nm)
                if existing is None:
                    idx[nm] = i
                else:
                    has_overlap = True
                    if type(existing) is int:
                        idx[nm] = [existing, i]
                    else:
                        existing.append(i)
        self._name_index = idx
        self._index_dirty = False
        self._has_overlap = has_overlap
        return idx

    def index_of(self, child: "Data") -> int:
        children = self._children
        if not children or child._parent is not self:
            return -1
        nm = child._name
        if nm and not self._index_dirty and self._name_index is not None:
            slot = self._name_index.get(nm)
            if slot is None:
                return -1
            if type(slot) is int:
                return slot if children[slot] is child else -1
            for idx in slot:
                if children[idx] is child:
                    return idx
            return -1
        try:
            return children.index(child)
        except ValueError:
            return -1

    def key_of(self, child: "Data", key_sep: str = KEY_SEP) -> str:
        children = self._children
        if not children or child._parent is not self:
            return ""
        nm = child._name
        if not nm:
            pos = self.index_of(child)
            return "" if pos < 0 else to_key("", pos, key_sep)
        if not self._has_overlap:
            return nm
        idx = self._ensure_index()
        slot = idx.get(nm) if idx is not None else None
        if slot is None:
            return ""
        if type(slot) is int:
            return nm if children[slot] is child else ""
        for ov, pos in enumerate(slot):
            if children[pos] is child:
                return to_key(nm, ov, key_sep)
        return ""

    # --- children read ---

    def count(self, name: Optional[str] = None) -> int:
        children = self._children
        if not children:
            return 0
        if name is None:
            return len(children)
        if name == "":
            return sum(1 for c in children if c._name == "")
        idx = self._ensure_index()
        if idx is None:
            return 0
        slot = idx.get(name)
        if slot is None:
            return 0
        return 1 if type(slot) is int else len(slot)

    def size(self) -> int:
        return len(self._children) if self._children else 0

    def empty(self) -> bool:
        return not self._children

    def child(self, key_or_index: Union[int, str], overlap: int = 0) -> Optional["Data"]:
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
        nidx = self._ensure_index()
        if nidx is None:
            return None
        slot = nidx.get(key_or_index)
        if slot is None:
            return None
        if type(slot) is int:
            return children[slot] if overlap == 0 or overlap == -1 else None
        if overlap < 0:
            overlap += len(slot)
        if 0 <= overlap < len(slot):
            return children[slot[overlap]]
        return None

    def children(
        self,
        name_or_offset: Union[str, int] = 0,
        limit: int = -1,
    ) -> List["Data"]:
        children = self._children
        if not children:
            return []
        if isinstance(name_or_offset, str):
            if name_or_offset == "":
                return [c for c in children if c._name == ""]
            nidx = self._ensure_index()
            if nidx is None:
                return []
            slot = nidx.get(name_or_offset)
            if slot is None:
                return []
            return [children[slot]] if type(slot) is int else [children[i] for i in slot]
        n = len(children)
        offset = name_or_offset
        if offset < 0:
            offset = max(0, n + offset)
        if offset >= n:
            return []
        if limit < 0:
            return list(children[offset:])
        return list(children[offset : offset + limit])

    def child_entries(self, offset: int = 0, limit: int = -1) -> List[Tuple[str, "Data"]]:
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
        out: List[Tuple[str, Data]] = []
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
        children = self._children
        if not children:
            return []
        seen = set()
        out: List[str] = []
        for ch in children:
            nm = ch._name
            if nm and nm not in seen:
                seen.add(nm)
                out.append(nm)
        return out

    def children_names(self) -> List[str]:
        return self.child_names()

    def ls(self, offset: int = 0, limit: int = -1) -> List[str]:
        return [k for k, _ in self.child_entries(offset, limit)]

    def keys(self, offset: int = 0, limit: int = -1) -> List[str]:
        return self.ls(offset, limit)

    def has(self, key: str) -> bool:
        return self.find_key(key) is not None

    def first(self) -> Optional["Data"]:
        return self._children[0] if self._children else None

    def last(self) -> Optional["Data"]:
        return self._children[-1] if self._children else None

    def sibling(self, offset: int) -> Optional["Data"]:
        p = self._parent
        if p is None or not p._children:
            return None
        idx = p.index_of(self)
        if idx < 0:
            return None
        target = idx + offset
        if 0 <= target < len(p._children):
            return p._children[target]
        return None

    def prev(self) -> Optional["Data"]:
        return self.sibling(-1)

    def next(self) -> Optional["Data"]:
        return self.sibling(1)

    def __iter__(self) -> Iterator["Data"]:
        return iter(self._children if self._children is not None else _EMPTY_CHILDREN)

    def __len__(self) -> int:
        return len(self._children) if self._children else 0

    def __getitem__(self, key: Union[int, str]) -> Optional["Data"]:
        if isinstance(key, int):
            return self.child(key)
        return self.find_key(key)

    # --- key & path lookup (fast inline hot path) ---

    def find_key(self, key: str, key_sep: str = KEY_SEP) -> Optional["Data"]:
        children = self._children
        if not children:
            return None
        if key_sep not in key:
            nidx = self._name_index if not self._index_dirty else self._ensure_index()
            if nidx is None:
                return None
            slot = nidx.get(key)
            if slot is None:
                return None
            return children[slot] if type(slot) is int else children[slot[0]]
        name, idx = parse_key(key, key_sep)
        return self.child(idx) if not name else self.child(name, idx)

    def at_key(self, key_or_index: Union[int, str], overlap: int = 0, key_sep: str = KEY_SEP) -> "Data":
        if isinstance(key_or_index, int):
            idx = key_or_index
            n = len(self._children) if self._children else 0
            if idx < 0:
                idx = max(0, n + idx)
            while (len(self._children) if self._children else 0) <= idx:
                self.append("")
            assert self._children is not None
            return self._children[idx]
        if overlap == 0 and key_sep not in key_or_index:
            children = self._children
            if children:
                nidx = self._name_index if not self._index_dirty else self._ensure_index()
                if nidx is not None:
                    slot = nidx.get(key_or_index)
                    if slot is not None:
                        return children[slot] if type(slot) is int else children[slot[0]]
            return self.append(key_or_index)
        if overlap != 0:
            name, idx = key_or_index, overlap
        else:
            name, idx = parse_key(key_or_index, key_sep)
        if not name:
            n = len(self._children) if self._children else 0
            if idx < 0:
                idx = max(0, n + idx)
            while (len(self._children) if self._children else 0) <= idx:
                self.append("")
            assert self._children is not None
            return self._children[idx]
        existing = self.child(name, idx)
        if existing is not None:
            return existing
        cur_cnt = self.count(name)
        last_node: Optional[Data] = None
        for _ in range(idx + 1 - cur_cnt):
            last_node = self.append(name)
        assert last_node is not None
        return last_node

    def find(self, path: str, path_sep: str = PATH_SEP, key_sep: str = KEY_SEP) -> Optional["Data"]:
        if not path:
            return self
        cur: Data = self
        for seg in path.split(path_sep):
            if not seg:
                continue
            children = cur._children
            if not children:
                return None
            if key_sep not in seg:
                nidx = cur._name_index if not cur._index_dirty else cur._ensure_index()
                if nidx is None:
                    return None
                slot = nidx.get(seg)
                if slot is None:
                    return None
                cur = children[slot] if type(slot) is int else children[slot[0]]
            else:
                nxt = cur.find_key(seg, key_sep)
                if nxt is None:
                    return None
                cur = nxt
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
        if not path_or_index:
            return self
        cur: Data = self
        for seg in path_or_index.split(path_sep):
            if seg:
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

    def set(self, path_or_value: Any, value: Any = _UNSET) -> "Data":
        if value is _UNSET:
            old = self._value
            self._value = path_or_value
            if self._needs_emit(DATA_CHANGED):
                self._emit_change(DATA_CHANGED, "set", value=self._value, old_value=old)
            return self
        target = self.at(path_or_value)
        target.set(value)
        return self

    def update(self, path_or_value: Any, value: Any = _UNSET) -> bool:
        if value is _UNSET:
            if _values_equal(self._value, path_or_value):
                return False
            old = self._value
            self._value = path_or_value
            if self._needs_emit(DATA_CHANGED):
                self._emit_change(DATA_CHANGED, "set", value=self._value, old_value=old)
            return True
        target = self.at(path_or_value)
        return target.update(value)

    # --- child mutations ---

    def insert(self, child: "Data", index: int = -1) -> bool:
        if child is self or (child._children and child.is_ancestor_of(self)):
            return False
        if child._parent is not None:
            child._parent.take(child)
        children = self._children
        if children is None:
            children = []
            self._children = children
        n = len(children)
        if index < 0:
            pos = n if index == -1 else max(0, n + index + 1)
        else:
            pos = min(n, index)
        child._parent = self
        nm = child._name
        if pos == n:
            children.append(child)
            if nm:
                if not self._index_dirty:
                    nidx = self._name_index
                    if nidx is None:
                        nidx = {}
                        self._name_index = nidx
                    slot = nidx.get(nm)
                    if slot is None:
                        nidx[nm] = pos
                    else:
                        self._has_overlap = True
                        if type(slot) is int:
                            nidx[nm] = [slot, pos]
                        else:
                            slot.append(pos)
                else:
                    self._has_overlap = True
        else:
            children.insert(pos, child)
            self._index_dirty = True
            if nm:
                self._has_overlap = True

        if self._needs_emit(DATA_ADDED):
            if not nm:
                key = f"#{pos}"
            elif pos == n and not self._index_dirty and self._name_index is not None:
                slot = self._name_index.get(nm)
                key = nm if (slot is None or type(slot) is int) else f"{nm}#{len(slot) - 1}"
            else:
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
        children = self._children
        if not children:
            return None
        node = target if isinstance(target, Data) else self.child(target, overlap)
        if node is None or node._parent is not self:
            return None
        last_idx = len(children) - 1
        if children[last_idx] is node:
            pos = last_idx
        else:
            pos = self.index_of(node)
            if pos < 0:
                return None
        need = self._needs_emit(DATA_REMOVED)
        nm = node._name
        if need:
            if not nm:
                key = f"#{pos}"
            elif not self._has_overlap:
                key = nm
            elif not self._index_dirty and self._name_index is not None:
                slot = self._name_index.get(nm)
                if slot is None or type(slot) is int:
                    key = nm
                else:
                    ov = slot.index(pos) if pos in slot else 0
                    key = nm if ov == 0 else f"{nm}#{ov}"
            else:
                total = 0
                rank = 0
                for i, c in enumerate(children):
                    if c._name == nm:
                        if i == pos:
                            rank = total
                        total += 1
                key = nm if total <= 1 or rank == 0 else f"{nm}#{rank}"
        else:
            key = ""
        if pos == last_idx:
            children.pop()
            if not self._index_dirty and self._name_index is not None and nm:
                slot = self._name_index.get(nm)
                if type(slot) is int:
                    del self._name_index[nm]
                elif slot is not None:
                    slot.pop()
                    if len(slot) == 1:
                        self._name_index[nm] = slot[0]
                    elif not slot:
                        del self._name_index[nm]
        else:
            children.pop(pos)
            self._index_dirty = True
        node._parent = None
        if not children:
            self._children = None
            self._name_index = None
            self._index_dirty = False
            self._has_overlap = False
        if need:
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
        return self.take(target, 0 if overlap is None else overlap) is not None

    def erase(self, path: str) -> bool:
        node = self.find(path)
        if node is None or node._parent is None:
            return False
        return node._parent.take(node) is not None

    def rm(self, target: Union["Data", int, str]) -> bool:
        if isinstance(target, str) and (PATH_SEP in target or KEY_SEP in target):
            return self.erase(target)
        return self.remove(target)

    def clear(self) -> None:
        if not self._children:
            return
        cnt = len(self._children)
        for ch in self._children:
            ch._parent = None
        self._children = None
        self._name_index = None
        self._index_dirty = False
        self._has_overlap = False
        if self._needs_emit(DATA_REMOVED):
            self._emit_change(DATA_REMOVED, "clear", key="#0", index=0, overlap=cnt - 1)

    # --- copy / native conversion / asset import ---

    def copy(self, other: "Data", copy_flags: int = COPY_DEFAULT, depth: int = -1) -> "Data":
        do_insert = bool(copy_flags & COPY_INSERT)
        do_remove = bool(copy_flags & COPY_REMOVE)
        do_update = bool(copy_flags & COPY_UPDATE)
        do_replace = bool(copy_flags & COPY_REPLACE)

        if depth != 0:
            other_entries = other.child_entries()
            if do_remove and self._children:
                other_keys = {k for k, _ in other_entries}
                to_remove = [ch for k, ch in self.child_entries() if k not in other_keys]
                if len(to_remove) == len(self._children):
                    self.clear()
                else:
                    for ch in reversed(to_remove):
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
        return self.copy(src.to_data(depth), copy_flags, depth)

    def to_native(self, depth: int = -1, auto_ignore: bool = True) -> Any:
        children = self._children
        if depth == 0 or not children:
            return self._value
        visible = [c for c in children if not (auto_ignore and c._name.startswith("_"))]
        if not visible:
            return self._value
        next_depth = -1 if depth < 0 else depth - 1
        # First child anonymous => pure list (matches C++ JsonS / VarS)
        if visible[0]._name == "":
            return [c.to_native(next_depth, auto_ignore) for c in visible]
        out: Dict[str, Any] = {}
        if self._value is not None:
            out["_value"] = self._value
        seen: Set[str] = set()
        anon_tail: List[Any] = []
        for c in visible:
            nm = c._name
            if not nm:
                anon_tail.append(c.to_native(next_depth, auto_ignore))
            elif nm not in seen:
                seen.add(nm)
                out[nm] = c.to_native(next_depth, auto_ignore)
        if anon_tail:
            out[""] = anon_tail
        return out

    def from_native(self, val: Any, copy_flags: int = COPY_DEFAULT) -> "Data":
        return self.copy(_native_to_data(self._name, val), copy_flags)

    def to_wire_tree(self, depth: int = -1, auto_ignore: bool = False) -> List[Any]:
        children = self._children
        if depth != 0 and children:
            next_depth = -1 if depth < 0 else depth - 1
            ch = [
                c.to_wire_tree(next_depth, auto_ignore)
                for c in children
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
                ch_list: List[Data] = []
                for ch_wire in wire[2]:
                    child = cls.from_wire_tree(ch_wire)
                    child._parent = node
                    ch_list.append(child)
                node._children = ch_list
                node._index_dirty = True
                node._has_overlap = True
            return node
        node = cls(wire.get("n", ""), wire.get("v", None))
        raw_c = wire.get("c")
        if raw_c:
            ch_list = []
            for ch_wire in raw_c:
                child = cls.from_wire_tree(ch_wire)
                child._parent = node
                ch_list.append(child)
            node._children = ch_list
            node._index_dirty = True
            node._has_overlap = True
        return node

    def dump(self, depth: int = -1, indent: int = 2) -> str:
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

    # --- REPL convenience aliases ---

    def tree(self, depth: int = -1, indent: int = 2) -> str:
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
        if self._children:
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
        if self._children:
            for ch in self._children:
                ch.silent_all(on)
        return self

    def on(self, signal: int, fn: Callable[..., Any]) -> Callable[[], None]:
        listeners = self._listeners
        if listeners is None:
            listeners = {}
            self._listeners = listeners
        lst = listeners.get(signal)
        if lst is None:
            lst = []
            listeners[signal] = lst
        lst.append(fn)

        def unsub() -> None:
            cur_map = self._listeners
            if cur_map is None:
                return
            cur = cur_map.get(signal)
            if cur and fn in cur:
                cur.remove(fn)
                if not cur:
                    del cur_map[signal]
                    if not cur_map:
                        self._listeners = None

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
        loop = asyncio.get_running_loop()
        fut: asyncio.Future[DataEvent] = loop.create_future()

        def handler(ev: DataEvent) -> None:
            if not fut.done():
                fut.set_result(ev)

        unsub = self.once(DATA_CHANGED, handler)
        fut.add_done_callback(lambda _: unsub())
        return fut

    def _needs_emit(self, signal: int) -> bool:
        if self._silent:
            return False
        if self._listeners is not None and signal in self._listeners:
            return True
        cur: Optional[Data] = self
        while cur is not None:
            if cur._silent:
                return False
            if cur._watching and cur._listeners is not None and DATA_ACTIVATED in cur._listeners:
                return True
            cur = cur._parent
        return False

    def activate(self, signal: int, source: Optional["Data"] = None, event: Optional[DataEvent] = None) -> None:
        src = source or self
        ev = event
        cur: Optional[Data] = self
        while cur is not None:
            if cur._silent:
                break
            if cur._watching and cur._listeners is not None and DATA_ACTIVATED in cur._listeners:
                if ev is None:
                    ev = DataEvent(
                        signal=signal,
                        source=src,
                        target=self,
                        path=src.path(),
                        op="activate",
                        value=src._value,
                        origin=current_origin(),
                    )
                cur._dispatch(DATA_ACTIVATED, ev)
            cur = cur._parent

    def _dispatch(self, signal: int, ev: DataEvent) -> None:
        if self._listeners is None:
            return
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
        return f"Data(path={self.path()!r}, value={self._value!r}, count={self.size()})"


def _native_to_data(name: str, obj: Any) -> Data:
    node = Data(name)
    if isinstance(obj, dict):
        ch_list: List[Data] = []
        for k, v in obj.items():
            ks = str(k)
            if ks == "_value":
                node._value = v
            elif ks == "":
                if isinstance(v, list):
                    for elem in v:
                        ch = _native_to_data("", elem)
                        ch._parent = node
                        ch_list.append(ch)
            else:
                ch = _native_to_data(ks, v)
                ch._parent = node
                ch_list.append(ch)
        if ch_list:
            node._children = ch_list
            node._index_dirty = True
            node._has_overlap = True
    elif isinstance(obj, list):
        ch_list = []
        for v in obj:
            ch = _native_to_data("", v)
            ch._parent = node
            ch_list.append(ch)
        if ch_list:
            node._children = ch_list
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
