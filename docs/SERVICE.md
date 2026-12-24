# VersatileEngine Service Reference

VE provides multiple network services for accessing shared `ve::Node` trees (`ve::Data` + `ve::Asset`) and `ve::Command`. Different transports expose different ergonomics, but the core semantics are unified.

## Port numbering

Default listen ports use **five-digit decimal** values. The **first three digits** identify the service (fixed), and the **last two digits** are retry suffixes when the base port is busy.

| First three digits | Typical range | Service |
|-------------------|---------------|---------|
| `100` | 10000–10099 | Terminal REPL (TCP) |
| `110` | 11000–11099 | Bin TCP |
| `120` | 12000–12099 | Node HTTP |
| `121` | 12100–12199 | Node WebSocket |
| `122` | 12200–12299 | Node TCP |
| `123` | 12300–12399 | Node UDP |
| `124` | 12400–12499 | Static file server |

Always read `runtime/port` from the node tree if the configured base port might have fallen back.

## Services Overview

| Service | Transport | Port | Protocol | Subscribe | Use Case |
|---------|-----------|------|----------|-----------|----------|
| NodeHttpServer | HTTP | 12000 | `/d` `/a` `/cmd` + `/data` `/asset` `/command` + `/ve` | No | Browser, curl, service integration |
| NodeWsServer | WebSocket | 12100 | JSON envelope | Yes | Real-time web apps |
| NodeTcpServer | TCP | 12200 | JSON envelope + newline | Yes | Scripts, embedded tools |
| NodeUdpServer | UDP | 12300 | JSON envelope datagram | No | Fire-and-forget |
| BinTcpServer | TCP | 11000 | MessagePack envelope frames | Yes | High-performance IPC |
| TerminalReplServer | TCP | 10000 | Text commands | No | Interactive debugging |
| StaticServer | HTTP | 12400 | Static files + proxy | No | Frontend dist hosting |

## Execution and async requests

Each connection has an independent `AsioLoop` thread. UDP uses one execution
loop per peer endpoint, including its idle-session lifetime. Static file reads
also execute on the connection loop. Static proxy requests stream asynchronously
on the transport workers. Shared asio2 threads handle network I/O and enqueue
other requests.

Commands without a registered loop execute serially on the connection loop.
Commands with a registered loop execute there; foreground requests wait on the
connection thread until completion, preserving request order. A separate
connection can continue responding while a foreground command is running.

Native JSON and binary envelopes accept top-level `"async":true`:

```json
{"cmd":"robot.move","id":7,"async":true,"params":{"target":42}}
```

Async requests queue each command on its registered loop or the connection loop.
Scheduling options are separate from command input. Commands sharing one loop
execute serially on that loop.

Disconnect and server shutdown stop accepting requests, then wait for existing
async execution chains and completion callbacks before stopping the connection
loop. This includes every step of an async batch. The wait runs on the cleanup
thread while the connection loop continues processing existing work.

WS, TCP, UDP and Bin TCP first return `{"id":7,"code":0,"accepted":true}`,
then send the completed reply with the same `id`. HTTP returns only the initial
acknowledgement with status 202. Transport async does not create a task store.
It is independent of a command returning `Result::accept`, whose existing
command-managed completion behavior is unchanged.

The TCP and stdio REPL use a separate `async` or `a` command prefix. The
remaining command name and arguments use the ordinary command parser:

```text
async robot.move --name abc --value 123
a robot.move --name abc --value 123
```

They return `accepted` and print the command result on completion. Flags after
the command name belong to command input.

Run the connection isolation and async regression checks with:

```bash
cmake --build build --target ve_service_test
./build/bin/ve_service_test
```

Run only the async connection shutdown regressions with
`./build/bin/ve_service_test --async-shutdown`.

---

## NodeHttpServer

Port `12000`. Routes follow a strict **short vs. long** symmetry across C++, Python, and JS (`:` is accepted as the duplicate-sibling key separator in URLs, e.g. `item:1` -> `item#1`):

- **Short routes (`GET` only, read-only, never auto-create, `404` if missing)**:
  - `GET /d`, `GET /d/<path>` — read `Data` subtree as compact JSON
  - `GET /a`, `GET /a/<path>` — list mounted `Asset` shards (`/a`) or read `Asset` subtree as JSON (`?format=bin` returns `VEBN` binary, optional `&compress=1`)
  - `GET /cmd`, `GET /cmd/<name>` — list commands (`/cmd`) or describe a single command (`/cmd/<name>`)
- **Long routes (`GET` + `POST` / `PUT` / `DELETE`)**:
  - `GET /data`, `GET /data/<path>` — read `Data` JSON
  - `PUT /data/<path>` — auto-create path and merge JSON (`COPY_DEFAULT`)
  - `POST /data/<path>` — auto-create path and overwrite strictly (`COPY_STRICT`)
  - `DELETE /data/<path>` — remove node (`403` on root, `404` if missing)
  - `GET /asset`, `GET /asset/<mount>` — list mounts (`/asset`) or download `.bin` (`VEBN`, `?format=json` returns JSON, `&compress=1` enables GZIP)
  - `PUT /asset/<mount>`, `POST /asset/<mount>` — upload `.bin` (raw/GZIP `VEBN`) or JSON and mount shard at `<mount>`
  - `DELETE /asset/<mount>` — unmount shard
  - `GET /command`, `GET /command/<name>` — list or describe commands
  - `POST /command/<name>` — execute command (`?async=1` returns HTTP `202` with `{"code":0,"accepted":true}`)
- **Envelope & health**:
  - `POST /ve` — unified Envelope v2.1 entry point
  - `GET /health` — minimal fields `{"status":"ok","uptime_s":42}` (extra fields tolerated)

### `GET /health`

```bash
curl http://localhost:12000/health
# {"status":"ok","uptime_s":42}
```

### Examples

```bash
# Short read-only queries (never create nodes)
curl http://localhost:12000/d/ve/server
curl http://localhost:12000/a/catalog/version
curl http://localhost:12000/cmd/search

# Data writes (/data creates paths as needed)
curl -X PUT http://localhost:12000/data/test/tree \
  -H "Content-Type: application/json" \
  -d '{"a":1,"b":2}'

curl -X POST http://localhost:12000/data/test/tree \
  -H "Content-Type: application/json" \
  -d '{"a":1}'

curl -X DELETE http://localhost:12000/data/test/tree

# Asset shard upload / binary download / unmount
curl -X PUT http://localhost:12000/asset/catalog \
  -H "Content-Type: application/json" \
  -d '{"version":"3.0.0"}'

curl "http://localhost:12000/asset/catalog?compress=1" -o catalog.bin
curl -X DELETE http://localhost:12000/asset/catalog

# Command execution (sync & async)
curl -X POST http://localhost:12000/command/search \
  -H "Content-Type: application/json" \
  -d '{"pattern":"port","top":5}'

curl -X POST "http://localhost:12000/command/save?async=1" \
  -H "Content-Type: application/json" \
  -d '{"file":"server.json","path":"/ve/server/node"}'
```

### `POST /ve`

`/ve` is the VE native protocol endpoint.

Envelope v2.1: requests use the top-level keys `op` (std operation), `cmd` (user
command), or `batch` (array), with all operation arguments nested under `params`.
`id` stays at the top level and is echoed back.

Request:

```json
{
  "op": "export",
  "id": 1,
  "params": { "path": "ve/server/node/http", "depth": 1 }
}
```

Response:

```json
{"id":1,"code":0,"data":{...}}                            // success (code >= 0)
{"id":1,"code":0}                                         // async accepted (Result::accept) -> HTTP 202
{"id":1,"code":-3,"message":"node not found: foo/bar"}    // failure (code < 0)
```

`code >= 0` is success, `code < 0` is failure (`-2` invalid, `-3` not found,
`-4` unsupported); `message` is present only on failure.

Common operations (all arguments go in `params`):

| Op | Key params | Description |
|----|------------|-------------|
| `get` | `path` | Read one node value |
| `set` | `path`, `value` | Set raw node value |
| `export` | `path`, `depth?`, `format?` | Export subtree or format text (`depth`: negative full, `0` value only, `N` levels) |
| `import` | `path`, `tree`, `flags?` | Import subtree (`flags` `9` merge / `11` replace) |
| `meta` | `path` | Data `type` and child `count`, no value |
| `children` | `path`, `offset?`, `limit?`, `value?`, `meta?` | Direct children keys in insertion order |
| `erase` | `path` | Remove node |
| `reorder` | `path?`, `from` + `to` or `order` | Reorder direct children in-place (single `DATA_REORDERED` signal) |
| `trigger` | `path` | Fire `DATA_CHANGED` without changing value |
| `commands` | none | List registered commands |
| `subscribe` | `path`, `depth?`, `once?`, `immediate?` | Stateful transports only |
| `unsubscribe` | `path` | Stateful transports only |

`import.flags` uses `Data::CopyFlag` bits: insert `1`, remove `2`, update `4`,
replace `8`. When present, it takes precedence over the legacy boolean options
`insert`, `replace`, `remove`, and `update`. Without `flags`, those options default
to `true`, `true`, `false`, and `false`, respectively (mask `9`). An explicit `0`
disables all four bits; update suppresses change signals for unchanged values.

User commands use the `cmd` field instead of an `op`; batch uses the top-level
`batch` array (each item is its own `op`/`cmd` request).

`get` reads the value, `meta` reads the structure (`type` = `Var::typeName`,
`count` = direct children) without transferring the value. `children` lists
direct children in insertion order; `offset` (default `0`, negative counts from
the end) and `limit` (default `-1` = all) select a range. Each entry is
`{key}` (`name`, `name#N` or `#N`); `value:true` adds `value` as `get` does,
`meta:true` adds `type` and `count` as `meta` does. An empty range replies
`children:null`. Read `meta` first for the child count, then page `children`.

```json
{"op":"meta","params":{"path":"items"}}
→ {"code":0,"data":{"type":"Null","count":1000}}

{"op":"children","params":{"path":"items","offset":0,"limit":32,"value":true,"meta":true}}
→ {"code":0,"data":{"children":[{"key":"item#0","value":1,"type":"Int","count":0}, ...]}}
```

`export` with `format` returns `data.format` and `data.text` from the schema
registry (`json`, `xml`, `md`, `dump`, plugin formats; not `bin`). `params` is
passed as the format's export options, so `depth`, `indent`, ... apply.
`depth` means the same in every format: nodes at the boundary keep their own
value and drop children (`json` included; `meta` tells whether more exists). `tree` and `json` keep only the first of same-name
siblings; read them with `children` (native keys) or `format:"dump"`.

```json
{"op":"export","params":{"path":"docs","format":"md","depth":2}}
```

Examples:

```bash
curl -X POST http://localhost:12000/ve \
  -H "Content-Type: application/json" \
  -d '{"op":"get","id":1,"params":{"path":"ve/server/node/http/runtime/port"}}'

curl -X POST http://localhost:12000/ve \
  -H "Content-Type: application/json" \
  -d '{"op":"set","id":2,"params":{"path":"test/value","value":42}}'

curl -X POST http://localhost:12000/ve \
  -H "Content-Type: application/json" \
  -d '{"op":"commands","id":3,"params":{}}'

curl -X POST http://localhost:12000/ve \
  -H "Content-Type: application/json" \
  -d '{"cmd":"save","id":4,"params":{"format":"json","path":"/config","file":"config.json"}}'

curl -X POST http://localhost:12000/ve \
  -H "Content-Type: application/json" \
  -d '{"batch":[{"op":"get","params":{"path":"one"}},{"op":"get","params":{"path":"two"}}],"id":5}'
```

---

## NodeWsServer

Port `12100`. WebSocket transport for the same VE envelope.

Requests:

```json
{"op":"export","id":1,"params":{"path":"ve/server","depth":-1}}
{"cmd":"save","id":2,"params":{"format":"json","path":"/config"}}
{"op":"subscribe","id":3,"params":{"path":"ve/server/node/http/runtime/port","depth":0}}
```

**Subscribe parameters:**
- `depth` (default `-1`): push depth on change — `-1` full subtree (Var dict), `0` value only, `N` recurse N levels
- `once` (default `false`): push once, then auto-unsubscribe
- `immediate` (default `false`): return the current state in the subscribe reply's `data` (same shape as `export`), instead of waiting for the first change

Subscriptions are exact-path: a descendant change does not fire a parent's
subscription. To notify on a subtree, `trigger` the parent after updating children.

Immediate replies:

```json
{"id":1,"code":0,"data":{...}}                            // export result
{"id":2,"code":0}                                         // async accepted (Result::accept), no further reply
{"id":3,"code":0}                                         // subscribe confirmed (data present only if immediate=true)
{"id":9,"code":-3,"message":"node not found: bad/path"}   // failure
```

Push events (no `id`; `data` carries value or subtree depending on `depth`):

```json
{"event":"data.changed","path":"ve/server/node/http/runtime/port","data":12000}
{"event":"data.changed","path":"ve/server","data":{"node":{"http":{"runtime":{"port":12000}}}}}
```

**Push event behavior:**
- `depth=0`: `{"event":"data.changed","path":"ve/server/node/http/runtime/port","data":12000}` (scalar value)
- `depth=-1` (default): `{"event":"data.changed","path":"ve/server","data":{"node":{"http":{"runtime":{"port":12000}}}}}` (subtree as Var dict)

---

## NodeTcpServer

Port `12200`. Same JSON envelope as WebSocket, but newline-delimited over TCP.

Example session:

```text
{"op":"get","id":1,"params":{"path":"ve/server"}}
{"id":1,"code":0,"data":{"value":null}}

{"op":"subscribe","id":2,"params":{"path":"ve/server/node/http/runtime/port","depth":0}}
{"id":2,"code":0}

{"event":"data.changed","path":"ve/server/node/http/runtime/port","data":12000}
```

---

## NodeUdpServer

Port `12300`. JSON envelope, one datagram per request. Each peer endpoint has
its own execution loop until its session expires.

- No subscribe support
- Top-level `"async":true` supports an acknowledgement and a completed reply
- Commands returning `Result::accept` provide no automatic completed reply

Example:

```bash
echo '{"op":"get","id":1,"params":{"path":"ve/server"}}' | nc -u localhost 12300
```

---

## BinTcpServer

Port `11000`. MessagePack frame transport with the same envelope semantics.

Frame:

```text
[flag:1][length:4 LE][payload]
```

Flags:

- `0x00` REQUEST
- `0x40` RESPONSE
- `0x80` NOTIFY
- `0xC0` ERROR

Payload is a MessagePack-encoded VE envelope dict.

Examples:

```text
REQUEST: {"op":"get","id":1,"params":{"path":"ve/server"}}
RESPONSE: {"id":1,"code":0,"data":{"value":null}}
NOTIFY: {"event":"data.changed","path":"ve/server/node/http/runtime/port","data":12000}
```

---

## TerminalReplServer

Port `10000`. Interactive text terminal for debugging.

```bash
nc localhost 10000
> ls /
> get /ve/server
> set /test 42
> help
```

---

## StaticServer

Port `12400`. Static file hosting with reverse proxy support. Disabled by default (`enable: false`).

### Configuration

```json
{
  "ve": {
    "server": {
      "static": {
        "enable": true,
        "config": {
          "port": 12400,
          "max_request_body_bytes": 67108864,
          "mounts": [
            {
              "prefix": "/",
              "root": "./dist",
              "default_file": "index.html",
              "spa_fallback": true,
              "proxy": [
                {
                  "prefix": "/api",
                  "target": "http://127.0.0.1:8080/v1",
                  "timeout_ms": 120000
                },
                {
                  "prefix": "/ws",
                  "target": "http://127.0.0.1:12100"
                }
              ]
            }
          ]
        }
      }
    }
  }
}
```

### Mount points

Mounts are matched by longest prefix first. `"/"` is the root fallback.

| Field | Default | Description |
|-------|---------|-------------|
| `prefix` | `"/"` | URL prefix to match |
| `root` | `""` | Local directory for static files; may be empty for a proxy-only mount |
| `default_file` | `"index.html"` | Default file when path is empty |
| `spa_fallback` | `false` | Serve `default_file` for unmatched paths (SPA routing) |

### Proxy rules

Each mount can have proxy rules. Proxy is checked before static files.

| Field | Description |
|-------|-------------|
| `prefix` | URL prefix relative to the mount (e.g. `"/api"`) |
| `target` | Upstream URL including base path (e.g. `"http://127.0.0.1:8080/v1"`) |
| `timeout_ms` | Total proxy deadline in milliseconds, including DNS, connect/TLS, upload and response. Default `30000`; minimum `1` |

Request path transformation:

```
Client: GET /{mountPrefix}/{proxyPrefix}/users?id=1
Upstream: GET {targetPath}/users?id=1 -> http://targetHost:targetPort{targetPath}/users?id=1
```

Headers are forwarded with hop-by-hop headers stripped. HTTPS proxy requires `ASIO2_ENABLE_SSL` at build time.

### Upload limits and streaming

`static.config.max_request_body_bytes` sets the maximum decoded request body size
in bytes, for both Content-Length and chunked requests. The default is `67108864`
(64 MiB); `0` allows only empty bodies. This limit also applies to non-proxy
requests on the static server. It does not change the Data HTTP server.

`StaticServer` takes a `const Data*` configuration node, like the other VE servers.
It reads `port`, `max_request_body_bytes`, `mounts` and each proxy's `timeout_ms`
from that node; these settings do not need separate C++ setters or overloads.

Proxy requests and responses use a reusable 64 KiB transfer buffer per exchange,
plus bounded HTTP parsing buffers. Forwarding starts after the request headers;
the full upload is never cached in memory. Content-Length, chunked uploads,
`Expect: 100-continue`, binary bodies and multipart boundaries are supported.
The upstream Host includes its port. Connection-nominated hop-by-hop headers
are removed; HTTP trailers and WebSocket upgrades are not forwarded.

An oversized request receives `413 Payload Too Large` and the connection closes.
Upstream connection/protocol failures return `502 Bad Gateway`. A proxy deadline
returns `504 Gateway Timeout` if response headers have not been sent; after that,
the connection closes. Each rule can increase `timeout_ms` for upgrade processing;
the transport idle timeout accommodates that deadline. Body limits and deadlines
are read at startup; changing them requires restarting the service.

For example, an upgrade route can use a 256 MiB body limit and five-minute deadline:

```json
{
  "enable": true,
  "config": {
    "port": 12400,
    "max_request_body_bytes": 268435456,
    "mounts": [{
      "prefix": "/",
      "root": "./dist",
      "proxy": [{
        "prefix": "/upgrade",
        "target": "http://127.0.0.1:8080/upgrade",
        "timeout_ms": 300000
      }]
    }]
  }
}
```

Place this object at `modules.ve.server.static` in the startup configuration.
Send the same upgrade package and headers to the Python endpoint and the proxy
URL, and compare the upstream's received byte count/checksum. Set the body limit
above the complete multipart request size when uploading with `curl -F`.

The socket regression suite is built with `VE_BUILD_TEST=ON`:

```bash
cmake --build <build-dir> --target ve_static_proxy_test ve_service_test
<build-dir>/bin/ve_static_proxy_test
<build-dir>/bin/ve_static_proxy_test --long-timeout
<build-dir>/bin/ve_service_test
```

The proxy suite compares direct and proxied 2 MiB binary uploads (Content-Length
and chunked), checks that upstream bytes arrive before upload completion, and
covers 413, configurable deadlines/504, keep-alive, large/chunked/EOF responses,
HEAD, static files, live target updates and shutdown during active transfers.
`--long-timeout` additionally verifies a 31-second upstream response with a
35-second configured deadline.

### Dynamic proxy target

Proxy targets support live updates via the node tree. When `ServerModule` starts the static server, it connects `DATA_CHANGED` signals on each proxy rule's `target` node. Changing the target value at runtime updates the cached proxy destination immediately, no restart needed.

```bash
# Terminal - switch API backend on the fly
set ve/server/static/config/mounts/#0/proxy/#0/target http://10.0.0.5:9090/v2

# HTTP
curl -X POST http://localhost:12000/ve \
  -H "Content-Type: application/json" \
  -d '{"op":"set","params":{"path":"ve/server/static/config/mounts/#0/proxy/#0/target","value":"http://10.0.0.5:9090/v2"}}'

# WebSocket
{"op":"set","id":1,"params":{"path":"ve/server/static/config/mounts/#0/proxy/#0/target","value":"http://10.0.0.5:9090/v2"}}
```

Setting target to an empty string disables the proxy rule (requests fall through to static file serving).

### Request handling order

1. Proxy (first matching rule wins)
2. Static file
3. SPA fallback (if enabled)
4. 404 Not Found

---

## Subscription System

NodeWsServer, NodeTcpServer, and BinTcpServer support subscriptions through `SubscribeService`.

Matching is exact-path — only the subscribed node's own `DATA_CHANGED` fires a
push; descendant changes do not bubble to a parent subscription. To notify on a
subtree, `trigger` the parent node after updating its children.

Push shape is controlled per-subscription by `depth` (`-1` full subtree, `0`
value only, `N` levels). `once` auto-unsubscribes after the first push;
`immediate` returns the current state in the subscribe reply.

Lifecycle:

- Disconnect removes all subscriptions for that session
- Deleted nodes automatically invalidate observer connections
- Subscriber count is shared across service instances for the same root tree

---

## Unified `NodeClient` (JavaScript & Python) and `VeClient`

Both `ve/js/ve` and `ve/py/ve` ship a unified **`NodeClient`** (`ve.connect(...)`) that speaks Envelope v2.1 over WebSocket and the `/d` `/a` `/cmd` `/data` `/asset` `/command` HTTP routes for `Data` + `Asset` + `Command`:

```ts
// JavaScript / TypeScript (ve/js/ve)
import ve, { a, cmd, d } from "ve";

const client = await ve.connect("ws://127.0.0.1:12100", {
  httpUrl: "http://127.0.0.1:12000", // auto-derived when HTTP and WS share a port
});
await client.fetchAsset("catalog");
await client.subscribe("ve/server/node/http/runtime/port", { depth: 0, immediate: true });
await cmd.run("save", { format: "json", path: "/config" });
```

```python
# Python async runtime NodeClient (ve/py/ve)
import ve
from ve import a, cmd, d

client = await ve.connect("ws://127.0.0.1:12100", http_url="http://127.0.0.1:12000")
await client.fetch_asset("catalog")
await client.subscribe("ve/server/node/http/runtime/port", depth=0, immediate=True)

# Or standalone sync/async transport client (ve/py/ve_client: TCP JSON, MsgPack, HTTP)
from ve_client import VeClient

tcp_client = VeClient("tcp://127.0.0.1:12200")
msgpack_client = VeClient("tcp://127.0.0.1:11000", transport="msgpack")
http_client = VeClient("http://127.0.0.1:12000", transport="http")
```

---

## Port Summary

| Port | Service | Protocol |
|------|---------|----------|
| 10000 | TerminalReplServer | Text REPL |
| 11000 | BinTcpServer | MessagePack envelope |
| 12000 | NodeHttpServer | `/d` `/a` `/cmd` + `/data` `/asset` `/command` + `/ve` |
| 12100 | NodeWsServer | WebSocket envelope |
| 12200 | NodeTcpServer | TCP JSON envelope |
| 12300 | NodeUdpServer | UDP JSON envelope |
| 12400 | StaticServer | Static files + reverse proxy |

---

## File I/O Commands

VE provides `save` and `load` commands for persisting Data trees to files. These commands support multiple formats and are accessible via all service endpoints.

### Supported Formats

| Format | Extension | Description | Use Case |
|--------|-----------|-------------|----------|
| `json` | `.json` | JSON tree export (schema-oriented, ignores repeated names) | Configuration, human-readable data |
| `xml` | `.xml` | XML tree export (attributes as `@key` children) | Legacy systems, XML-based protocols |
| `md` | `.md` | Markdown export (headings → Data hierarchy) | AI-friendly docs, RAG retrieval |
| `bin` | `.bin` | Unified `VEBN` binary (shared with `Asset`, preserves full tree, optional GZIP & FNV-1a checksum) | Read-only `Asset` shards, high-performance snapshots |
| `var` | `.json` | Var-based export (JSON-stringified Var tree) | Internal serialization |

### save / load Commands

`save` and `load` are file shortcuts for the serialization formats used by `schema`. Both use the same argument order and defaults, with the file first:

```text
save [file] [path] [format]
load [file] [path] [format]

save [--file <file>] [--path <path>] [--format <format>]
load [--file <file>] [--path <path>] [--format <format>]
```

| Argument | Meaning | Default |
|----------|---------|---------|
| `file` / `--file` | File to write or read | `<target node name>.<format>`; `root.<format>` for an unnamed node |
| `path` / `--path` | Data to export or import into | Session's current node, falling back to its root; required when no session is present |
| `format` / `--format` | Schema serialization format | Explicit format wins; otherwise the supplied file's extension; otherwise `json` |

Relative node paths start at the current node, and `/` starts at the session root. Without a session, explicit node paths start at the global root. `load` creates missing target nodes. `save` requires an existing source node and creates missing file parent directories. `load` requires an existing input file.

Relative file paths use the server process working directory. `~/` expands to the server user's home directory (`HOME` on Linux, `USERPROFILE` on Windows). Extensions are matched without case sensitivity. An unregistered format produces an error; it does not fall back to JSON. The default filename follows the format: `save --format bin` writes `<name>.bin`.

```text
# With current node /config:
save                                         # config.json, JSON
load                                         # config.json into current node
save ~/backups/config.xml                    # XML; creates ~/backups
load ~/backups/config.xml                     # XML into current node
save snapshot.bin /config                    # Raw binary from extension
load snapshot.bin /restored                   # Raw binary into /restored
save plan.md /docs/plan                       # Markdown from extension
load plan.md /docs/plan                       # Markdown from extension
save --path /config --file config.data --format json
load --path /config --file config.data --format json
```

Both commands return `file`, `path`, `format`, and `size` (bytes written/read). For example:

```json
{"file":"config.json","path":"config","format":"json","size":42}
```

```bash
# HTTP; file and format may also be omitted with the same defaults
curl -X POST http://localhost:12000/ve \
  -H "Content-Type: application/json" \
  -d '{"cmd":"save","params":{"path":"/config","file":"~/config.json"}}'

curl -X POST http://localhost:12000/ve \
  -H "Content-Type: application/json" \
  -d '{"cmd":"load","params":{"path":"/config","file":"~/config.json"}}'
```

Use `schema <format> [path] [-d depth]` to print serialized data, or
`schema <format> [path] -i <data>` for inline imports. `-d` sets the
format's `depth`; negative (default) exports the full tree.

### Markdown Schema (MdS)

Markdown format provides AI-friendly document storage with hierarchical retrieval.

**Mapping Rules**:
- MD heading → Data (name=cleaned title, value=content after heading)
- Original title → `_title` child (only if name was cleaned due to special chars)
- Heading level → `_level` child (only if level jumped, stores actual level)
- Special chars (`/`, `*`, `#`) → replaced with space in name

**Example**:

```markdown
# Database Configuration
Main database configuration

## MySQL
Production MySQL settings

# Title1
### Title3
Deep content
```

**Converts to Data tree**:
```
/Database Configuration (value: "Main database configuration")
  /MySQL (value: "Production MySQL settings")
/Title1 (value: null)
  /Title3 (value: "Deep content")
    /_level: 3  # Jumped from level 1 to 3
```

**RAG Use Cases**:

```bash
# 1. Import documentation
load http-service-enhancement.md /docs/http-plan

# 2. Search by heading
search "Feature" /docs/http-plan
# Returns: {"matches": ["docs/http-plan/.../Feature 1: 批量节点读取", ...], "count": N}
# Default mode is 'contains' (substring, case-insensitive) on node names.
# Options: --mode <contains|glob|exact>, --target <key|value>,
#          --case_sensitive, --top <N>.

# 3. Get specific section
curl -X POST http://localhost:12000/ve \
  -d '{"op":"export","id":1,"params":{"path":"docs/http-plan/.../Feature 1","depth":1}}'

# 4. List document structure
curl -X POST http://localhost:12000/ve \
  -d '{"op":"children","id":2,"params":{"path":"docs/http-plan/VE HTTP Service Enhancement Plan"}}'
```

**Benefits for AI**:
- Structured retrieval by heading hierarchy
- Incremental loading (no need to read entire doc)
- Cross-document search via `search` command
- Real-time updates via WebSocket subscriptions
