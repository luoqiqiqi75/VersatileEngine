/**
 * Zero-dependency XML and Markdown Schema codecs for VE Data trees.
 * Aligned 1:1 with C++ `ve/cpp/src/core/impl/xml.cpp` (`XmlS`) and `ve/cpp/src/core/impl/md.cpp` (`MdS`).
 */

import { COPY_DEFAULT, Data } from "./data.js";

export interface XmlSchemaOptions {
  indent?: number;
  autoIgnore?: boolean;
  newline?: string;
  tail?: string;
  depth?: number;
}

export interface MdSchemaOptions {
  autoIgnore?: boolean;
  depth?: number;
}

// ============================================================================
// XML Schema (XmlS) — `@attr` children <-> attributes, own value <-> text
// ============================================================================

const HTML_VOID_TAGS = new Set([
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
]);

function escapeXmlText(s: string): string {
  return s.replace(/&/g, "&amp;").replace(/</g, "&lt;").replace(/>/g, "&gt;");
}

function escapeXmlAttr(s: string): string {
  return escapeXmlText(s).replace(/"/g, "&quot;");
}

function unescapeXml(s: string): string {
  if (!s.includes("&")) return s;
  return s.replace(/&(#x[0-9a-fA-F]+|#\d+|amp|lt|gt|quot|apos);/g, (full, ent: string) => {
    if (ent === "amp") return "&";
    if (ent === "lt") return "<";
    if (ent === "gt") return ">";
    if (ent === "quot") return '"';
    if (ent === "apos") return "'";
    if (ent.startsWith("#x") || ent.startsWith("#X")) {
      const code = Number.parseInt(ent.slice(2), 16);
      return Number.isNaN(code) ? full : String.fromCodePoint(code);
    }
    if (ent.startsWith("#")) {
      const code = Number.parseInt(ent.slice(1), 10);
      return Number.isNaN(code) ? full : String.fromCodePoint(code);
    }
    return full;
  });
}

function stripKeySuffix(name: string, fallback: string): string {
  if (!name) return fallback;
  const hash = name.indexOf("#");
  const clean = hash >= 0 ? name.slice(0, hash) : name;
  return clean || fallback;
}

function serializeXmlNode(
  node: Data,
  tagName: string,
  level: number,
  padUnit: string,
  newline: string,
  autoIgnore: boolean,
  depth: number
): string {
  const pad = newline ? padUnit.repeat(level) : "";
  const attrs: string[] = [];
  const elemChildren: Data[] = [];

  for (const ch of node) {
    const nm = ch.name();
    if (autoIgnore && nm.startsWith("_")) continue;
    if (nm.startsWith("@")) {
      const attrName = nm.slice(1);
      const val = ch.get();
      if (attrName && val !== null && val !== undefined) {
        attrs.push(`${attrName}="${escapeXmlAttr(String(val))}"`);
      }
    } else if (depth !== 0) {
      elemChildren.push(ch);
    }
  }

  const attrStr = attrs.length > 0 ? " " + attrs.join(" ") : "";
  const rawVal = node.get();
  const hasText = rawVal !== null && rawVal !== undefined && String(rawVal).length > 0;
  const textStr = hasText ? escapeXmlText(String(rawVal)) : "";

  if (elemChildren.length === 0) {
    if (!hasText) return `${pad}<${tagName}${attrStr} />`;
    return `${pad}<${tagName}${attrStr}>${textStr}</${tagName}>`;
  }

  const nextDepth = depth < 0 ? -1 : depth - 1;
  const childBlocks = elemChildren.map((ch) =>
    serializeXmlNode(
      ch,
      stripKeySuffix(ch.name(), "item"),
      level + 1,
      padUnit,
      newline,
      autoIgnore,
      nextDepth
    )
  );

  if (!newline) {
    return `<${tagName}${attrStr}>${textStr}${childBlocks.join("")}</${tagName}>`;
  }

  const innerLines: string[] = [];
  if (hasText) innerLines.push(`${padUnit.repeat(level + 1)}${textStr}`);
  innerLines.push(...childBlocks);
  return `${pad}<${tagName}${attrStr}>${newline}${innerLines.join(newline)}${newline}${pad}</${tagName}>`;
}

export function exportXmlTree(node: Data, opts: XmlSchemaOptions = {}): string {
  const indent = opts.indent ?? 2;
  const autoIgnore = opts.autoIgnore ?? true;
  const newline = opts.newline ?? "\n";
  const tail = opts.tail ?? "\n";
  const depth = opts.depth ?? -1;
  const padUnit = newline && indent > 0 ? " ".repeat(indent) : "";
  const rootTag = stripKeySuffix(node.name(), "root");
  const body = serializeXmlNode(node, rootTag, 0, padUnit, newline, autoIgnore, depth);
  return body + tail;
}

interface ParsedXmlElem {
  tag: string;
  attrs: Array<[string, string]>;
  textParts: string[];
  children: ParsedXmlElem[];
}

function parseAttributes(raw: string): Array<[string, string]> {
  const out: Array<[string, string]> = [];
  let i = 0;
  const n = raw.length;
  while (i < n) {
    while (i < n && /\s/.test(raw[i])) i++;
    if (i >= n || raw[i] === "/") break;
    const nameStart = i;
    while (i < n && !/[\s=/]/.test(raw[i])) i++;
    const attrName = raw.slice(nameStart, i);
    if (!attrName) break;
    while (i < n && /\s/.test(raw[i])) i++;
    let attrVal = "";
    if (i < n && raw[i] === "=") {
      i++;
      while (i < n && /\s/.test(raw[i])) i++;
      if (i < n && (raw[i] === '"' || raw[i] === "'")) {
        const q = raw[i++];
        const valStart = i;
        while (i < n && raw[i] !== q) i++;
        attrVal = unescapeXml(raw.slice(valStart, i));
        if (i < n && raw[i] === q) i++;
      } else {
        const valStart = i;
        while (i < n && !/[\s/]/.test(raw[i])) i++;
        attrVal = unescapeXml(raw.slice(valStart, i));
      }
    }
    out.push([attrName, attrVal]);
  }
  return out;
}

function parseXmlDocument(src: string, lenientHtml: boolean): ParsedXmlElem | null {
  let text = src;
  if (lenientHtml) {
    text = text
      .replace(/<script\b[^>]*>[\s\S]*?<\/script>/gi, "")
      .replace(/<style\b[^>]*>[\s\S]*?<\/style>/gi, "");
  }

  const virtualRoot: ParsedXmlElem = { tag: "root", attrs: [], textParts: [], children: [] };
  const stack: ParsedXmlElem[] = [virtualRoot];
  let pos = 0;
  const len = text.length;

  while (pos < len) {
    const lt = text.indexOf("<", pos);
    if (lt === -1) {
      const tail = text.slice(pos);
      if (stack.length > 1 && tail) stack[stack.length - 1].textParts.push(unescapeXml(tail));
      break;
    }
    if (lt > pos && stack.length > 1) {
      stack[stack.length - 1].textParts.push(unescapeXml(text.slice(pos, lt)));
    }

    if (text.startsWith("<!--", lt)) {
      const end = text.indexOf("-->", lt + 4);
      if (end === -1) return lenientHtml ? virtualRoot : null;
      pos = end + 3;
      continue;
    }
    if (text.startsWith("<![CDATA[", lt)) {
      const end = text.indexOf("]]>", lt + 9);
      if (end === -1) return null;
      if (stack.length > 1) stack[stack.length - 1].textParts.push(text.slice(lt + 9, end));
      pos = end + 3;
      continue;
    }
    if (text.startsWith("<?", lt)) {
      const end = text.indexOf("?>", lt + 2);
      if (end === -1) return null;
      pos = end + 2;
      continue;
    }
    if (text.startsWith("<!", lt)) {
      const end = text.indexOf(">", lt + 2);
      if (end === -1) return null;
      pos = end + 1;
      continue;
    }

    // Find '>' outside quotes
    let gt = lt + 1;
    let quote = "";
    while (gt < len) {
      const ch = text[gt];
      if (quote) {
        if (ch === quote) quote = "";
      } else if (ch === '"' || ch === "'") {
        quote = ch;
      } else if (ch === ">") {
        break;
      }
      gt++;
    }
    if (gt >= len) return lenientHtml ? virtualRoot : null;

    const rawTag = text.slice(lt + 1, gt).trim();
    pos = gt + 1;
    if (!rawTag) continue;

    if (rawTag.startsWith("/")) {
      const closeName = rawTag.slice(1).trim();
      if (!lenientHtml) {
        if (stack.length <= 1 || stack[stack.length - 1].tag !== closeName) return null;
        stack.pop();
      } else {
        const lower = closeName.toLowerCase();
        let matchIdx = -1;
        for (let i = stack.length - 1; i >= 1; i--) {
          if (stack[i].tag.toLowerCase() === lower) {
            matchIdx = i;
            break;
          }
        }
        if (matchIdx >= 1) stack.length = matchIdx;
      }
      continue;
    }

    const selfClosing = rawTag.endsWith("/");
    const content = selfClosing ? rawTag.slice(0, -1).trim() : rawTag;
    const spaceIdx = content.search(/\s/);
    const tagName = spaceIdx === -1 ? content : content.slice(0, spaceIdx);
    if (!tagName) return lenientHtml ? virtualRoot : null;
    const attrPart = spaceIdx === -1 ? "" : content.slice(spaceIdx + 1);

    const elem: ParsedXmlElem = {
      tag: tagName,
      attrs: parseAttributes(attrPart),
      textParts: [],
      children: [],
    };
    stack[stack.length - 1].children.push(elem);

    const isVoid = lenientHtml && HTML_VOID_TAGS.has(tagName.toLowerCase());
    if (!selfClosing && !isVoid) {
      stack.push(elem);
    }
  }

  if (!lenientHtml && stack.length !== 1) return null;
  if (virtualRoot.children.length === 0) return null;
  if (lenientHtml && virtualRoot.children.length > 1) return virtualRoot;
  return virtualRoot.children[0];
}

function elemToData(elem: ParsedXmlElem, target: Data): void {
  const joined = elem.textParts.join("").trim();
  if (joined.length > 0) {
    target.set(joined);
  }
  for (const [k, v] of elem.attrs) {
    target.append(`@${k}`).set(v);
  }
  for (const ch of elem.children) {
    const chData = target.append(ch.tag);
    elemToData(ch, chData);
  }
}

export function importXmlTree(
  node: Data,
  rawXml: string,
  copyFlags: number = COPY_DEFAULT
): boolean {
  if (!rawXml || !rawXml.trim()) return false;
  const parsedElem = parseXmlDocument(rawXml, false) ?? parseXmlDocument(rawXml, true);
  if (!parsedElem) return false;
  const parsed = new Data("xml_import");
  elemToData(parsedElem, parsed);
  node.copy(parsed, copyFlags);
  return true;
}

// ============================================================================
// Markdown Schema (MdS) — ATX headings <-> child hierarchy, value <-> content
// ============================================================================

const MD_DROP_CHARS = new Set(["*", "_", "`", "[", "]", "(", ")", "#", "\\"]);
const MD_SPACE_CHARS = new Set(["/", "|", "<", ">", ":", '"', "?", "\t", "\r", "\n"]);

function cleanHeadingText(text: string): string {
  let out = "";
  for (let i = 0; i < text.length; i++) {
    const c = text[i];
    if (MD_DROP_CHARS.has(c)) continue;
    if (MD_SPACE_CHARS.has(c)) out += " ";
    else out += c;
  }
  return out.replace(/^ +| +$/g, "");
}

interface HeadingLine {
  level: number;
  rawTitle: string;
  cleanTitle: string;
}

function parseHeadingLine(line: string): HeadingLine | null {
  let i = 0;
  while (i < line.length && line[i] === " " && i < 3) i++;
  if (i >= line.length || line[i] !== "#") return null;

  let level = 0;
  while (i < line.length && line[i] === "#") {
    level++;
    i++;
  }
  if (level < 1 || level > 6) return null;
  if (i < line.length && line[i] !== " " && line[i] !== "\t") return null;

  while (i < line.length && (line[i] === " " || line[i] === "\t")) i++;
  let title = line.slice(i).replace(/[ \t]+$/, "");

  if (title.length > 0) {
    let hashEnd = title.length - 1;
    while (hashEnd > 0 && title[hashEnd] === "#") hashEnd--;
    if (hashEnd < title.length - 1 && (title[hashEnd] === " " || title[hashEnd] === "\t")) {
      title = title.slice(0, hashEnd + 1).replace(/[ \t]+$/, "");
    } else if (/^#+$/.test(title)) {
      title = "";
    }
  }

  return {
    level,
    rawTitle: title,
    cleanTitle: cleanHeadingText(title),
  };
}

function updateCodeFence(
  line: string,
  inFence: boolean,
  fenceMarker: string
): [boolean, string] {
  let i = 0;
  while (i < line.length && (line[i] === " " || line[i] === "\t") && i < 3) i++;
  if (i >= line.length || (line[i] !== "`" && line[i] !== "~")) {
    return [inFence, fenceMarker];
  }
  const ch = line[i];
  let len = 0;
  while (i + len < line.length && line[i + len] === ch) len++;
  if (len < 3) return [inFence, fenceMarker];
  if (!inFence) return [true, ch.repeat(len)];
  if (ch === fenceMarker[0] && len >= fenceMarker.length) return [false, ""];
  return [true, fenceMarker];
}

function trimTrailingWs(s: string): string {
  return s.replace(/[ \t\r\n]+$/, "");
}

function exportMdNodeRecursive(
  node: Data,
  chunks: string[],
  parentLevel: number,
  autoIgnore: boolean,
  depth: number
): void {
  let actualLevel = parentLevel + 1;
  const levelNode = node.find("_level");
  if (levelNode && typeof levelNode.get() === "number") {
    actualLevel = Math.trunc(levelNode.get<number>());
  }
  actualLevel = Math.min(actualLevel, 6);

  if (actualLevel > 0) {
    const titleNode = node.find("_title");
    const title =
      titleNode && titleNode.get() !== null && titleNode.get() !== undefined
        ? String(titleNode.get())
        : stripKeySuffix(node.name(), "");
    if (title.length > 0) {
      chunks.push(`${"#".repeat(actualLevel)} ${title}\n`);
    }
  }

  const val = node.get();
  if (val !== null && val !== undefined) {
    const content = String(val);
    if (content.length > 0) {
      chunks.push(content.endsWith("\n") ? content : `${content}\n`);
    }
  }

  if (actualLevel > 0) {
    chunks.push("\n");
  }

  if (depth === 0) return;
  const nextDepth = depth < 0 ? -1 : depth - 1;
  for (const child of node) {
    if (autoIgnore && child.name().startsWith("_")) continue;
    exportMdNodeRecursive(child, chunks, actualLevel, autoIgnore, nextDepth);
  }
}

export function exportMdTree(node: Data, opts: MdSchemaOptions = {}): string {
  const autoIgnore = opts.autoIgnore ?? true;
  const depth = opts.depth ?? -1;
  const chunks: string[] = [];

  if (node.get() !== null && node.get() !== undefined && !node.find("_level")) {
    const preamble = String(node.get());
    if (preamble.length > 0) {
      chunks.push(preamble.endsWith("\n") ? preamble : `${preamble}\n`);
      chunks.push("\n");
    }
  }

  if (depth === 0) return chunks.join("");
  const nextDepth = depth < 0 ? -1 : depth - 1;
  for (const child of node) {
    if (autoIgnore && child.name().startsWith("_")) continue;
    exportMdNodeRecursive(child, chunks, 0, autoIgnore, nextDepth);
  }
  return chunks.join("");
}

function importMdDirect(root: Data, md: string): void {
  const lines = md.split("\n");
  const stack: Array<{ node: Data; level: number }> = [{ node: root, level: 0 }];
  let currentNode = root;
  let contentBuf: string[] = [];
  let inFence = false;
  let fenceMarker = "";

  const flush = (target: Data): void => {
    const trimmed = trimTrailingWs(contentBuf.join("\n"));
    contentBuf = [];
    if (trimmed.length > 0) target.set(trimmed);
  };

  for (let rawLine of lines) {
    if (rawLine.endsWith("\r")) rawLine = rawLine.slice(0, -1);
    const wasInFence = inFence;
    [inFence, fenceMarker] = updateCodeFence(rawLine, inFence, fenceMarker);
    if (wasInFence || inFence) {
      contentBuf.push(rawLine);
      continue;
    }

    const heading = parseHeadingLine(rawLine);
    if (heading) {
      flush(currentNode);
      while (stack.length > 1 && stack[stack.length - 1].level >= heading.level) {
        stack.pop();
      }
      const parentEntry = stack[stack.length - 1];
      const expectedLevel = parentEntry.level + 1;
      const newNode = parentEntry.node.append(heading.cleanTitle);
      if (heading.cleanTitle !== heading.rawTitle) {
        newNode.append("_title").set(heading.rawTitle);
      }
      if (heading.level !== expectedLevel) {
        newNode.append("_level").set(heading.level);
      }
      stack.push({ node: newNode, level: heading.level });
      currentNode = newNode;
    } else {
      contentBuf.push(rawLine);
    }
  }

  flush(currentNode);
}

export function importMdTree(
  node: Data,
  md: string,
  copyFlags: number = COPY_DEFAULT
): boolean {
  if (!md) return false;
  const parsed = new Data("md_import");
  importMdDirect(parsed, md);
  node.copy(parsed, copyFlags);
  return true;
}
