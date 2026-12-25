# VE JavaScript / TypeScript Runtime & Clients

This directory contains the native TypeScript/JavaScript VE runtime (`ve` + `ve/react`) as well as standalone transport clients (`@ve/sdk`, `veservice.js`) and MCP tooling (`ve-mcp`).

**All JS/TS packages speak the exact same VE Envelope v2.2 protocol, symmetric HTTP routes, and unified `VEBN` `.bin` format as `ve/cpp` and `ve/py`.**

---

## Packages

| Path           | Description                                                                                 |
| -------------- | ------------------------------------------------------------------------------------------- |
| `ve/`          | Pure TypeScript VE runtime: `Data`, `Asset`, `Command`, `Schema`, `NodeClient`, `ve/react`  |
| `ve-sdk/`      | Standalone transport SDK: `VeHttpClient`, `VeWsClient`, `VeBinTcpClient`                    |
| `veservice.js` | Zero-bundler browser WebSocket client                                                       |
| `ve-mcp/`      | Cursor MCP adapter calling VE through `POST /ve`                                            |

---

## 1. `ve` — Native TypeScript Runtime (`ve/js/ve`)

### Build & Test

```bash
cd ve/js/ve
npm install
npm test
```

### `Data` (Mutable Reactive Tree) & `Asset` (Immutable `VEBN` Binary Shards)

`Data` and `Asset` share the C++ `Node` addressing model (`name`, `name#N` duplicate siblings, `#N` anonymous children, coexistence of node value + ordered children, 2×2 `at`/`find`/`set`/`get`, and filesystem-style `cd`):

```ts
import ve, { Asset, a, asset, batch, cmd, d, schema } from "ve";

// 1. Mutable Data tree (2x2: at/set create paths; find/get never create)
batch(() => {
  d("robot/state/power").set(1);
  d("robot/joints").fromNative([{ pos: 0.1 }, { pos: 0.2 }]);
  d("page/div").append("p").set("first");
  d("page/div").append("p").set("second");
});

console.log(d("page/div").ls());              // ["p#0", "p#1"]
console.log(d("page/div/p#1").cd("../p#0")?.get()); // "first"
console.log(d().search("pos"));               // ["robot/joints/#0/pos", "robot/joints/#1/pos"]

// Watch signals (exact-node onChanged, or opt-in bubbling via watchAll(on, depth))
const unsub = d("robot/state/power").onChanged((ev) => {
  console.log("power ->", ev.value);
});

// Promises on single-shot events
const nextChange = d("robot/state/power").once();

// 2. Immutable read-only Asset shard (unified VEBN .bin, raw or GZIP-compressed)
const binBytes = schema.fromData("bin", d("robot"), { compress: true, checksum: true });
asset.mount("snapshot/robot", Asset.fromBytes(binBytes));
console.log(a("snapshot/robot/joints/#1/pos")?.get()); // 0.2

// Text schemas: "json", "xml", "md"
const xmlText = schema.fromData("xml", d("page/div"));
```

### `Command` Registry (`cmd`)

Commands store their registration metadata directly in the `ve/factory/cmd/...` subtree (aligned with C++ `ve::factory`):

```ts
import { Result, cmd } from "ve";

cmd.reg("math.scale", ({ x = 1, k = 2 }) => ({ out: Number(x) * Number(k) }), {
  description: "Multiply x by k",
});

const res = await cmd.run<{ out: number }>("math.scale", { x: 21, k: 2 });
if (res.isSuccess()) console.log(res.data.out); // 42

console.log(cmd.keys()); // ["math.scale"]
```

### `NodeClient` (`ve.connect` / `ve.mount`)

`NodeClient` unifies `Data` synchronization, `Asset` shard transfer, and remote `Command` discovery/execution over WebSocket + HTTP (interoperating directly with C++ `NodeWsServer` / `NodeHttpServer` and Python `ve.create_app()`):

- Client configuration lives at `ve/client/node/<key>/config/{url,http_url,mount_path,subscribe_root,subscribe_paths,reconnect,reconnect_ms,timeout_ms}`.
- Live telemetry lives at `ve/client/node/<key>/runtime/{connected,last_error,bytes_sent,bytes_received,messages_received,events_received}`.

```ts
import ve, { a, cmd, d } from "ve";

const client = await ve.connect("ws://127.0.0.1:12000/ws");

// Exact-path subscription (no whole-tree watchAll overhead by default)
await client.subscribe("robot/state/power", { depth: 0, immediate: true });

// Pull or push immutable VEBN Asset shards over /a & /asset
await client.fetchAsset("catalog", undefined, { compress: true });
console.log(a("catalog/arm6/dof")?.get());

// Remote commands are auto-discovered via `op: "commands"` and callable via `cmd.run`
await cmd.run("robot.home");

// Explicit two-stage async execution (`accepted: true` -> completion reply)
await client.call("job.compute", { x: 21 }, {
  async: true,
  onAccepted: () => console.log("Job accepted by server"),
});
```

### React 18/19 Bindings (`ve/react`)

Fine-grained `useSyncExternalStore` hooks ensure leaf updates re-render **only** the subscribed component (zero store boilerplate, zero parent list re-renders):

```tsx
import { cmd } from "ve";
import { useAsset, useChildren, useData } from "ve/react";

function JointRow({ path }: { path: string }) {
  const [pos, setPos] = useData<number>(`${path}/pos`);
  return <button onClick={() => setPos((pos ?? 0) + 0.1)}>{pos}</button>;
}

function RobotPanel() {
  const dof = useAsset<number>("catalog/arm6/dof");
  const joints = useChildren("robot/joints"); // re-renders only on child add/remove/reorder
  return (
    <div>
      <h4>Arm ({dof} DOF)</h4>
      {joints.map((j) => <JointRow key={j.path()} path={j.path()} />)}
      <button onClick={() => cmd.run("robot.home")}>Home</button>
    </div>
  );
}
```

Available hooks in `ve/react`:
- `useData<T>(target)` — returns `[value, setValue]` subscribed to `DATA_CHANGED` on that exact node
- `useValue<T>(target)` — read-only value hook for `DATA_CHANGED`
- `useChildren(target)` — returns direct `{ key, data }[]` children, updating only on `DATA_ADDED` / `DATA_REMOVED` / `DATA_REORDERED`
- `useWatch(target, depth = 0)` — subscribes to a node (`depth = 0`, default) or subtree (`depth != 0`, enables `watchAll(true, depth)`)
- `useAsset<T>(path)` — reads an immutable `Asset` value and updates if the mount table changes

---

## 2. HTTP Endpoints (`NodeHttpServer`)

`NodeHttpServer` (C++ port `12000`, Python `ve.create_app()`) exposes symmetric short (read-only) and long (read/write/exec) routes (`:` is accepted as the duplicate-key separator in URLs, e.g. `item:1` -> `item#1`):

- **Short routes (`GET` only, read-only, never auto-create, `404` if missing)**:
  - `GET /d`, `GET /d/<path>` — export `Data` subtree as JSON
  - `GET /a`, `GET /a/<path>` — list `Asset` mounts or read `Asset` JSON (`?format=bin` for `VEBN` binary, `&compress=1` for GZIP)
  - `GET /cmd`, `GET /cmd/<name>` — list or describe commands
- **Long routes (`GET` + `PUT` / `POST` / `DELETE`)**:
  - `GET|PUT|POST|DELETE /data/<path>` (`PUT` merge `COPY_DEFAULT`, `POST` strict `COPY_STRICT`, `DELETE` remove node)
  - `GET|PUT|POST|DELETE /asset/<mount>` (`GET` downloads `VEBN` `.bin`, `PUT`/`POST` uploads `.bin` or JSON shard, `DELETE` unmounts)
  - `GET /command/<name>`, `POST /command/<name>` (`?async=1` returns HTTP `202` `{"code":0,"accepted":true}`)
- **Native Envelope & Health**:
  - `POST /ve` — Envelope v2.2 (`op` / `cmd` / `batch`)
  - `GET /health` — `{"status":"ok","uptime_s":...}`

Examples:

```bash
curl http://127.0.0.1:12000/d/ve/server
curl -X PUT http://127.0.0.1:12000/data/test/tree -H "Content-Type: application/json" -d '{"a":1,"b":2}'
curl -X POST http://127.0.0.1:12000/command/search -H "Content-Type: application/json" -d '{"pattern":"port","top":5}'
curl -X POST http://127.0.0.1:12000/ve -H "Content-Type: application/json" -d '{"op":"get","id":1,"params":{"path":"ve/server/node/http/runtime/port"}}'
```

---

## 3. `@ve/sdk` (`ve/js/ve-sdk`)

Lightweight transport clients (`VeHttpClient`, `VeWsClient`, `VeBinTcpClient`) when you want direct RPC/envelope access without a local mirrored `Data` tree.

```bash
cd ve/js/ve-sdk
npm install
npm test
```

```ts
import { VeBinTcpClient, VeHttpClient, VeWsClient } from "@ve/sdk";

// HTTP (/ve + /d, /a, /cmd, /data, /command) with per-request deadlines & byte limits
const http = new VeHttpClient("http://127.0.0.1:12000", { timeout: 5000 });
await http.health();
const meta = await http.meta("config");
const page = await http.children("config", { limit: 8, meta: true });

// WebSocket (port 12100)
const ws = new VeWsClient({ url: "ws://127.0.0.1:12100" });
ws.connect();
const stop = ws.subscribe("config/value", (path, value) => console.log(path, value));

// Binary TCP MessagePack frames (port 11000, Node.js)
const bin = new VeBinTcpClient({ host: "127.0.0.1", port: 11000 });
await bin.connect();
const port = await bin.get("ve/server/node/http/runtime/port");
```

See [ve-sdk/README.md](ve-sdk/README.md) for request cancellation, deadlines, response byte limits, and `sendRaw()` numeric precision details.

---

## 4. Browser Script Without a Bundler (`veservice.js`)

```html
<script>
  var _ve_ws_url = "ws://127.0.0.1:12100";
  function veServiceCallback(svc) {
    svc.get("ve/server/node/ws/runtime/port").then(console.log);
  }
</script>
<script src="path/to/veservice.js"></script>
```

Run the standalone connection lifecycle tests with:

```bash
node --test ve/js/test/veservice.test.cjs
```

---

## Choosing an Interface

- **Full frontend/Node.js state & React apps**: use `ve` (`Data` + `Asset` + `cmd` + `NodeClient` + `ve/react`)
- **Read-only inspection or curl**: use `GET /d/<path>`, `GET /a/<path>`, `GET /cmd/<name>`
- **Stateless HTTP client with response size/timeout guards**: use `VeHttpClient` (`@ve/sdk`)
- **High-frequency Node.js IPC to C++ `BinTcpServer`**: use `VeBinTcpClient` (`@ve/sdk`)
- **Zero-build HTML debug page**: use `veservice.js`
