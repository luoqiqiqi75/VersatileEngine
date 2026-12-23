"""Shared iterative DFS search & readable tree formatting helpers for Python VE Data and Asset.

Aligned with C++ ``cmd::search`` (``ve/cpp/src/service/cmd_commands.cpp``).
"""

from __future__ import annotations

import json
from typing import Any, Callable, List, Optional, Sequence, Tuple, TypeVar

N = TypeVar("N")


def _glob_match(pat: str, text: str) -> bool:
    p = 0
    t = 0
    star = -1
    ts = 0
    pn = len(pat)
    tn = len(text)
    while t < tn:
        if p < pn and (pat[p] == "?" or pat[p] == text[t]):
            p += 1
            t += 1
        elif p < pn and pat[p] == "*":
            star = p
            p += 1
            ts = t
        elif star != -1:
            p = star + 1
            ts += 1
            t = ts
        else:
            return False
    while p < pn and pat[p] == "*":
        p += 1
    return p == pn


def _stringify_search_value(val: Any) -> Optional[str]:
    if val is None:
        return None
    if isinstance(val, str):
        return val
    if isinstance(val, bool):
        return "true" if val else "false"
    if isinstance(val, (int, float)):
        return str(val)
    if isinstance(val, (bytes, bytearray, memoryview)):
        return f"<bytes({len(val)})>"
    try:
        return json.dumps(val, ensure_ascii=False)
    except Exception:
        return str(val)


def search_node_tree(
    start: N,
    get_name: Callable[[N], str],
    get_value: Callable[[N], Any],
    get_entries: Callable[[N], Sequence[Tuple[str, N]]],
    pattern: str,
    *,
    mode: str = "contains",
    target: str = "key",
    case_sensitive: bool = False,
    top: int = 100,
) -> List[str]:
    if not pattern:
        raise ValueError("pattern required")
    if top <= 0:
        raise ValueError("top must be > 0")
    if mode not in ("contains", "glob", "exact"):
        raise ValueError(f"unknown mode: {mode}")
    if target not in ("key", "value"):
        raise ValueError(f"unknown target: {target}")

    pat = pattern if case_sensitive else pattern.lower()

    def _match(raw: str) -> bool:
        hay = raw if case_sensitive else raw.lower()
        if mode == "contains":
            return pat in hay
        if mode == "exact":
            return hay == pat
        return _glob_match(pat, hay)

    out: List[str] = []
    # Stack frame: [entries, idx, prefix]
    stack: List[List[Any]] = [[get_entries(start), 0, ""]]

    while stack and len(out) < top:
        frame = stack[-1]
        entries, idx, prefix = frame
        if idx >= len(entries):
            stack.pop()
            continue
        key, child = entries[idx]
        frame[1] = idx + 1
        cur_path = f"{prefix}/{key}" if prefix else key

        hit = False
        if target == "key":
            hit = _match(get_name(child))
        else:
            s = _stringify_search_value(get_value(child))
            if s is not None:
                hit = _match(s)
        if hit:
            out.append(cur_path)
            if len(out) >= top:
                break

        sub_entries = get_entries(child)
        if sub_entries:
            stack.append([sub_entries, 0, cur_path])

    return out


def format_value_preview(val: Any) -> str:
    if val is None:
        return ""
    if isinstance(val, (bytes, bytearray, memoryview)):
        return f"<bytes({len(val)})>"
    if isinstance(val, str):
        s = val[:77] + "..." if len(val) > 80 else val
        return repr(s)
    s = repr(val)
    return s[:77] + "..." if len(s) > 80 else s


def format_tree_dump(
    root: N,
    root_label: str,
    get_value: Callable[[N], Any],
    get_count: Callable[[N], int],
    get_entries: Callable[[N], Sequence[Tuple[str, N]]],
    depth: int = -1,
    indent: int = 2,
) -> str:
    lines: List[str] = []
    root_val = format_value_preview(get_value(root))
    root_cnt = get_count(root)
    root_trunc = f"  … ({root_cnt} children)" if depth == 0 and root_cnt > 0 else ""
    lines.append(f"{root_label}{f' = {root_val}' if root_val else ''}{root_trunc}")
    if depth == 0 or root_cnt == 0:
        return "\n".join(lines)

    pad_unit = " " * max(0, indent - 1)

    def _walk(node: N, prefix: str, level: int) -> None:
        entries = get_entries(node)
        total = len(entries)
        for i, (key, child) in enumerate(entries):
            is_last = i == total - 1
            branch = f"{pad_unit}└─ " if is_last else f"{pad_unit}├─ "
            val_str = format_value_preview(get_value(child))
            ch_cnt = get_count(child)
            stop_here = 0 <= depth <= level
            trunc = f"  … ({ch_cnt} children)" if stop_here and ch_cnt > 0 else ""
            lines.append(f"{prefix}{branch}{key}{f' = {val_str}' if val_str else ''}{trunc}")
            if not stop_here and ch_cnt > 0:
                next_prefix = prefix + (f"{pad_unit}   " if is_last else f"{pad_unit}│  ")
                _walk(child, next_prefix, level + 1)

    _walk(root, "", 1)
    return "\n".join(lines)
