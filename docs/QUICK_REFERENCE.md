# VersatileEngine Quick Reference

Quick reference for common operations and recent features.

## Var Quick Operations

```cpp
// Construction
Var v1(42);                           // int
Var v2("hello");                      // string
Var v3(std::vector<int>{1, 2, 3});    // auto-converts to LIST
Var v4(std::map<std::string, int>{{"a", 1}});  // auto-converts to DICT

// Type checking
if (v.isInt()) { ... }
if (v.isList()) { ... }

// Extraction (type-safe, returns default on mismatch)
int i = v.toInt(0);           // default: -1
std::string s = v.toString(); // default: ""
const Var::ListV& list = v.toList();
const Var::DictV& dict = v.toDict();

// In-place conversion (chainable)
v.fromString("hello");        // Convert to STRING
v.fromList({1, 2, 3});        // Convert to LIST
v.fromDict({{"a", 1}});       // Convert to DICT

// Generic conversion
int value = v.as<int>();      // returns T{} on type mismatch (does not throw)
int safe  = v.to<int>(-1);    // returns the given default on mismatch
```

## Data Operations

### Naming convention (2×2 read/write × path/value)

Data path/value access follows a **two-axis symmetric naming table**. Names are deliberately short — they are typed hundreds of times per day, so two-letter `at` beats six-letter `ensure`.

|              | **Path** (returns `Data*`)              | **Value** (returns `Var`)             |
|--------------|------------------------------------------|----------------------------------------|
| **mutating** | `at(path)` — ensure-or-create the node   | `set(path, v)` — write value, auto-create missing path |
| **read-only**| `find(path)` — `nullptr` if absent       | `get(path)` — empty `Var` if absent     |

Mental model:
- **Writing is creative**: `at` and `set` bring the path into existence if it doesn't yet exist — you said you want to write there, so VE makes the room.
- **Reading is observational**: `find` and `get` never mutate the tree — a missing node has no value to observe, so they simply report "absent".
- `get` is functionally `find` + read-value; the short alias exists because reading values is the most frequent operation.

> Common mis-reads to recheck: `at` is **not** `std::vector::at` (no bounds-throw); `find` is **not** a search/scan (it's an exact path lookup). Both operate on slash-separated paths like `robot/state/power`.

### Writing values: prefer the short form

`Data::set` accepts a `Var` via implicit construction. Var ctors are non-explicit and cover every common literal, so **write the literal directly** — let the compiler pick the right ctor.

```cpp
node->set(0);                  // INT   (Var(int) → int64 internally)
node->set(1.5);                // DOUBLE
node->set(true);               // BOOL
node->set("hello");            // STRING via Var(const char*)
node->set(std::string{"x"});   // STRING via Var(const std::string&)
node->set(Var::ListV{1,2,3});  // LIST — container types need the explicit tag
node->set(myMap);              // DICT — std::map / Dict pickup by Var template ctor
```

Wrap in `Var(...)` explicitly only when:
- **Disambiguating a raw data pointer** — `Var(static_cast<void*>(p))` is required by design (`var.h:64-67` SFINAE-deletes other raw pointers to prevent accidental pointer→bool).
- **Forcing a numeric type narrower than the literal** — e.g. you have an `int` but want it stored as DOUBLE: `node->set(Var(static_cast<double>(n)))`.
- **Custom user types** — `Var::custom(std::move(myObject))` for opaque payloads.

Patterns like `set(ve::Var(static_cast<int64_t>(0)))` are historical residue from an earlier API surface and add no safety today — the short form is equivalent at the byte level.

### Common patterns

```cpp
// Global root accessor (shortcut for the process-wide tree root)
auto* node = ve::d("robot/state/power");
node->set(1);                              // value write + path ensure in one call

// Read-side
Data* found = root->find("config");        // nullptr if missing — pair with explicit null-check
Var value   = root->get("config/level");   // empty Var if missing — safe to chain .toInt(default)

// Write-side
Data* slot  = root->at("config/db/host");  // creates "config", "db", "host" as needed, returns leaf
slot->set(std::string{"localhost"});

// Child / structural & navigation
Data* child   = parent->append("name");    // append a named child (append("name", 2) appends 1+2=3)
bool moved    = parent->reorder(0, 2);     // reorder direct children in-place (single DATA_REORDERED)
bool changed  = node->update(Var(43));     // write-if-different, suppresses no-op signals
Data* up1     = node->parent();            // 1-based: parent(1) = parent, parent(0) = self
Data* sibCfg  = node->cd("../config");     // cd supports leading '/', '.', '..'; at/find are subpath-only
target->copy(source);                      // deep-merge subtree
target->clear();                           // drop all children, keep node itself
```

### Read-Only `Asset` Operations (Unified `VEBN` `.bin`)

```cpp
#include <ve/core/asset.h>

// Build or open a flat VEBN binary shard (raw or GZIP-compressed)
auto pack = ve::Asset::fromData(ve::d("catalog"), /*with_checksum=*/true);
pack.save("catalog.bin", /*compress=*/true);

ve::asset::mount("catalog", ve::Asset::open("catalog.bin"));
int dof = ve::a("catalog/arm6/dof")->getInt();
```

### Cross-Language Parity (`ve/py` & `ve/js`)

```python
# Python (ve/py)
import ve
from ve import Asset, a, asset, batch, cmd, d, schema

with batch():
    d("robot/state/power").set(1)
    d("robot/joints").from_native([{"pos": 0.1}, {"pos": 0.2}])

asset.mount("catalog", Asset.from_bytes(open("catalog.bin", "rb").read()))
raw_xml = schema.from_data("xml", d("robot"))

@cmd.reg("robot.set_mode", desc="Switch mode")
def set_mode(mode: str) -> dict:
    d("robot/mode").set(mode)
    return {"mode": mode}

app = ve.create_app()  # serves /ws, /d, /a, /cmd, /data, /asset, /command, /ve, /health
```

```ts
// TypeScript / JavaScript (ve/js + ve/react)
import ve, { a, cmd, d } from "ve";
import { useAsset, useChildren, useData } from "ve/react";

const client = await ve.connect("ws://127.0.0.1:12000/ws"); // NodeClient (Data + Asset + Command)
await client.fetchAsset("catalog");
await client.subscribe("robot/mode", { depth: 0, immediate: true });
await cmd.run("robot.set_mode", { mode: "auto" });
```

### Data as transient aggregator → schema serialization

When building a structured blob to serialize (YAML / JSON / Bin / Markdown), prefer **a temporary unowned `Data`** as the aggregator and serialize it via the schema layer. The schema system is Data-centric — every format implements `Format::fromData(const Data*)`.

```cpp
Data payload("payload");
payload.set("kp", Var::ListV{1.0, 2.0, 3.0});
payload.set("mode", std::string{"position"});
payload.at("limits")->set("max", 10.0);

// Pick a format tag — JsonS / BinS / XmlS / VarS / MdS / YamlS (yaml lives in ve::ros)
std::string yaml = schema::fromData<schema::YamlS>(&payload);
std::string json = schema::fromData<schema::JsonS>(&payload);

// Convenience wrappers also exist where they read more naturally:
std::string yaml2 = ve::ros::yaml::encode(&payload);  // same path, shorter name
```

A temporary `Data` with **no parent and no subscribers** carries near-zero reactive overhead (mutex uncontended, signals fire into the void) — use it freely as a build-up container. Reserve `Var::DictV` / `Var::ListV` direct manipulation for the boundary case where you already hold a `Var` and just need a one-line serialization.

## File I/O Commands

### save - Export node to file

```bash
# Terminal
save                                        # <current node name>.json
save ~/config.json                          # Save current node
save config.json /config                    # Save an explicit subtree
save snapshot.bin /data                     # Raw binary from extension
schema var /config                          # Print Var format (JSON-stringified)

# HTTP
curl -X POST http://localhost:12000/ve \
  -H "Content-Type: application/json" \
  -d '{"cmd":"save","id":1,"params":{"format":"json","path":"/config","file":"config.json"}}'

# WebSocket (JavaScript ve NodeClient)
await cmd.run("save", {
    format: "json",
    path: "/config",
    file: "config.json"
});
```

### load - Import node from file

```bash
# Terminal
load                                        # <current node name>.json
load ~/config.json                          # Load into current node
load config.json /config                    # Load into an explicit subtree
load snapshot.bin /data                     # Raw binary from extension
schema json /config -i '{"key":"value"}'    # Inline data

# HTTP
curl -X POST http://localhost:12000/ve \
  -H "Content-Type: application/json" \
  -d '{"cmd":"load","id":1,"params":{"format":"json","path":"/config","file":"config.json"}}'

# WebSocket (JavaScript ve NodeClient)
await cmd.run("load", {
    format: "json",
    path: "/config",
    file: "config.json"
});
```

**Syntax**: Both commands use `[file] [path] [format]` and accept `--path`, `--file`, and `--format`, which can be mixed with positional arguments.

**Data paths**: Default to the session's current node or root; required without a session. Relative paths start at the current node; `/` starts at the session root (global root without a session). `load` creates missing target nodes.

**File paths**: Default to `<target node name>.<format>` (`root.<format>` for unnamed nodes). Relative paths use the server process working directory. `save` creates missing parent directories. `~/` expands to the server user's home directory (`HOME` on Linux, `USERPROFILE` on Windows).

**Formats**: Explicit format wins; otherwise a supplied file's extension selects the registered schema format (`json`, `xml`, `md`, `bin`, or custom); otherwise `json`. Both commands return `file`, `path`, `format`, and `size`.

### Markdown Format (md)

Markdown format provides AI-friendly document storage with hierarchical retrieval.

```bash
# Import documentation
load plan.md /docs/plan

# Export as Markdown
save plan.md /docs/plan

# Search by heading (default: contains match on node names)
search "Feature" /docs/plan

# Get specific section
curl -X POST http://localhost:12000/ve \
  -d '{"op":"export","id":1,"params":{"path":"docs/plan/Section/Subsection","depth":1}}'
```

**Mapping**:
- MD heading → Data (name=cleaned title, value=content after heading)
- Original title → `_title` child (only if name was cleaned)
- Heading level → `_level` child (only if level jumped)

**Example**:
```markdown
# Database
Config for database

## MySQL
Production settings

# Title1
### Title3
Deep content
```

Becomes:
```
/Database (value: "Config for database")
  /MySQL (value: "Production settings")
/Title1 (value: null)
  /Title3 (value: "Deep content")
    /_level: 3  # Jumped from 1 to 3
```

## Setup Configuration

Load one startup JSON file (default: `ve.json` in the working directory):

```bash
./ve ve.json
./ve -c ve.json
```

## Thread Pool and Logging Configuration

Use top-level settings, applied during `entry::setup()`:

```json
{
  "app": "myapp",
  "log": {
    "level": "info",
    "dir": "./log",
    "async": true,
    "queue_size": 8192,
    "worker_threads": 1,
    "overflow_policy": "block",
    "flush_interval_seconds": 3,
    "flush_level": "error",
    "console": { "enabled": true, "level": "warn" },
    "file": { "enabled": true }
  }
}
```

`ve.json` only needs settings you want to change. The repository's `ve_full.json`
is the complete built-in default reference; it is not loaded automatically.
Copy individual fields from it into your application config as needed.
Builds and installs do not deploy these JSON files; without `ve.json`, VE uses
the code defaults.

The default task pool uses CPU count × 2. Set the `VE_LOOP_POOL_THREADS`
compile-time macro through CMake to override it:

```bash
cmake -S . -B build -DVE_LOOP_POOL_THREADS=8
```

An explicit `AsioPoolLoop(name, count)` overrides automatic sizing; replace
`loop::pool()` with a user-owned loop through `loop::setPool()`.
Logging stays synchronous unless `async` is true. `block` preserves messages
and waits when full; `overrun_oldest` overwrites old queued messages. A single
logging worker preserves queue order. Each output inherits `level` unless it
specifies its own threshold. `flush_interval_seconds: 0` disables periodic
flushing. Replacing the configuration or normal process exit drains asynchronous
logs through the internal resource owner's destructor. `entry::deinit()` ends
modules and leaves logging available.
For C++ configuration, call `ve::log::configure(Data*)` with the same root
`app`/`log` structure before producers start. Each call applies a complete
snapshot; omitted settings use defaults. The Data need only live for the call.
See [CORE.md](CORE.md#thread-pool-and-logging) for all settings.

## Command System

### Registration

Register commands via `command::reg(key, callable, help)`. The callable is adapted to `Proc = std::function<Result(Data* ctx, Data* in, Data* out)>` automatically:

```cpp
// Full three-parameter form (ctx, in, out)
command::reg("demo.read", [](Data* ctx, Data* in, Data* out) -> Result {
    Data* target = root(ctx)->find(in->get("path").toString());
    if (!target) return Result::fail("not found");
    out->at("value")->set(target->get());
    return Result::ok();
}, "read a node value");

// Two-parameter form (in, out) — ctx ignored
command::reg("ros.topic.list", [](Data* in, Data* out) -> Result {
    auto filter = in->get("filter").toString();
    schema::VarS::toData(out->at("topics"), Var(ve::ros::listTopics(filter)));
    return Result::ok();
}, "list ROS topics");

// Single-parameter form (in only)
command::reg("robot.stop", [](Data* in) -> Result {
    auto group = in->get("group").toString();
    return stopGroup(group);
}, "stop robot group");

// Generic callable — args unpacked from in via schema layer
command::reg("math.add", [](int a, int b) { return a + b; }, "add two numbers");
```

### Dispatch

```cpp
// Create and run a single command
Command cmd = command::create("demo.read");
cmd.input<schema::JsonS>(R"({"path":"robot/state"})");  // populate in node
cmd.run();
Result r = cmd.result();          // check outcome
Data* out = cmd.outputData();     // read output

// Pipeline — chain multiple commands with shared context
Pipeline pipe;
Command* c1 = pipe.add(command::create("demo.read"));
c1->setContextDatas(pipe.contextData(), paramsNode, outputData);
pipe.sync();
```

### Introspection

```cpp
auto keys = command::factory().keys();        // all registered command names
auto help = command::factory().help("save");  // help text for a command
```

Command keys use `.` as the separator (`VE_FACTORY_KEY_SEP`) on every interface —
`command::create`, REPL dispatch, `GET /cmd/<name>`, `POST /command/<name>`, and `/ve` all resolve `ros.topic.info`
the same way. What `keys()`/`help` list is what you call.

### Rich instructions

The inline `help` string is fine for simple commands. For full docs — `usage`,
`category`, `input_schema` (required for CLI-token arg binding in the REPL),
`output_schema` — register the callable without a help string and load an embedded
JSON instead, the way VE core does (`ve/cpp/res/service/*.json`) and `ve/ros`
(`ros/res/service/ros.json`):

```cpp
// at module init: merge the instruction subtrees onto the factory nodes
schema::JsonS::toData(command::factory().node(), std::string(res::read("ve/service/ros.json")));
```

`input_schema` / `output_schema` may use local JSON Schema `$ref` of the form
`#/definitions/<name>`. Definitions live as siblings under the factory root
(e.g. `definitions/device_selector` next to `leo/...`). `command::bind`,
`command::usage`, terminal `help`, and `describe` resolve them against that
root so REPL token binding matches TCP/JSON clients. Only local `#/...` refs
are supported (no remote URI).

Terminal user commands accept either schema-driven CLI tokens or a complete
JSON body. When the text immediately after the resolved command starts with
`{` or `[`, the REPL imports that untouched remainder directly into the
Command input node. Quotes, whitespace, nested objects/arrays, and JSON escape
sequences are therefore preserved; do not wrap the body in shell quotes inside
the interactive REPL:

```text
robot.configure {"device":{"name":"axis A","path":"C:\\robot"},"steps":[{"op":"home"},{"op":"move","values":[1,2,3]}]}
```

Malformed JSON returns `error: invalid JSON` and the command is not invoked.
Ordinary token syntax remains unchanged:

```text
robot.configure --device axis-a --enabled
```

`describe <name>` then returns the command's `instruction` subtree over any interface.

### HTTP endpoints

- **`GET /d/<path>` / `GET /a/<path>` / `GET /cmd/<name>`** — read-only Data, Asset, and Command queries (never auto-create)
- **`PUT|POST|DELETE /data/<path>` / `GET|PUT|POST|DELETE /asset/<mount>` / `POST /command/<name>`** — Data writes, Asset shard I/O, and Command execution
- **`POST /ve`** — envelope protocol with `op`/`cmd`/`batch` dispatch through `Pipeline`

## Service Ports

| Service | Port | Protocol | Use Case |
|---------|------|----------|----------|
| Terminal REPL (AI/script) | 10100 | Text commands | **Default** for scripts and AI agents (bare output) |
| Terminal REPL (human) | 10000 | Text commands | Human interactive debugging (banner/title/color) |
| HTTP | 12000 | `/d` `/a` `/cmd` + `/data` `/asset` `/command` + `/ve` | Browser, curl |
| WebSocket | 12100 | JSON envelope | Real-time web apps |
| TCP | 12200 | JSON envelope + newline | Scripts, IoT |
| UDP | 12300 | JSON envelope datagram | Telemetry |
| Binary TCP | 11000 | MessagePack envelope | High-performance IPC |

## Module Registration

```cpp
class MyModule : public Module {
    void init() override {
        // Initialize resources
        // Register commands
    }

    void prepare() override {
        // Resolve cross-module deps
    }
    
    void ready() override {
        // Start services
    }
    
    void deinit() override {
        // Cleanup
    }
};

VE_REGISTER_MODULE(my.module, MyModule)
// or with priority:
VE_REGISTER_PRIORITY_MODULE(my.module, MyModule, 50, 1)
```

Module workspace: `my.module` → `/my/module` in node tree
