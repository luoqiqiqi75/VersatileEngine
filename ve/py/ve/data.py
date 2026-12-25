"""Pure Python VE Data layer — reactive ordered tree with C++-aligned signal bubbling.

Optimized for CPython memory and hot-path speed:
  - Leaf nodes allocate zero child lists, name-index dicts, or listener dicts.
  - Unique child names store raw int indices (upgrading to List[int] only on same-name overlap).
  - Signal bubbling strictly matches C++ (`watch` / `watch_all(on, depth)`): unwatched mutations
    check a single bool (`self._watching`) with zero ancestor-chain traversal.
  - `find` / `at` resolve pure subpaths; `cd` supports filesystem `/`, `.`, and `..` navigation.
"""

from __future__ import annotations

import asyncio
from contextlib import contextmanager
from dataclasses import dataclass
from enum import IntFlag
from typing import (
    Any,
    Callable,
    Dict,
    Iterator,
    List,
    Optional,
    Sequence,
    Set,
    Tuple,
    TYPE_CHECKING,
    Union,
    overload,
)

from .tree_util import format_tree_dump, format_value_preview, search_node_tree

if TYPE_CHECKING:
    from .asset import Asset

PATH_SEP = "/"
KEY_SEP = "#"

DATA_CHANGED = 0xFFFF0010
DATA_ADDED = 0xFFFF0011
DATA_REMOVED = 0xFFFF0012
DATA_REORDERED = 0xFFFF0013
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


def to_key(name: str, index: int = -1, key_sep: str = KEY_SEP) -> str:
    if not name:
        return f"{key_sep}{0 if index < 0 else index}"
    return name if index < 0 else f"{name}{key_sep}{index}"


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


def _current_batch_depth() -> int:
    return _batch_state.depth


def _current_origin() -> Optional[str]:
    return _batch_state.origin


def _add_batch_flush_hook(fn: Callable[[], None]) -> Callable[[], None]:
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

    def root(self) -> "Data":
        cur: Data = self
        while cur._parent is not None:
            cur = cur._parent
        return cur

    def parent(self, level: int = 1) -> Optional["Data"]:
        if level < 0:
            return None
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

    def child(self, key: Union[int, str], overlap: int = 0) -> Optional["Data"]:
        children = self._children
        if not children:
            return None
        if isinstance(key, int) and not isinstance(key, bool):
            idx = key
            if idx < 0:
                idx += len(children)
            if 0 <= idx < len(children):
                return children[idx]
            return None
        if key == "":
            return self.child(overlap)
        nidx = self._ensure_index()
        if nidx is None:
            return None
        slot = nidx.get(key)
        if slot is None:
            return None
        if type(slot) is int:
            return children[slot] if overlap == 0 or overlap == -1 else None
        if overlap < 0:
            overlap += len(slot)
        if 0 <= overlap < len(slot):
            return children[slot[overlap]]
        return None

    @overload
    def children(self, name: str) -> List["Data"]: ...

    @overload
    def children(self, offset: int = 0, limit: int = -1) -> List["Data"]: ...

    def children(
        self,
        *args: Any,
        name: Optional[str] = None,
        offset: int = 0,
        limit: int = -1,
    ) -> List["Data"]:
        children = self._children
        if not children:
            return []
        if args:
            if len(args) == 1 and isinstance(args[0], str):
                name = args[0]
            elif len(args) == 1:
                offset = args[0]
            elif len(args) == 2:
                offset, limit = args
            else:
                raise TypeError(f"children() takes 0 to 2 positional arguments ({len(args)} given)")
        if name is not None:
            if name == "":
                return [c for c in children if c._name == ""]
            nidx = self._ensure_index()
            if nidx is None:
                return []
            slot = nidx.get(name)
            if slot is None:
                return []
            return [children[slot]] if type(slot) is int else [children[i] for i in slot]
        if limit == 0:
            return []
        n = len(children)
        start = offset + n if offset < 0 else offset
        if start < 0 or start >= n:
            return []
        if limit < 0:
            return list(children[start:])
        return list(children[start : start + limit])

    def child_entries(self, offset: int = 0, limit: int = -1) -> List[Tuple[str, "Data"]]:
        children = self._children
        if not children or limit == 0:
            return []
        n = len(children)
        start = offset + n if offset < 0 else offset
        if start < 0 or start >= n:
            return []
        end = n if limit < 0 else min(n, start + limit)
        if not self._has_overlap:
            return [(children[i]._name or f"#{i}", children[i]) for i in range(start, end)]
        seen: Dict[str, int] = {}
        out: List[Tuple[str, Data]] = []
        for i in range(end):
            ch = children[i]
            nm = ch._name
            if nm:
                ov = seen.get(nm, 0)
                seen[nm] = ov + 1
                key = f"{nm}#{ov}" if self.count(nm) > 1 else nm
            else:
                key = f"#{i}"
            if i >= start:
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

    def has(self, target: Union[str, int, "Data"], overlap: int = 0) -> bool:
        if isinstance(target, Data):
            return self.index_of(target) >= 0
        if isinstance(target, int):
            return self.child(target) is not None
        if overlap != 0:
            return self.child(target, overlap) is not None
        return self._find_key(target) is not None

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
        return self._find_key(key)

    # --- subpath lookup (`find` = read-only, `at` = auto-create; `..` is a literal name) ---

    def _find_key(self, key: str, key_sep: str = KEY_SEP) -> Optional["Data"]:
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

    def _at_key(self, key: Union[int, str], overlap: int = 0, key_sep: str = KEY_SEP) -> "Data":
        if isinstance(key, int) and not isinstance(key, bool):
            existing = self.child(key)
            if existing is not None:
                return existing
            if key < 0:
                raise IndexError(f"negative index out of range: {key}")
            cur_cnt = len(self._children) if self._children else 0
            self.append("", key - cur_cnt)
            assert self._children is not None
            return self._children[key]
        if overlap == 0 and key_sep not in key:
            children = self._children
            if children:
                nidx = self._name_index if not self._index_dirty else self._ensure_index()
                if nidx is not None:
                    slot = nidx.get(key)
                    if slot is not None:
                        return children[slot] if type(slot) is int else children[slot[0]]
            created = self.append(key)
            assert created is not None
            return created
        if overlap != 0:
            name, idx = key, overlap
        else:
            name, idx = parse_key(key, key_sep)
        if not name:
            return self._at_key(idx, 0, key_sep)
        existing = self.child(name, idx)
        if existing is not None:
            return existing
        if idx < 0:
            raise IndexError(f"negative overlap out of range: {idx}")
        cur_cnt = self.count(name)
        self.append(name, idx - cur_cnt)
        found = self.child(name, idx)
        assert found is not None
        return found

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
                nxt = cur._find_key(seg, key_sep)
                if nxt is None:
                    return None
                cur = nxt
        return cur

    def at(
        self,
        path: Union[str, int],
        overlap: int = 0,
        path_sep: str = PATH_SEP,
        key_sep: str = KEY_SEP,
    ) -> "Data":
        if isinstance(path, int) and not isinstance(path, bool):
            return self._at_key(path)
        if overlap != 0:
            return self._at_key(path, overlap, key_sep)
        if not path:
            return self
        cur: Data = self
        for seg in path.split(path_sep):
            if seg:
                cur = cur._at_key(seg, 0, key_sep)
        return cur

    # --- value get / set / update ---

    def get(
        self,
        path: Optional[Union[str, int]] = None,
        default: Any = None,
        *,
        overlap: int = 0,
    ) -> Any:
        if path is None:
            return default if self._value is None else self._value
        if isinstance(path, int) and not isinstance(path, bool):
            ch = self.child(path)
        elif overlap != 0:
            ch = self.child(path, overlap)
        else:
            ch = self.find(path)
        if ch is None or ch._value is None:
            return default
        return ch._value

    @overload
    def set(self, value: Any) -> "Data": ...

    @overload
    def set(self, path: Union[str, int], value: Any) -> "Data": ...

    def set(self, *args: Any) -> "Data":
        if len(args) == 1:
            value = args[0]
            old = self._value
            self._value = value
            if self._should_emit(DATA_CHANGED):
                self._emit_change(DATA_CHANGED, "set", value=self._value, old_value=old)
            return self
        if len(args) == 2:
            path, value = args
            target = self.at(path)
            target.set(value)
            return self
        raise TypeError(f"set() takes 1 or 2 positional arguments ({len(args)} given)")

    @overload
    def update(self, value: Any) -> bool: ...

    @overload
    def update(self, path: Union[str, int], value: Any) -> bool: ...

    def update(self, *args: Any) -> bool:
        if len(args) == 1:
            value = args[0]
            if _values_equal(self._value, value):
                return False
            old = self._value
            self._value = value
            if self._should_emit(DATA_CHANGED):
                self._emit_change(DATA_CHANGED, "set", value=self._value, old_value=old)
            return True
        if len(args) == 2:
            path, value = args
            target = self.at(path)
            return target.update(value)
        raise TypeError(f"update() takes 1 or 2 positional arguments ({len(args)} given)")

    # --- child mutations (single + batch insert, C++-aligned overlap) ---

    @overload
    def insert(self, child: "Data", index: int = -1) -> bool: ...

    @overload
    def insert(self, children: Sequence["Data"], index: int = -1) -> bool: ...

    def insert(self, target: Union["Data", Sequence["Data"]], index: int = -1) -> bool:
        if not isinstance(target, Data):
            return self._insert_batch(target, index)
        child = target
        if child is None or child is self or (child._children and child.is_ancestor_of(self)):
            return False
        if child._parent is not None:
            child._parent.take(child)

        children = self._children
        n = len(children) if children is not None else 0
        pos = index + n + 1 if index < 0 else index
        if pos < 0 or pos > n:
            return False

        if children is None:
            children = []
            self._children = children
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

        if self._should_emit(DATA_ADDED):
            if not nm:
                key = f"#{pos}"
            elif pos == n and not self._index_dirty and self._name_index is not None:
                slot = self._name_index.get(nm)
                key = nm if (slot is None or type(slot) is int) else f"{nm}#{len(slot) - 1}"
            else:
                key = self.key_of(child)
            self._emit_change(DATA_ADDED, "add", key=key, index=pos, overlap=0, value=child)
        return True

    def _insert_batch(self, batch_seq: Sequence["Data"], index: int) -> bool:
        batch_list = list(batch_seq)
        if not batch_list:
            return True
        if len(batch_list) == 1:
            return self.insert(batch_list[0], index)
        for c in batch_list:
            if c is None or not isinstance(c, Data) or c is self or (c._children and c.is_ancestor_of(self)):
                return False
        for c in batch_list:
            if c._parent is not None:
                c._parent.take(c)

        children = self._children
        n = len(children) if children is not None else 0
        pos = index + n + 1 if index < 0 else index
        if pos < 0 or pos > n:
            return False

        if children is None:
            children = []
            self._children = children

        if pos == n:
            for i, c in enumerate(batch_list):
                gi = n + i
                c._parent = self
                children.append(c)
                nm = c._name
                if nm:
                    if not self._index_dirty:
                        nidx = self._name_index
                        if nidx is None:
                            nidx = {}
                            self._name_index = nidx
                        slot = nidx.get(nm)
                        if slot is None:
                            nidx[nm] = gi
                        else:
                            self._has_overlap = True
                            if type(slot) is int:
                                nidx[nm] = [slot, gi]
                            else:
                                slot.append(gi)
                    else:
                        self._has_overlap = True
        else:
            for c in batch_list:
                c._parent = self
                if c._name:
                    self._has_overlap = True
            children[pos:pos] = batch_list
            self._index_dirty = True

        if self._should_emit(DATA_ADDED):
            first_child = batch_list[0]
            first_key = self.key_of(first_child) if first_child._name else f"#{pos}"
            self._emit_change(
                DATA_ADDED,
                "add",
                key=first_key,
                index=pos,
                overlap=len(batch_list) - 1,
                value=first_child,
            )
        return True

    @overload
    def append(self, name: str = "", overlap: int = 0) -> Optional["Data"]: ...

    @overload
    def append(self, overlap: int) -> Optional["Data"]: ...

    def append(self, *args: Any, name: Optional[str] = None, overlap: int = 0) -> Optional["Data"]:
        if args:
            if len(args) == 1:
                if isinstance(args[0], int) and not isinstance(args[0], bool):
                    overlap = args[0]
                else:
                    name = args[0]
            elif len(args) == 2:
                name, overlap = args
            else:
                raise TypeError(f"append() takes 0 to 2 positional arguments ({len(args)} given)")
        real_name = "" if name is None else name
        if overlap < 0:
            return None
        if overlap == 0:
            node = Data(real_name)
            self.insert(node, -1)
            return node
        batch_nodes = [Data(real_name) for _ in range(1 + overlap)]
        self.insert(batch_nodes, -1)
        return batch_nodes[0]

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
        need = self._should_emit(DATA_REMOVED)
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
                    key = f"{nm}#{ov}"
            else:
                total = 0
                rank = 0
                for i, c in enumerate(children):
                    if c._name == nm:
                        if i == pos:
                            rank = total
                        total += 1
                key = nm if total <= 1 else f"{nm}#{rank}"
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
            if target == "":
                return self.take(-1) is not None
            matches = self.children(target)
            if not matches:
                return False
            for m in reversed(matches):
                self.take(m)
            return True
        return self.take(target, 0 if overlap is None else overlap) is not None

    def erase(self, path: str) -> bool:
        if not path:
            return False
        node = self.find(path)
        if node is None or node._parent is None:
            return False
        return node._parent.take(node) is not None

    def rm(self, target: Union["Data", int, str]) -> bool:
        if isinstance(target, str) and (PATH_SEP in target or KEY_SEP in target):
            return self.erase(target)
        return self.remove(target)

    @overload
    def reorder(self, from_index: int, to_index: int) -> bool: ...

    @overload
    def reorder(
        self,
        order: Sequence[Union[int, str, "Data"]],
        *,
        key_sep: str = KEY_SEP,
    ) -> bool: ...

    def reorder(
        self,
        *args: Any,
        order: Optional[Sequence[Union[int, str, "Data"]]] = None,
        from_index: Optional[int] = None,
        to_index: Optional[int] = None,
        key_sep: str = KEY_SEP,
    ) -> bool:
        """Reorder direct children in-place (emits a single DATA_REORDERED signal).

        Supports:
          - ``reorder(from_index, to_index)``: move one child to final index ``to_index``
            (negative indices count from the end).
          - ``reorder(order)``: sequence of indices, keys (``name``, ``name#N``, ``#N``),
            or direct child ``Data`` nodes (full or partial prefix; untouched children
            keep their original relative order).
        """
        children = self._children
        if not children or len(children) <= 1:
            return False
        sz = len(children)

        if args:
            if len(args) == 2 and from_index is None and to_index is None and order is None:
                from_index, to_index = args
            elif len(args) == 1 and order is None and from_index is None and to_index is None:
                order = args[0]
            else:
                return False

        if from_index is not None or to_index is not None:
            if (
                order is not None
                or not isinstance(from_index, int)
                or isinstance(from_index, bool)
                or not isinstance(to_index, int)
                or isinstance(to_index, bool)
            ):
                return False
            frm = from_index + sz if from_index < 0 else from_index
            dst = to_index + sz if to_index < 0 else to_index
            if frm < 0 or frm >= sz or dst < 0 or dst >= sz or frm == dst:
                return False
            item = children.pop(frm)
            children.insert(dst, item)
            self._index_dirty = True
            if self._should_emit(DATA_REORDERED):
                self._emit_change(DATA_REORDERED, "reorder")
            return True

        if order is None or isinstance(order, (str, bytes)) or not order:
            return False
        used = [False] * sz
        nxt: List[Data] = []
        for entry in order:
            idx = -1
            if isinstance(entry, int) and not isinstance(entry, bool):
                idx = entry + sz if entry < 0 else entry
            elif isinstance(entry, str):
                if not entry:
                    continue
                ch = self._find_key(entry, key_sep)
                if ch is not None:
                    idx = self.index_of(ch)
            elif isinstance(entry, Data):
                idx = self.index_of(entry)
            if 0 <= idx < sz and not used[idx]:
                used[idx] = True
                nxt.append(children[idx])
        if not nxt:
            return False
        for i in range(sz):
            if not used[i]:
                nxt.append(children[i])
        if all(nxt[i] is children[i] for i in range(sz)):
            return False
        self._children = nxt
        self._index_dirty = True
        if self._should_emit(DATA_REORDERED):
            self._emit_change(DATA_REORDERED, "reorder")
        return True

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
        if self._should_emit(DATA_REMOVED):
            self._emit_change(DATA_REMOVED, "clear", key="#0", index=0, overlap=cnt - 1)

    # --- copy / native conversion / asset import ---

    def copy(self, other: "Data", copy_flags: int = COPY_DEFAULT, depth: int = -1) -> "Data":
        if other is None or other is self:
            return self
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
                dst_child = self._find_key(k)
                if dst_child is None:
                    if not do_insert:
                        continue
                    dst_child = self.append(src_child._name)
                    assert dst_child is not None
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

    # --- search & debug / REPL navigation ---

    def search(
        self,
        pattern: str,
        *,
        mode: str = "contains",
        target: str = "key",
        case_sensitive: bool = False,
        top: int = 100,
    ) -> List[str]:
        return search_node_tree(
            self,
            lambda n: n._name,
            lambda n: n._value,
            lambda n: n.child_entries(),
            pattern,
            mode=mode,
            target=target,
            case_sensitive=case_sensitive,
            top=top,
        )

    def dump(self, depth: int = -1, indent: int = 2) -> str:
        root_label = self._parent.key_of(self) if self._parent is not None else (self._name or "/")
        return format_tree_dump(
            self,
            root_label,
            lambda n: n._value,
            lambda n: n.count(),
            lambda n: n.child_entries(),
            depth,
            indent,
        )

    def tree(self, depth: int = -1, indent: int = 2) -> str:
        return self.dump(depth, indent)

    def pwd(self) -> str:
        return self.path()

    def cd(self, path: str, path_sep: str = PATH_SEP, key_sep: str = KEY_SEP) -> Optional["Data"]:
        """Filesystem-style navigation (unlike ``find``/``at`` which are pure subpath lookups):
        leading ``/`` starts at ``self.root()``, ``.`` stays, ``..`` moves to ``parent()``.
        """
        if not path or path == ".":
            return self
        cur: Optional[Data] = self.root() if path.startswith(path_sep) else self
        rel = path[len(path_sep) :] if path.startswith(path_sep) else path
        for seg in rel.split(path_sep):
            if not seg or seg == ".":
                continue
            if cur is None:
                return None
            if seg == "..":
                cur = cur._parent if cur._parent is not None else cur
            else:
                cur = cur._find_key(seg, key_sep)
        return cur

    def up(self, levels: int = 1) -> Optional["Data"]:
        return self if levels <= 0 else self.parent(levels)

    def mk(self, path: str, path_sep: str = PATH_SEP, key_sep: str = KEY_SEP) -> "Data":
        return self.at(path, 0, path_sep, key_sep)

    def mk_path(self, path: str, path_sep: str = PATH_SEP, key_sep: str = KEY_SEP) -> "Data":
        return self.at(path, 0, path_sep, key_sep)

    def cp(self, other: "Data", copy_flags: int = COPY_DEFAULT, depth: int = -1) -> "Data":
        return self.copy(other, copy_flags, depth)

    # --- signals & C++-aligned bubbling (`watch` / `watch_all(on, depth)`) ---

    def is_watching(self) -> bool:
        return self._watching

    def watch(self, on: bool = True) -> "Data":
        self._watching = on
        return self

    def watch_all(self, on: bool = True, depth: int = -1) -> "Data":
        self._watching = on
        if depth != 0 and self._children:
            nxt = -1 if depth < 0 else depth - 1
            for ch in self._children:
                ch.watch_all(on, nxt)
        return self

    def is_silent(self) -> bool:
        return self._silent

    def silent(self, on: bool = True) -> "Data":
        self._silent = on
        return self

    def silent_all(self, on: bool = True, depth: int = -1) -> "Data":
        self._silent = on
        if depth != 0 and self._children:
            nxt = -1 if depth < 0 else depth - 1
            for ch in self._children:
                ch.silent_all(on, nxt)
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

    @overload
    def once(self, signal: int = DATA_CHANGED) -> "asyncio.Future[DataEvent]": ...

    @overload
    def once(self, fn: Callable[..., Any]) -> Callable[[], None]: ...

    @overload
    def once(self, signal: int, fn: Callable[..., Any]) -> Callable[[], None]: ...

    def once(
        self,
        *args: Any,
        signal: Optional[int] = None,
        fn: Optional[Callable[..., Any]] = None,
    ) -> Union[Callable[[], None], "asyncio.Future[DataEvent]"]:
        """Wait for or subscribe once to a signal (defaults to DATA_CHANGED).

        - ``ev = await node.once()`` / ``await node.once(DATA_ADDED)`` -> Future[DataEvent]
        - ``unsub = node.once(fn)`` / ``node.once(DATA_ADDED, fn)`` -> unsubscribe callback
        """
        if args:
            if len(args) == 1:
                if callable(args[0]):
                    fn = args[0]
                else:
                    signal = args[0]
            elif len(args) == 2:
                signal, fn = args
            else:
                raise TypeError(f"once() takes 0 to 2 positional arguments ({len(args)} given)")

        sig = DATA_CHANGED if signal is None else signal
        if fn is None:
            loop = asyncio.get_running_loop()
            fut: asyncio.Future[DataEvent] = loop.create_future()

            def _resolve(ev: DataEvent) -> None:
                if not fut.done():
                    fut.set_result(ev)

            unsub_fut = self.once(sig, _resolve)
            fut.add_done_callback(lambda _: unsub_fut())
            return fut

        cb = fn
        unsub_ref: List[Callable[[], None]] = []

        def wrapper(*cb_args: Any) -> None:
            if unsub_ref:
                unsub_ref[0]()
            cb(*cb_args)

        unsub = self.on(sig, wrapper)
        unsub_ref.append(unsub)
        return unsub

    def on_changed(self, fn: Callable[..., Any]) -> Callable[[], None]:
        return self.on(DATA_CHANGED, fn)

    def on_added(self, fn: Callable[..., Any]) -> Callable[[], None]:
        return self.on(DATA_ADDED, fn)

    def on_removed(self, fn: Callable[..., Any]) -> Callable[[], None]:
        return self.on(DATA_REMOVED, fn)

    def on_reordered(self, fn: Callable[..., Any]) -> Callable[[], None]:
        return self.on(DATA_REORDERED, fn)

    def on_activated(self, fn: Callable[..., Any]) -> Callable[[], None]:
        return self.on(DATA_ACTIVATED, fn)

    def trigger(self, signal: int = DATA_CHANGED) -> None:
        if self._should_emit(signal):
            self._emit_change(signal, "trigger", value=self._value, old_value=self._value)

    def _should_emit(self, signal: int) -> bool:
        if self._silent:
            return False
        if self._listeners is not None and signal in self._listeners:
            return True
        if not self._watching:
            return False
        cur: Optional[Data] = self
        while cur is not None:
            if cur._silent:
                return False
            if cur._listeners is not None and DATA_ACTIVATED in cur._listeners:
                return True
            p = cur._parent
            if p is None or not p._watching:
                break
            cur = p
        return False

    def activate(
        self,
        signal: int,
        source: Optional["Data"] = None,
        event: Optional[DataEvent] = None,
    ) -> None:
        if self._silent:
            return
        src = source or self
        ev = event
        if self._listeners is not None and DATA_ACTIVATED in self._listeners:
            if ev is None:
                ev = DataEvent(
                    signal=signal,
                    source=src,
                    target=self,
                    path=src.path(),
                    op="activate",
                    value=src._value,
                    origin=_current_origin(),
                )
            self._dispatch(DATA_ACTIVATED, ev)
        p = self._parent
        if p is not None and p._watching:
            p.activate(signal, src, ev)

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
            origin=_current_origin(),
        )
        self._dispatch(signal, ev)
        if self._watching:
            self.activate(signal, self, ev)

    def __repr__(self) -> str:
        p = self.path()
        label = f"/{p}" if p else (self._name or "/")
        val = format_value_preview(self._value)
        cnt = self.size()
        if cnt == 0:
            return f"Data({label}{f' = {val}' if val else ''})"
        preview = ", ".join(self.ls(0, 5))
        more = f", +{cnt - 5} more" if cnt > 5 else ""
        return f"Data({label}{f' = {val}' if val else ''}) [{cnt}: {preview}{more}]"

    def __str__(self) -> str:
        return self.dump(depth=2)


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
