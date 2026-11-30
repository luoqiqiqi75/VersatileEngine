# VersatileEngine Service Reference

VE provides multiple network services for accessing the same shared `ve::Node` tree. Different transports expose different ergonomics, but the core semantics are unified.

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
| NodeHttpServer | HTTP | 12000 | `/at` + `/cmd` + `/ve` | No | Browser, curl, service integration |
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

Port `12000`. This server has **four** API surfaces:

- `GET /health`
- `GET/POST/PUT/DELETE /at/<path>`
- `POST /cmd/<name>`
- `POST /ve`

`/jsonrpc` is no longer supported. Use `POST /ve` with the native VE envelope.

### `GET /health`

```bash
curl http://localhost:12000/health
# {"status":"ok","uptime_s":42}
```

### `/at/<path>`

`/at` is the convenience layer for browser / curl users.

- `GET /at` or `GET /at/<path>` — export the root or a subtree as schema JSON
- `PUT /at/<path>` — merge raw schema JSON into an existing node (`COPY_DEFAULT`), preserving children absent from the body
- `POST /at/<path>` — strictly import raw schema JSON into an existing node (`COPY_STRICT`), removing children absent from the body
- `DELETE /at/<path>` — remove a node

Writes require an existing target node; a missing path returns HTTP 404. Successful
PUT, POST and DELETE requests return HTTP 200 with an empty body. PUT and POST
require valid JSON; an empty body returns HTTP 400.

`/at` does not read query parameters, including `auto_insert`, `auto_remove`,
`auto_update` and `trigger`. Use `POST /ve` with `op:"set"` to set only a node's
value, `op:"trigger"` to emit a signal, or `op:"import"` with `params.flags` to
control import behavior and create missing paths.

Examples:

```bash
curl http://localhost:12000/at/ve/server

curl -X POST http://localhost:12000/ve \
  -H "Content-Type: application/json" \
  -d '{"op":"set","params":{"path":"test/tree","value":null}}'

# Merge: preserve any other children of test/tree.

curl -X PUT http://localhost:12000/at/test/tree \
  -H "Content-Type: application/json" \
  -d '{"a":1,"b":2}'

# Strict import: remove b and any other children absent from the body.
curl -X POST http://localhost:12000/at/test/tree \
  -H "Content-Type: application/json" \
  -d '{"a":1}'

curl -X POST http://localhost:12000/ve \
  -H "Content-Type: application/json" \
  -d '{"op":"trigger","params":{"path":"test/tree"}}'

curl -X DELETE http://localhost:12000/at/test/tree
```

### `POST /cmd/<name>`

Human-friendly command entry for browser/curl testing.

- request body may be JSON array / object / scalar
- `?async=1` submits a command asynchronously and returns HTTP
  202 with `{"code":0,"accepted":true}`; the HTTP response does not include
  the completed command result
- `?context=<path>` sets the command current node before argument parsing

Examples:

```bash
curl -X POST http://localhost:12000/cmd/search \
  -H "Content-Type: application/json" \
  -d '["port", "/", "--top", "5"]'

curl -X POST "http://localhost:12000/cmd/save?context=ve/server&async=1" \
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
| `meta` | `path` | Node `type` and child `count`, no value |
| `children` | `path`, `offset?`, `limit?`, `value?`, `meta?` | Direct children keys in insertion order |
| `erase` | `path` | Remove node |
| `trigger` | `path` | Fire `NODE_CHANGED` without changing value |
| `commands` | none | List registered commands |
| `subscribe` | `path`, `depth?`, `once?`, `immediate?` | Stateful transports only |
| `unsubscribe` | `path` | Stateful transports only |

`import.flags` uses `Node::CopyFlag` bits: insert `1`, remove `2`, update `4`,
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
{"event":"node.changed","path":"ve/server/node/http/runtime/port","data":12000}
{"event":"node.changed","path":"ve/server","data":{"node":{"http":{"runtime":{"port":12000}}}}}
```

**Push event behavior:**
- `depth=0`: `{"event":"node.changed","path":"ve/server/node/http/runtime/port","data":12000}` (scalar value)
- `depth=-1` (default): `{"event":"node.changed","path":"ve/server","data":{"node":{"http":{"runtime":{"port":12000}}}}}` (subtree as Var dict)

---

## NodeTcpServer

Port `12200`. Same JSON envelope as WebSocket, but newline-delimited over TCP.

Example session:

```text
{"op":"get","id":1,"params":{"path":"ve/server"}}
{"id":1,"code":0,"data":{"value":null}}

{"op":"subscribe","id":2,"params":{"path":"ve/server/node/http/runtime/port","depth":0}}
{"id":2,"code":0}

{"event":"node.changed","path":"ve/server/node/http/runtime/port","data":12000}
```

---

## NodeUdpServer

Port `12300`. JSON envelope, one datagram per request (64 KiB receive buffer).
Each peer endpoint has its own execution loop until its session expires.

- No subscribe support
- Config `reply` (default `true`): set `false` for strict one-way intake with no outbound packets (including errors and invalid JSON)
- Top-level `"reply":false` suppresses replies per request on WS, TCP, UDP, and Bin TCP
- Top-level `"async":true` supports an acknowledgement and a completed reply (unless replies are suppressed)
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
NOTIFY: {"event":"node.changed","path":"ve/server/node/http/runtime/port","data":12000}
```

### C++ client

Link `VersatileEngine::ve` and include `<ve/service/bin_service.h>`.
`ve::service::BinTcpClient` multiplexes requests over one connection. It has no
loop of its own; replies and notifications arrive on the socket thread.

The client forwards `get`, `set`, `export_`, `import_`, `meta`, `children`,
`erase`, `trigger`, `commands` and `describe` (wire names `export` and `import`
for the underscored ones). Supply individual fields, or the complete `params`
as a dictionary literal, a `ve::Var`, or a `const ve::Node*` whose subtree
supplies the data. `get("x")` and `get({{"path", "x"}})` send the same request.
`get({})` sends an empty dictionary. `command(name, params)` sends a top-level
`cmd` and accepts positional arguments as a `ve::Var::ListV` or a
`std::initializer_list<ve::Var>`. `batch(items)` sends a top-level `batch`, and
`run(request)` / `call(request, sink)` send a raw envelope synchronously or
asynchronously.

Replies carry `code`, `message` and `data`. A local failure (not connected,
timeout, disconnect) returns code `-1`. A request with `"async":true` completes
with its final reply, not the acknowledgement.

```cpp
ve::service::BinTcpClient client;
if (!client.connect("127.0.0.1", 11000)) return 1;

// Blocking (matches Command::run): waits without pumping loop::current().
auto reply = client.get("/ve/server/bin/tcp/runtime/port");
auto quick = client.run(3000).get("/ve/server/bin/tcp/runtime/port");

// Non-blocking (matches Command::call): fn is posted to the loop, or emits a signal on a receiver.
using Sink = ve::service::BinTcpClient::Sink;
client.call({&loop, [](const ve::Var& reply) { /* ... */ }}, 3000).command("search", &params);
client.call(Sink::emit<REPLIED>(&receiver)).get("/a");

// Notifications deliver the event data. Subscribing the path again replaces the sink.
client.subscribe("/a/b", Sink::emit<CHANGED>(&receiver), 0);
client.unsubscribe("/a/b");
```

A sink with a null loop runs on the socket thread, as does `Sink::emit`. A
blocking call (`run` or a shorthand operation) from the socket thread fails
immediately, and the client must not be destroyed there. Receivers must outlive
their requests and subscriptions. On disconnect, pending requests complete with
an error and subscriptions are dropped; a new connection starts a new server
session.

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
requests on the static server. It does not change the Node HTTP server.

`StaticServer` takes a `const Node*` configuration node, like the other VE servers.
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

Proxy targets support live updates via the node tree. When `ServerModule` starts the static server, it connects `NODE_CHANGED` signals on each proxy rule's `target` node. Changing the target value at runtime updates the cached proxy destination immediately, no restart needed.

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

Matching is exact-path — only the subscribed node's own `NODE_CHANGED` fires a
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

## Python Client

The Python client lives in `ve/py`.

```python
from ve_client import VeClient

client = VeClient("http://localhost:12000", transport="http")
client.get("ve/server/node/http/runtime/port")
client.tree("ve/server")

client = VeClient("tcp://localhost:12200")
client = VeClient("tcp://localhost:11000", transport="msgpack")
```

---

## Port Summary

| Port | Service | Protocol |
|------|---------|----------|
| 10000 | TerminalReplServer | Text REPL |
| 11000 | BinTcpServer | MessagePack envelope |
| 12000 | NodeHttpServer | `/at` + `/cmd` + `/ve` |
| 12100 | NodeWsServer | WebSocket envelope |
| 12200 | NodeTcpServer | TCP JSON envelope |
| 12300 | NodeUdpServer | UDP JSON envelope |
| 12400 | StaticServer | Static files + reverse proxy |

---

## File I/O Commands

VE provides `save` and `load` commands for persisting Node trees to files. These commands support multiple formats and are accessible via all service endpoints.

### Supported Formats

| Format | Extension | Description | Use Case |
|--------|-----------|-------------|----------|
| `json` | `.json` | JSON tree export (schema-oriented, ignores repeated names) | Configuration, human-readable data |
| `xml` | `.xml` | XML tree export (attributes as `@key` children) | Legacy systems, XML-based protocols |
| `md` | `.md` | Markdown export (headings → Node hierarchy) | AI-friendly docs, RAG retrieval |
| `bin` | `.bin` | Binary export (CBS-compatible, preserves full tree) | High-performance IPC, snapshots |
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
| `path` / `--path` | Node to export or import into | Session's current node, falling back to its root; required when no session is present |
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
- MD heading → Node (name=cleaned title, value=content after heading)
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

**Converts to Node tree**:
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
