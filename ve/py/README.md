# VE Python Runtime & Transport Clients

This directory provides two complementary Python packages:

| Package     | Path              | Purpose                                                                                                   |
| ----------- | ----------------- | --------------------------------------------------------------------------------------------------------- |
| `ve`        | `ve/py/ve/`       | Pure Python VE runtime: `Data`, `Asset`, `Command`, `Schema`, `SyncHub`, FastAPI `Node*Server`, `NodeClient` |
| `ve_client` | `ve/py/ve_client/`| Lightweight multi-transport RPC client (`VeClient`, `AsyncVeClient`) for TCP JSON, MessagePack, and HTTP  |

---

## 1. `ve` — Native Python VE Runtime (`ve/py/ve`)

Pure Python implementation of VersatileEngine's `Node` (`Data` + `Asset`), `Command`, `Schema`, and Envelope v2.2 service/client layers — zero C++ bindings required, 100% wire- and binary-compatible with `ve/cpp` and `ve/js`.

### Run Tests

```bash
cd ve/py
uv run --no-project --with pytest --with fastapi --with httpx --with websockets pytest -v tests
```

### `Data` (Mutable Reactive Tree) & `Asset` (Immutable `VEBN` Shards)

```python
from ve import Asset, a, asset, batch, d, schema

# 1. Mutable Data tree (at/set auto-create paths; find/get never auto-create)
with batch():
    d("robot/state/power").set(1)
    d("robot/joints").from_native([{"pos": 0.1}, {"pos": 0.2}])
    d("items").append("tag").set("first")
    d("items").append("tag").set("second")

assert d("items").ls() == ["tag#0", "tag#1"]
assert d("items/tag#1").cd("../tag#0").get() == "first"
assert d().search("pos") == ["robot/joints/#0/pos", "robot/joints/#1/pos"]

# Signals: exact-node on_changed, or opt-in subtree bubbling via watch_all(True, depth)
unsub = d("robot/state/power").on_changed(lambda ev: print("power =", ev.value))

# 2. Immutable read-only Asset shard (byte-for-byte unified VEBN .bin with C++ & JS)
raw_bin = schema.from_data("bin", d("robot"), compress=True, checksum=True)
asset.mount("catalog/robot", Asset.from_bytes(raw_bin))
assert a("catalog/robot/joints/#1/pos").get() == 0.2

# Built-in schemas: "bin", "json", "xml", "md"
md_text = schema.from_data("md", d("robot"))
```

### `Command` Registry (`cmd`)

Registered commands automatically publish their instruction metadata under `d("ve/factory/cmd/...")`, matching C++ `ve::factory`:

```python
from ve import cmd, d

@cmd.reg("robot.set_mode", desc="Switch robot mode")
def set_mode(mode: str = "auto") -> dict:
    d("robot/mode").set(mode)
    return {"mode": mode}

res = await cmd.run("robot.set_mode", {"mode": "manual"})
assert res.is_ok and res.data == {"mode": "manual"}
```

### Server: FastAPI `NodeHttpServer` + `NodeWsServer` (`create_app` / `attach_to` / `serve`)

Exposes WebSocket (`/ws`, Envelope v2.2) and unified HTTP routes (`/d`, `/a`, `/cmd`, `/data`, `/asset`, `/command`, `/ve`, `/health`), publishing runtime telemetry under `ve/server/node/{http,ws}`:

```python
import asyncio
import ve

# Standalone FastAPI app (for uvicorn / ASGI) or attach_to(existing_app)
app = ve.create_app()

# Or run directly with Uvicorn (default port 12000)
if __name__ == "__main__":
    asyncio.run(ve.serve(host="127.0.0.1", port=12000))
```

### Client: Unified `NodeClient` (`ve.connect` / `ve.mount`)

Connects to any C++ `NodeWsServer`/`NodeHttpServer` or Python `SyncHub`, mirroring subscribed `Data` subtrees, transferring `Asset` `.bin` shards, and discovering remote `Command`s (state tracked under `ve/client/node/<key>/{config,runtime}`):

```python
import ve
from ve import a, cmd, d

client = await ve.connect("ws://127.0.0.1:12000/ws")
await client.fetch_asset("catalog", compress=True)
await client.subscribe("robot/mode", depth=0, immediate=True)

res = await cmd.run("robot.set_mode", {"mode": "auto"})
print(d("robot/mode").get(), a("catalog/arm6/dof").get())
await client.close()
```

---

## 2. `ve_client` — Multi-Transport RPC Client (`ve/py/ve_client`)

Stateless and persistent RPC clients for talking to C++ or Python VE services over **TCP JSON (`12200`, pure stdlib)**, **MessagePack Binary TCP (`11000`)**, or **HTTP (`12000`)** without maintaining a local reactive `Data` tree.

### Installation

```bash
pip install ./ve/py                    # TCP JSON (pure stdlib)
pip install "./ve/py[http]"            # Sync HTTP (requests)
pip install "./ve/py[async]"           # Async HTTP (httpx)
pip install "./ve/py[msgpack]"         # Binary TCP (msgpack)
pip install "./ve/py[all]"             # All transports
```

### Sync & Async Usage

```python
from ve_client import AsyncVeClient, VeClient

# Sync TCP JSON (default, port 12200 — supports subscribe)
client = VeClient("tcp://127.0.0.1:12200")
port = client.val("ve/server/node/http/runtime/port")
tree = client.get("ve/server")
client.val("test/value", 42)
unsub = client.subscribe("test/value", lambda path, data: print(path, data), depth=0)
unsub()
client.close()

# Sync MessagePack Binary TCP (port 11000 — lowest overhead, supports subscribe)
bin_client = VeClient("tcp://127.0.0.1:11000", transport="msgpack")

# Async HTTP (port 12000 — POST /ve + GET /d/*)
async with AsyncVeClient("http://127.0.0.1:12000") as aclient:
    await aclient.set("config", {"port": 8080})
    res = await aclient.command("search", {"pattern": "port", "top": 5})
```

### `VeClient` Protocol Mapping (Envelope v2.2)

| `VeClient` / `AsyncVeClient` Method           | Underlying Envelope v2.2 / HTTP Operation | Description                                         |
| --------------------------------------------- | ----------------------------------------- | --------------------------------------------------- |
| `get(path, depth=-1)`                         | `op: "pull"`                              | Pull subtree dict (or leaf value)                   |
| `set(path, tree)`                             | `op: "push"`                              | Merge subtree at `path`                             |
| `val(path)` / `val(path, value)`              | `op: "get"` / `op: "set"`                 | Read or write a single node value                   |
| `list(path)`                                  | `op: "children"`                          | List direct child entries (`[{key}, ...]`)          |
| `tree(path)`                                  | `GET /d/<path>` (HTTP) / `op: "pull"`     | Read subtree as dict                                |
| `rm(path)`                                    | `op: "erase"`                             | Remove node at `path`                               |
| `reorder(path, *, order=..., from_index=..., to_index=...)` | `op: "reorder"`             | Reorder direct children in-place                    |
| `trigger(path)`                               | `op: "trigger"`                           | Emit `DATA_CHANGED` on `path`                       |
| `command(name, args)`                         | `cmd: name, params: args`                 | Run a registered command                            |
| `cmds()` / `describe(name)`                   | `op: "commands"` / `op: "describe"`       | List commands or fetch instruction schema           |
| `op(name, **params)`                          | `op: name, params: {...}`                 | Generic Envelope v2.2 `op` passthrough              |
| `batch(items)`                                | `batch: [...]`                            | Execute flat batch of `op` / `cmd` items            |
| `subscribe(path, cb, depth, once, immediate)` | `op: "subscribe"` (TCP JSON & MsgPack)    | Exact-path `data.changed` push subscription         |
| `unsubscribe(path)`                           | `op: "unsubscribe"`                       | Remove subscriptions for `path`                     |

---

## Examples

Runnable Python server and client examples live in [`../../example/py/`](../../example/py/):

- `ve_proof_server.py` — 5,500+ node `ve` server with `Asset` shard and async commands
- `simple_test.py` — Basic `VeClient` connectivity check
- `test_client.py` — Full walkthrough across TCP JSON, HTTP, and MessagePack
- `fastapi_example.py` — FastAPI service using `AsyncVeClient`
- `benchmark.py` — Transport latency and throughput benchmark
