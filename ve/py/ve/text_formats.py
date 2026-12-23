"""Zero-third-party-dependency XML and Markdown Schema codecs for Python VE Data trees.

Aligned 1:1 with C++ ``ve/cpp/src/core/impl/xml.cpp`` (``XmlS``) and ``ve/cpp/src/core/impl/md.cpp`` (``MdS``).
"""

from __future__ import annotations

import html
import re
import xml.etree.ElementTree as ET
from typing import List, Optional, Tuple
from xml.sax.saxutils import escape as xml_escape, quoteattr as xml_quoteattr

from .data import COPY_DEFAULT, Data

# ============================================================================
# XML Schema (XmlS) — `@attr` children <-> attributes, own value <-> text
# ============================================================================

_HTML_VOID_TAGS = frozenset(
    {
        "area",
        "base",
        "br",
        "col",
        "embed",
        "hr",
        "img",
        "input",
        "link",
        "meta",
        "param",
        "source",
        "track",
        "wbr",
    }
)

_SCRIPT_STYLE_RE = re.compile(r"<(script|style)\b[^>]*>[\s\S]*?</\1>", re.IGNORECASE)


def _strip_key_suffix(name: str, fallback: str) -> str:
    if not name:
        return fallback
    pos = name.find("#")
    clean = name[:pos] if pos >= 0 else name
    return clean or fallback


def _serialize_xml_node(
    node: Data,
    tag_name: str,
    level: int,
    pad_unit: str,
    newline: str,
    auto_ignore: bool,
    depth: int,
) -> str:
    pad = pad_unit * level if newline else ""
    attrs: List[str] = []
    elem_children: List[Data] = []

    for ch in node:
        nm = ch.name()
        if auto_ignore and nm.startswith("_"):
            continue
        if nm.startswith("@"):
            attr_name = nm[1:]
            val = ch.get()
            if attr_name and val is not None:
                attrs.append(f"{attr_name}={xml_quoteattr(str(val))}")
        elif depth != 0:
            elem_children.append(ch)

    attr_str = (" " + " ".join(attrs)) if attrs else ""
    raw_val = node.get()
    if raw_val is None:
        text_str = ""
    elif isinstance(raw_val, bool):
        text_str = "true" if raw_val else "false"
    else:
        text_str = xml_escape(str(raw_val))
    has_text = len(text_str) > 0

    if not elem_children:
        if not has_text:
            return f"{pad}<{tag_name}{attr_str} />"
        return f"{pad}<{tag_name}{attr_str}>{text_str}</{tag_name}>"

    next_depth = -1 if depth < 0 else depth - 1
    child_blocks = [
        _serialize_xml_node(
            ch,
            _strip_key_suffix(ch.name(), "item"),
            level + 1,
            pad_unit,
            newline,
            auto_ignore,
            next_depth,
        )
        for ch in elem_children
    ]

    if not newline:
        return f"<{tag_name}{attr_str}>{text_str}{''.join(child_blocks)}</{tag_name}>"

    inner_lines: List[str] = []
    if has_text:
        inner_lines.append(f"{pad_unit * (level + 1)}{text_str}")
    inner_lines.extend(child_blocks)
    joined = newline.join(inner_lines)
    return f"{pad}<{tag_name}{attr_str}>{newline}{joined}{newline}{pad}</{tag_name}>"


def export_xml_tree(
    node: Data,
    *,
    indent: int = 2,
    auto_ignore: bool = True,
    newline: str = "\n",
    tail: str = "\n",
    depth: int = -1,
) -> str:
    pad_unit = (" " * indent) if (newline and indent > 0) else ""
    root_tag = _strip_key_suffix(node.name(), "root")
    body = _serialize_xml_node(node, root_tag, 0, pad_unit, newline, auto_ignore, depth)
    return body + tail


def _et_elem_to_data(elem: ET.Element, target: Data) -> None:
    text_parts: List[str] = []
    if elem.text and elem.text.strip():
        text_parts.append(elem.text.strip())
    for child in elem:
        if child.tail and child.tail.strip():
            text_parts.append(child.tail.strip())
    if text_parts:
        target.set(" ".join(text_parts) if len(text_parts) > 1 else text_parts[0])

    for k, v in elem.attrib.items():
        ch = target.append(f"@{k}")
        if ch is not None:
            ch.set(v)

    for child in elem:
        tag = child.tag
        if "}" in tag:
            tag = tag.split("}", 1)[1]
        ch_data = target.append(tag)
        if ch_data is not None:
            _et_elem_to_data(child, ch_data)


def _fix_html_to_xml(raw_html: str) -> str:
    cleaned = _SCRIPT_STYLE_RE.sub("", raw_html)
    out: List[str] = []
    stack: List[str] = []
    pos = 0
    n = len(cleaned)

    while pos < n:
        lt = cleaned.find("<", pos)
        if lt == -1:
            out.append(xml_escape(html.unescape(cleaned[pos:])))
            break
        if lt > pos:
            out.append(xml_escape(html.unescape(cleaned[pos:lt])))
        pos = lt

        if cleaned.startswith("<!--", pos):
            end = cleaned.find("-->", pos + 4)
            if end == -1:
                break
            pos = end + 3
            continue
        if cleaned.startswith("<![CDATA[", pos):
            end = cleaned.find("]]>", pos + 9)
            if end == -1:
                break
            out.append(cleaned[pos : end + 3])
            pos = end + 3
            continue
        if cleaned.startswith("<?", pos) or cleaned.startswith("<!", pos):
            end = cleaned.find(">", pos + 2)
            if end == -1:
                break
            pos = end + 1
            continue

        gt = pos + 1
        quote = ""
        while gt < n:
            c = cleaned[gt]
            if quote:
                if c == quote:
                    quote = ""
            elif c in ('"', "'"):
                quote = c
            elif c == ">":
                break
            gt += 1
        if gt >= n:
            break

        tag_content = cleaned[pos + 1 : gt].strip()
        pos = gt + 1
        if not tag_content:
            continue

        if tag_content.startswith("/"):
            close_name = tag_content[1:].strip().lower()
            match_idx = -1
            for i in range(len(stack) - 1, -1, -1):
                if stack[i] == close_name:
                    match_idx = i
                    break
            if match_idx != -1:
                for i in range(len(stack) - 1, match_idx - 1, -1):
                    out.append(f"</{stack[i]}>")
                del stack[match_idx:]
            continue

        is_self_closing = tag_content.endswith("/")
        core = tag_content[:-1].strip() if is_self_closing else tag_content
        parts = core.split(None, 1)
        if not parts:
            continue
        tag_name = parts[0].lower()
        rest = (" " + parts[1]) if len(parts) > 1 else ""

        if tag_name in _HTML_VOID_TAGS:
            out.append(f"<{tag_name}{rest} />")
        elif is_self_closing:
            out.append(f"<{tag_name}{rest} />")
        else:
            out.append(f"<{tag_name}{rest}>")
            stack.append(tag_name)

    for tag_name in reversed(stack):
        out.append(f"</{tag_name}>")
    return f"<root>{''.join(out)}</root>"


def import_xml_tree(node: Data, raw_xml: str, copy_flags: int = COPY_DEFAULT) -> bool:
    if not raw_xml or not raw_xml.strip():
        return False
    try:
        root_elem = ET.fromstring(raw_xml)
    except ET.ParseError:
        try:
            fixed = _fix_html_to_xml(raw_xml)
            root_elem = ET.fromstring(fixed)
            if root_elem.tag == "root" and len(root_elem) == 1 and not (root_elem.text and root_elem.text.strip()):
                root_elem = root_elem[0]
        except ET.ParseError:
            return False

    parsed = Data("xml_import")
    _et_elem_to_data(root_elem, parsed)
    node.copy(parsed, copy_flags)
    return True


# ============================================================================
# Markdown Schema (MdS) — ATX headings <-> child hierarchy, value <-> content
# ============================================================================

_MD_DROP = frozenset({"*", "_", "`", "[", "]", "(", ")", "#", "\\"})
_MD_SPACE = frozenset({"/", "|", "<", ">", ":", '"', "?", "\t", "\r", "\n"})


def _clean_heading_text(text: str) -> str:
    buf: List[str] = []
    for c in text:
        if c in _MD_DROP:
            continue
        if c in _MD_SPACE:
            buf.append(" ")
        else:
            buf.append(c)
    return "".join(buf).strip(" ")


def _parse_heading_line(line: str) -> Optional[Tuple[int, str, str]]:
    i = 0
    n = len(line)
    while i < n and line[i] == " " and i < 3:
        i += 1
    if i >= n or line[i] != "#":
        return None
    level = 0
    while i < n and line[i] == "#":
        level += 1
        i += 1
    if level < 1 or level > 6:
        return None
    if i < n and line[i] not in (" ", "\t"):
        return None
    while i < n and line[i] in (" ", "\t"):
        i += 1
    title = line[i:].rstrip(" \t")
    if title:
        hash_end = len(title) - 1
        while hash_end > 0 and title[hash_end] == "#":
            hash_end -= 1
        if hash_end < len(title) - 1 and title[hash_end] in (" ", "\t"):
            title = title[: hash_end + 1].rstrip(" \t")
        elif all(ch == "#" for ch in title):
            title = ""
    return level, title, _clean_heading_text(title)


def _update_code_fence(line: str, in_fence: bool, fence_marker: str) -> Tuple[bool, str]:
    i = 0
    n = len(line)
    while i < n and line[i] in (" ", "\t") and i < 3:
        i += 1
    if i >= n or line[i] not in ("`", "~"):
        return in_fence, fence_marker
    ch = line[i]
    flen = 0
    while i + flen < n and line[i + flen] == ch:
        flen += 1
    if flen < 3:
        return in_fence, fence_marker
    if not in_fence:
        return True, ch * flen
    if ch == fence_marker[0] and flen >= len(fence_marker):
        return False, ""
    return True, fence_marker


def _export_md_recursive(
    node: Data,
    chunks: List[str],
    parent_level: int,
    auto_ignore: bool,
    depth: int,
) -> None:
    actual_level = parent_level + 1
    lvl_node = node.find("_level")
    if lvl_node is not None and isinstance(lvl_node.get(), int) and not isinstance(lvl_node.get(), bool):
        actual_level = int(lvl_node.get())
    actual_level = min(actual_level, 6)

    if actual_level > 0:
        title_node = node.find("_title")
        if title_node is not None and title_node.get() is not None:
            title = str(title_node.get())
        else:
            title = _strip_key_suffix(node.name(), "")
        if title:
            chunks.append(f"{'#' * actual_level} {title}\n")

    val = node.get()
    if val is not None:
        content = str(val)
        if content:
            chunks.append(content if content.endswith("\n") else f"{content}\n")

    if actual_level > 0:
        chunks.append("\n")

    if depth == 0:
        return
    next_depth = -1 if depth < 0 else depth - 1
    for ch in node:
        if auto_ignore and ch.name().startswith("_"):
            continue
        _export_md_recursive(ch, chunks, actual_level, auto_ignore, next_depth)


def export_md_tree(node: Data, *, auto_ignore: bool = True, depth: int = -1) -> str:
    chunks: List[str] = []
    if node.get() is not None and node.find("_level") is None:
        preamble = str(node.get())
        if preamble:
            chunks.append(preamble if preamble.endswith("\n") else f"{preamble}\n")
            chunks.append("\n")

    if depth == 0:
        return "".join(chunks)
    next_depth = -1 if depth < 0 else depth - 1
    for ch in node:
        if auto_ignore and ch.name().startswith("_"):
            continue
        _export_md_recursive(ch, chunks, 0, auto_ignore, next_depth)
    return "".join(chunks)


def _import_md_direct(root: Data, md: str) -> None:
    stack: List[Tuple[Data, int]] = [(root, 0)]
    cur_node = root
    content_buf: List[str] = []
    in_fence = False
    fence_marker = ""

    def _flush(target: Data) -> None:
        nonlocal content_buf
        trimmed = "\n".join(content_buf).rstrip(" \t\r\n")
        content_buf = []
        if trimmed:
            target.set(trimmed)

    for raw_line in md.split("\n"):
        line = raw_line[:-1] if raw_line.endswith("\r") else raw_line
        was_in_fence = in_fence
        in_fence, fence_marker = _update_code_fence(line, in_fence, fence_marker)
        if was_in_fence or in_fence:
            content_buf.append(line)
            continue

        heading = _parse_heading_line(line)
        if heading is not None:
            level, raw_title, clean_title = heading
            _flush(cur_node)
            while len(stack) > 1 and stack[-1][1] >= level:
                stack.pop()
            parent_node, parent_level = stack[-1]
            expected_level = parent_level + 1
            new_node = parent_node.append(clean_title)
            assert new_node is not None
            if clean_title != raw_title:
                t_node = new_node.append("_title")
                if t_node is not None:
                    t_node.set(raw_title)
            if level != expected_level:
                l_node = new_node.append("_level")
                if l_node is not None:
                    l_node.set(level)
            stack.append((new_node, level))
            cur_node = new_node
        else:
            content_buf.append(line)

    _flush(cur_node)


def import_md_tree(node: Data, md: str, copy_flags: int = COPY_DEFAULT) -> bool:
    if not md:
        return False
    parsed = Data("md_import")
    _import_md_direct(parsed, md)
    node.copy(parsed, copy_flags)
    return True
