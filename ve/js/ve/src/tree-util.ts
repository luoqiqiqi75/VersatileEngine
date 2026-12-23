/**
 * Shared iterative DFS search & debug formatting helpers for VE Data and Asset trees.
 * Aligned with C++ `cmd::search` (`ve/cpp/src/service/cmd_commands.cpp`).
 */

export interface SearchOptions {
  mode?: "contains" | "glob" | "exact";
  target?: "key" | "value";
  caseSensitive?: boolean;
  top?: number;
}

export interface SearchableNode<N> {
  name(): string;
  get(): unknown;
  childEntries(): ReadonlyArray<{ key: string; node: N }>;
}

function globMatch(pat: string, text: string): boolean {
  let p = 0;
  let t = 0;
  let star = -1;
  let ts = 0;
  const pn = pat.length;
  const tn = text.length;
  while (t < tn) {
    if (p < pn && (pat[p] === "?" || pat[p] === text[t])) {
      p++;
      t++;
    } else if (p < pn && pat[p] === "*") {
      star = p++;
      ts = t;
    } else if (star !== -1) {
      p = star + 1;
      t = ++ts;
    } else {
      return false;
    }
  }
  while (p < pn && pat[p] === "*") p++;
  return p === pn;
}

function stringifySearchValue(val: unknown): string | null {
  if (val === null || val === undefined) return null;
  if (typeof val === "string") return val;
  if (typeof val === "number" || typeof val === "boolean" || typeof val === "bigint") {
    return String(val);
  }
  if (val instanceof Uint8Array) return `<Uint8Array(${val.byteLength})>`;
  try {
    return JSON.stringify(val);
  } catch {
    return String(val);
  }
}

export function searchNodeTree<N>(
  start: N,
  getName: (n: N) => string,
  getValue: (n: N) => unknown,
  getEntries: (n: N) => ReadonlyArray<{ key: string; child: N }>,
  pattern: string,
  opts: SearchOptions = {}
): string[] {
  const mode = opts.mode ?? "contains";
  const target = opts.target ?? "key";
  const cs = opts.caseSensitive ?? false;
  const top = opts.top ?? 100;

  if (!pattern) throw new Error("pattern required");
  if (top <= 0) throw new Error("top must be > 0");
  if (mode !== "contains" && mode !== "glob" && mode !== "exact") {
    throw new Error(`unknown mode: ${String(mode)}`);
  }
  if (target !== "key" && target !== "value") {
    throw new Error(`unknown target: ${String(target)}`);
  }

  const pat = cs ? pattern : pattern.toLowerCase();
  const match = (raw: string): boolean => {
    const hay = cs ? raw : raw.toLowerCase();
    if (mode === "contains") return hay.includes(pat);
    if (mode === "exact") return hay === pat;
    return globMatch(pat, hay);
  };

  interface Frame {
    entries: ReadonlyArray<{ key: string; child: N }>;
    idx: number;
    prefix: string;
  }

  const out: string[] = [];
  const stack: Frame[] = [{ entries: getEntries(start), idx: 0, prefix: "" }];

  while (stack.length > 0 && out.length < top) {
    const frame = stack[stack.length - 1];
    if (frame.idx >= frame.entries.length) {
      stack.pop();
      continue;
    }
    const { key, child } = frame.entries[frame.idx++];
    const curPath = frame.prefix ? `${frame.prefix}/${key}` : key;

    let hit = false;
    if (target === "key") {
      hit = match(getName(child));
    } else {
      const s = stringifySearchValue(getValue(child));
      if (s !== null) hit = match(s);
    }
    if (hit) {
      out.push(curPath);
      if (out.length >= top) break;
    }

    const subEntries = getEntries(child);
    if (subEntries.length > 0) {
      stack.push({ entries: subEntries, idx: 0, prefix: curPath });
    }
  }

  return out;
}

export function formatValuePreview(val: unknown): string {
  if (val === null || val === undefined) return "";
  if (val instanceof Uint8Array) return `<Uint8Array(${val.byteLength})>`;
  if (typeof val === "string") {
    return val.length > 80 ? JSON.stringify(val.slice(0, 77) + "...") : JSON.stringify(val);
  }
  try {
    const s = JSON.stringify(val);
    return s.length > 80 ? s.slice(0, 77) + "..." : s;
  } catch {
    return String(val);
  }
}

export function formatTreeDump<N>(
  root: N,
  rootLabel: string,
  getValue: (n: N) => unknown,
  getCount: (n: N) => number,
  getEntries: (n: N) => ReadonlyArray<{ key: string; child: N }>,
  depth: number = -1,
  indent: number = 2
): string {
  const lines: string[] = [];
  const rootVal = formatValuePreview(getValue(root));
  const rootCnt = getCount(root);
  const rootTrunc = depth === 0 && rootCnt > 0 ? `  … (${rootCnt} children)` : "";
  lines.push(`${rootLabel}${rootVal ? ` = ${rootVal}` : ""}${rootTrunc}`);
  if (depth === 0 || rootCnt === 0) return lines.join("\n");

  const padUnit = " ".repeat(Math.max(0, indent - 1));
  const walk = (node: N, prefix: string, level: number): void => {
    const entries = getEntries(node);
    for (let i = 0; i < entries.length; i++) {
      const { key, child } = entries[i];
      const isLast = i === entries.length - 1;
      const branch = isLast ? `${padUnit}└─ ` : `${padUnit}├─ `;
      const valStr = formatValuePreview(getValue(child));
      const chCnt = getCount(child);
      const stopHere = depth >= 0 && level >= depth;
      const trunc = stopHere && chCnt > 0 ? `  … (${chCnt} children)` : "";
      lines.push(`${prefix}${branch}${key}${valStr ? ` = ${valStr}` : ""}${trunc}`);
      if (!stopHere && chCnt > 0) {
        const nextPrefix = prefix + (isLast ? `${padUnit}   ` : `${padUnit}│  `);
        walk(child, nextPrefix, level + 1);
      }
    }
  };

  walk(root, "", 1);
  return lines.join("\n");
}
