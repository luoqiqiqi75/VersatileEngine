/**
 * Fine-grained React 18/19 hooks for VE Data, Asset, and Command.
 *
 * Uses useSyncExternalStore + microtask coalescing so updating a single leaf
 * node re-renders ONLY components reading that leaf — never the whole tree.
 */

import { useCallback, useRef, useSyncExternalStore } from "react";
import { a, asset } from "./asset.js";
import { type CommandMeta, cmd } from "./command.js";
import { DATA_ADDED, DATA_CHANGED, DATA_REMOVED, Data, d } from "./data.js";

function createCoalescedNotify(onStoreChange: () => void): () => void {
  let scheduled = false;
  return () => {
    if (scheduled) return;
    scheduled = true;
    queueMicrotask(() => {
      scheduled = false;
      onStoreChange();
    });
  };
}

/**
 * Subscribe ONLY to a single Data node's value (DATA_CHANGED).
 * Sibling or child mutations do NOT re-render this component.
 */
export function useData<T = unknown>(path: string, defaultValue?: T): T {
  const node = d(path, true);
  const subscribe = useCallback(
    (onStoreChange: () => void) => {
      const notify = createCoalescedNotify(onStoreChange);
      return node.on(DATA_CHANGED, notify);
    },
    [node]
  );
  const getSnapshot = useCallback(() => {
    const v = node.get<T>();
    return (v === null || v === undefined ? defaultValue : v) as T;
  }, [node, defaultValue]);

  return useSyncExternalStore(subscribe, getSnapshot, getSnapshot);
}

/**
 * Subscribe ONLY to direct child additions/removals (DATA_ADDED / DATA_REMOVED).
 * Leaf value updates inside children do NOT re-render this list component.
 */
export function useChildren(path: string): Array<{ key: string; data: Data }> {
  const node = d(path, true);
  const cacheRef = useRef<{ version: number; list: Array<{ key: string; data: Data }> }>({
    version: -1,
    list: [],
  });
  const versionRef = useRef(0);

  const subscribe = useCallback(
    (onStoreChange: () => void) => {
      const notify = createCoalescedNotify(() => {
        versionRef.current += 1;
        onStoreChange();
      });
      const u1 = node.on(DATA_ADDED, notify);
      const u2 = node.on(DATA_REMOVED, notify);
      return () => {
        u1();
        u2();
      };
    },
    [node]
  );

  const getSnapshot = useCallback(() => {
    if (cacheRef.current.version !== versionRef.current) {
      cacheRef.current = {
        version: versionRef.current,
        list: node.childEntries(),
      };
    }
    return cacheRef.current.list;
  }, [node]);

  return useSyncExternalStore(subscribe, getSnapshot, getSnapshot);
}

/**
 * Explicitly subscribe to subtree bubbling (DATA_ACTIVATED) on a node.
 * Returns a monotonically increasing revision counter when anything under path changes.
 */
export function useWatch(path: string): number {
  const node = d(path, true);
  const revRef = useRef(0);
  const subscribe = useCallback(
    (onStoreChange: () => void) => {
      node.watch(true);
      const notify = createCoalescedNotify(() => {
        revRef.current += 1;
        onStoreChange();
      });
      return node.onActivated(notify);
    },
    [node]
  );
  const getSnapshot = useCallback(() => revRef.current, []);
  return useSyncExternalStore(subscribe, getSnapshot, getSnapshot);
}

/**
 * Read-only Asset lookup. Zero per-node subscription overhead;
 * updates ONLY if the mount table mounts/unmounts a shard.
 */
export function useAsset<T = unknown>(path: string, defaultValue?: T): T {
  const subscribe = useCallback((onStoreChange: () => void) => {
    return asset.onChange(() => onStoreChange());
  }, []);
  const getSnapshot = useCallback(() => {
    const node = a(path);
    const v = node ? node.get<T>() : null;
    return (v === null || v === undefined ? defaultValue : v) as T;
  }, [path, defaultValue]);

  return useSyncExternalStore(subscribe, getSnapshot, getSnapshot);
}

/**
 * Subscribe to the live Command registry (local + remote CRUD).
 */
export function useCommands(prefix: string = ""): CommandMeta[] {
  const cacheRef = useRef<{ version: number; list: CommandMeta[] }>({ version: -1, list: [] });
  const versionRef = useRef(0);

  const subscribe = useCallback((onStoreChange: () => void) => {
    const notify = createCoalescedNotify(() => {
      versionRef.current += 1;
      onStoreChange();
    });
    return cmd.onChange(notify);
  }, []);

  const getSnapshot = useCallback(() => {
    if (cacheRef.current.version !== versionRef.current) {
      const all = cmd.listMeta();
      cacheRef.current = {
        version: versionRef.current,
        list: prefix ? all.filter((m) => m.name.startsWith(prefix)) : all,
      };
    }
    return cacheRef.current.list;
  }, [prefix]);

  return useSyncExternalStore(subscribe, getSnapshot, getSnapshot);
}
