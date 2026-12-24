/**
 * Fine-grained React 18/19 hooks for VE Data, Asset, and Command.
 *
 * Uses useSyncExternalStore + synchronous batch-flush coalescing:
 *  - Single mutations notify synchronously (zero microtask lag, zero tearing).
 *  - Mutations inside `batch(() => ...)` coalesce to a single notification when
 *    the outer batch exits.
 *  - Updating a single leaf node re-renders ONLY components reading that leaf.
 */

import { useCallback, useRef, useSyncExternalStore } from "react";
import { Asset, a, asset } from "./asset.js";
import { type CommandMeta, _listCommandMeta, cmd } from "./command.js";
import {
  DATA_ADDED,
  DATA_CHANGED,
  DATA_REMOVED,
  DATA_REORDERED,
  Data,
  _addBatchFlushHook,
  _currentBatchDepth,
  d,
} from "./data.js";

function createCoalescedNotify(onStoreChange: () => void): () => void {
  let pendingInBatch = false;
  return () => {
    if (_currentBatchDepth() > 0) {
      if (pendingInBatch) return;
      pendingInBatch = true;
      const unsub = _addBatchFlushHook(() => {
        unsub();
        pendingInBatch = false;
        onStoreChange();
      });
      return;
    }
    onStoreChange();
  };
}

function resolveDataTarget(target: string | Data | null): Data | null {
  if (target === null) return null;
  return typeof target === "string" ? d(target, true) : target;
}

/**
 * Subscribe ONLY to a single Data node's value (DATA_CHANGED).
 * Sibling or child mutations do NOT re-render this component.
 */
export function useData<T = unknown>(target: string | Data | null, defaultValue?: T): T {
  const node = resolveDataTarget(target);
  const subscribe = useCallback(
    (onStoreChange: () => void) => {
      if (!node) return () => {};
      const notify = createCoalescedNotify(onStoreChange);
      return node.on(DATA_CHANGED, notify);
    },
    [node]
  );
  const getSnapshot = useCallback(() => {
    if (!node) return defaultValue as T;
    const v = node.get<T>();
    return (v === null || v === undefined ? defaultValue : v) as T;
  }, [node, defaultValue]);

  return useSyncExternalStore(subscribe, getSnapshot, getSnapshot);
}

/**
 * Subscribe ONLY to direct child structural mutations (DATA_ADDED / DATA_REMOVED / DATA_REORDERED).
 * Leaf value updates inside children do NOT re-render this list component.
 */
export function useChildren(
  target: string | Data | null
): Array<{ key: string; data: Data }> {
  const node = resolveDataTarget(target);
  const cacheRef = useRef<{
    node: Data | null;
    version: number;
    list: Array<{ key: string; data: Data }>;
  }>({
    node: null,
    version: -1,
    list: [],
  });
  const versionRef = useRef(0);

  const subscribe = useCallback(
    (onStoreChange: () => void) => {
      if (!node) return () => {};
      const notify = createCoalescedNotify(() => {
        versionRef.current += 1;
        onStoreChange();
      });
      const u1 = node.on(DATA_ADDED, notify);
      const u2 = node.on(DATA_REMOVED, notify);
      const u3 = node.on(DATA_REORDERED, notify);
      return () => {
        u1();
        u2();
        u3();
      };
    },
    [node]
  );

  const getSnapshot = useCallback(() => {
    if (!node) return cacheRef.current.list.length === 0 ? cacheRef.current.list : [];
    if (cacheRef.current.node !== node || cacheRef.current.version !== versionRef.current) {
      cacheRef.current = {
        node,
        version: versionRef.current,
        list: node.childEntries(),
      };
    }
    return cacheRef.current.list;
  }, [node]);

  return useSyncExternalStore(subscribe, getSnapshot, getSnapshot);
}

/**
 * Explicitly subscribe to activation on a node (defaults to `depth = 0`, single-node `watch(true)`
 * rather than subtree-wide `watchAll`, avoiding accidental whole-tree watching).
 * Pass a positive `depth` (e.g. `depth = 1`) only when bounded subtree bubbling is intentionally required.
 */
export function useWatch(target: string | Data | null, depth: number = 0): number {
  const node = resolveDataTarget(target);
  const revRef = useRef(0);
  const subscribe = useCallback(
    (onStoreChange: () => void) => {
      if (!node) return () => {};
      if (depth === 0) node.watch(true);
      else node.watchAll(true, depth);
      const notify = createCoalescedNotify(() => {
        revRef.current += 1;
        onStoreChange();
      });
      return node.onActivated((ev) => {
        if (depth !== 0 && ev.signal === DATA_ADDED && ev.value instanceof Data) {
          let dist = 1;
          let p = ev.source;
          while (p && p !== node) {
            dist++;
            p = p.parent()!;
          }
          if (depth < 0 || dist <= depth) {
            ev.value.watchAll(true, depth < 0 ? -1 : depth - dist);
          }
        }
        notify();
      });
    },
    [node, depth]
  );
  const getSnapshot = useCallback(() => revRef.current, []);
  return useSyncExternalStore(subscribe, getSnapshot, getSnapshot);
}

/**
 * Read-only Asset lookup. Zero per-node subscription overhead;
 * updates ONLY if the mount table mounts/unmounts a shard.
 */
export function useAsset<T = unknown>(target: string | Asset | null, defaultValue?: T): T {
  const subscribe = useCallback((onStoreChange: () => void) => {
    if (typeof target !== "string") return () => {};
    return asset.onChange(() => onStoreChange());
  }, [target]);
  const getSnapshot = useCallback(() => {
    const node = typeof target === "string" ? a(target) : target;
    const v = node ? node.get<T>() : null;
    return (v === null || v === undefined ? defaultValue : v) as T;
  }, [target, defaultValue]);

  return useSyncExternalStore(subscribe, getSnapshot, getSnapshot);
}

/**
 * Subscribe to the live Command registry (local + remote CRUD).
 */
export function useCommands(prefix: string = ""): CommandMeta[] {
  const cacheRef = useRef<{ prefix: string; version: number; list: CommandMeta[] }>({
    prefix: "",
    version: -1,
    list: [],
  });
  const versionRef = useRef(0);

  const subscribe = useCallback((onStoreChange: () => void) => {
    const notify = createCoalescedNotify(() => {
      versionRef.current += 1;
      onStoreChange();
    });
    return cmd.onChange(notify);
  }, []);

  const getSnapshot = useCallback(() => {
    if (cacheRef.current.prefix !== prefix || cacheRef.current.version !== versionRef.current) {
      const all = _listCommandMeta(cmd);
      cacheRef.current = {
        prefix,
        version: versionRef.current,
        list: prefix ? all.filter((m) => m.name.startsWith(prefix)) : all,
      };
    }
    return cacheRef.current.list;
  }, [prefix]);

  return useSyncExternalStore(subscribe, getSnapshot, getSnapshot);
}
