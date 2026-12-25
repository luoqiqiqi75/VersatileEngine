# VersatileEngine Core Guide

## Scope

The C++ core layer lives in `ve/cpp/`, with aligned native counterparts in `ve/py/` (Python) and `ve/js/` (TypeScript/JavaScript).
It is the portable, framework-independent part of the project.

The core is responsible for:

- data representation
- reactive state trees
- signal delivery
- commands and pipelines
- module lifecycle
- process entry and loop integration

The core is not responsible for Qt widget logic, DDS transport details, or web UI behavior.

## Main Public Types

### `ve::Var`

`ve::Var` is the runtime value container used by nodes, signals, commands, and services.

Primary categories:

- none
- bool
- int (int64)
- double
- string
- binary (Bytes)
- list (Vector<Var>)
- dictionary (Dict<Var>)
- pointer
- callable (std::function<Var(const Var&)>)
- custom (std::any)

Use `Var` at boundaries.
Use native domain types inside your own code, then convert at the edge.

#### Construction & Conversion

**Direct construction**:
```cpp
Var v1(42);                    // int
Var v2(3.14);                  // double
Var v3("hello");               // string
Var v4(Var::ListV{1, 2, 3});   // list
Var v5(Var::DictV{{"a", 1}});  // dict
```

**From containers** (automatic conversion):
```cpp
std::vector<int> vec = {1, 2, 3};
Var v = vec;  // Converts to LIST

std::map<std::string, int> map = {{"a", 1}};
Var v = map;  // Converts to DICT
```

**Quick conversion methods**:
```cpp
// Extract values (type-safe, returns default on mismatch)
int i = v.toInt(0);           // default: -1
double d = v.toDouble(0.0);   // default: 0.0
std::string s = v.toString(); // default: ""
const Var::ListV& list = v.toList();
const Var::DictV& dict = v.toDict();

// In-place conversion (chainable)
v.fromString("hello");        // Convert to STRING
v.fromList({1, 2, 3});        // Convert to LIST
v.fromDict({{"a", 1}});       // Convert to DICT

// Generic conversion (uses Convert<T>)
int value = v.as<int>();      // returns T{} on type mismatch (does not throw)
int safe  = v.to<int>(-1);    // returns the given default on mismatch
```

**Type checking**:
```cpp
if (v.isInt()) { ... }
if (v.isList()) { ... }
if (v.isDict()) { ... }
```

**Custom types**:
```cpp
struct MyData { int x; };
Var v = Var::custom(MyData{42});
if (auto* p = v.customPtr<MyData>()) {
    // Use p->x
}
```

**Callable**:

`Var` can hold a function (`CALLABLE`, stored as `std::function<Var(const Var&)>`).
`Var::callable` adapts any compatible callable; `invoke` calls it.

```cpp
Var fn = Var::callable([](int a, int b) { return a + b; });  // args unpacked from input
Var sum = fn.invoke(2, 3);   // -> Var(5); multiple args are packed as a List
if (fn.isCallable()) { ... }
```

Callables back the command registry and internal name-based dispatch — store a
`Var::callable` handler on a `Data` and resolve it via `find(key)`.

### `ve::Object`

`ve::Object` is the signal-capable base class.
Use it when you need:

- thread-safe signal connections
- lightweight lifecycle ownership
- observer registration
- timers

Use `Object` for runtime actors.
Use `Data` for shared state.

A timer is just a signal the object emits on a schedule. `startTimer()` returns
the signal id; the tick carries a 1-based counter.

```cpp
auto tick = startTimer(100);                        // ms, repeating
connect(tick, this, [](int64_t n) { /* ... */ });
killTimer(tick);
```

The schedule lives on a `ve::Loop` (by default the loop running the call, else
`loop::main()`), so ticks arrive on that loop's thread. Timers die with the
object; `Loop::addTimer()` is the raw primitive underneath and is not meant for
application code.

### `ve::Data`

`ve::Data` is the central runtime data structure.

Key capabilities:

- ordered children
- named and anonymous child access
- value storage
- subtree bubbling
- path lookup
- subtree synchronization with `copy()`

Typical use:

```cpp
auto* power = ve::d("robot/state/power");
power->set(1);

auto* state = ve::d("robot/state");
state->watch(true);
```

Useful operations:

- `find(path)` for read-only subpath lookup (`nullptr` if absent; `..` is treated as a literal child name)
- `at(path)` for create-on-demand subpath lookup
- `cd(path)` for filesystem-style navigation supporting leading `/`, `.`, and `..`
- `parent(level)` for 1-based ancestor navigation (`parent()` / `parent(1)` = immediate parent, `parent(0)` = self)
- `append(name, overlap)` / `insert(children, index)` for single or batch child creation
- `count(name)` / `children(name)` for child lookup (`""` returns all children in C++; in JS/Python omit arguments for all children, while `""` filters anonymous children)
- `watchAll(on, depth)` for opt-in subtree `DATA_ACTIVATED` bubbling
- `copy(other, flags, depth)` for subtree synchronization (`COPY_DEFAULT`, `COPY_STRICT`, `COPY_UPDATE`)
- `clear(auto_delete)` for structural reset

### `ve::Node<DerivedT>` and `ve::Asset`

Both mutable `ve::Data` and immutable `ve::Asset` inherit `ve::Node<DerivedT>` (zero-byte EBO) and share identical key/path addressing (`name`, `name#N`, `#N`), ordered iteration, `find`/`at`/`cd`, `ls`/`keys`, and `parent(level)`.

`ve::Asset` is a read-only, zero-reactive-overhead tree shard designed for static catalogs, knowledge bases, and large reference datasets:

- Every `Asset` is a fixed 40-byte record stored inside a contiguous `VEBN` binary slab (OS `mmap` or aligned RAM buffer) with zero per-node heap allocations, mutexes, or signal slots.
- `Asset::Pack` is a deterministic move-only RAII owner (`Asset::open(filepath)`, `Asset::fromBytes(...)`, `Asset::fromData(root, with_checksum, auto_ignore)`), supporting raw or GZIP-compressed `.bin` output (`pack.toBytes(compress)` / `pack.save(path, compress)`).
- Mount shards into the global mount table with `ve::asset::mount("catalog", std::move(pack))` and query them from anywhere via `ve::a("catalog/arm6/dof")` (longest-prefix mount resolution).
- Convert back into a mutable tree when needed via `data->fromAsset(asset_ptr)`.

### `ve::Command`, `ve::Pipeline`

The command system is the runtime execution layer.

- `Command` is a named callable registered in a `Factory`, created via `command::create(key)` and executed via `cmd.run()`. Its `Proc` signature is `Result(Data* ctx, Data* in, Data* out)`.
- `Pipeline` chains one or more `Command` instances into an execution graph with shared context, input, and output nodes. Used by the envelope protocol (`/ve`, WebSocket, BinTCP) for batch and multi-step dispatch.

Registration uses `command::reg(key, callable, help)`, where callable can be any of:
- `Result(Data* ctx, Data* in, Data* out)` — full three-parameter form
- `Result(Data* in, Data* out)` — input/output only (ctx ignored)
- `Result(Data* in)` — input only
- `Result()` — no parameters
- Any generic callable — arguments are unpacked from `in` via the schema layer

The terminal, binary IPC service, and other runtime tools should rely on this layer instead of duplicating business logic.

### `ve::schema`

The schema layer is the format-facing import and export surface for node trees.

Use:

- `schema::fromData<schema::JsonS>(node)`
- `schema::fromData<schema::JsonS>(node, schema::JsonS::ExportOptions{...})`
- `schema::toData<schema::JsonS>(node, text)`
- `schema::toData<schema::JsonS>(node, text, copy_flags)`
- `schema::schemaFromData("xml", node, opts)` for runtime format selection

`opts` is a Data whose children name `ExportOptions` fields (e.g. `depth`,
`indent`); `XxxS::ExportOptions::fromData(opts)` converts it, null = defaults.
`depth`: `0` = own value, `N` = N child levels, negative = unlimited. JsonS
emits the boundary node's own value (`null` if none), like tree export; XmlS
keeps attributes and drops child elements;
MdS drops deeper headings. `dump` reads `depth` and is export only.

Important behavior:

- no-flags import keeps the direct fast path
- flags-based import performs merge-style synchronization through `Data::copy()`
- export options are per format (nested in each `SchemaTraits` specialization);
  `auto_ignore` (JsonS/BinS/VarS) hides `_`-prefixed internal children and
  defaults to true — pass `auto_ignore = false` to export the full tree
- fidelity differs per format: `bin` (`VEBN`, shared byte-for-byte between `schema::BinS` and `ve::Asset` across C++, Python, and JS, with auto-detected GZIP compression and optional FNV-1a checksum) preserves the entire tree losslessly; `dump` shows every key (`name#N`, `#N`) for debugging and is export only; JSON keeps only the first of same-name siblings; XML drops binary values
- `copy_flags` are `Data::CopyFlag` bits: `COPY_INSERT`, `COPY_REMOVE`,
  `COPY_UPDATE`, `COPY_REPLACE`, plus the presets `COPY_DEFAULT`
  (insert + replace) and `COPY_STRICT` (default + remove)

JSON doubles use the shortest decimal representation that recovers the original
double by default (for example, `0.1` instead of `0.10000000000000001`). Real
arithmetic residuals and small nonzero values remain unchanged. NaN and infinity
export as `null`.

`JsonS::ExportOptions` provides optional, lossy numeric formatting:

- `decimal_places = -1`: any negative value keeps shortest roundtrip output;
  a nonnegative value rounds to that many fractional decimal places using fixed
  notation, with trailing fractional zeros removed. Values above 324 are clamped
  to 324. Rounding follows `std::to_chars` (nearest, ties to even). Values with
  `abs(value) >= 1e15` keep shortest roundtrip output so large magnitudes do
  not expand into hundreds of fixed digits (`1e300` stays `1e+300`).
- `zero_epsilon = 0.0`: disabled by default. A finite positive value exports
  doubles with `abs(value) <= zero_epsilon` as `0`, before decimal rounding.
  Negative and nonfinite thresholds are ignored.

```cpp
auto options = schema::JsonS::compact();
options.decimal_places = 2;
options.zero_epsilon = 1e-12;
auto json = schema::fromData<schema::JsonS>(node, options);
```

These options apply throughout the exported tree, including values inside Var
lists and dictionaries. They leave integers and stored node values unchanged.
Rounded negative zero exports as `0`.

### `ve::Module`

`ve::Module` is the lifecycle unit for application features.

Use modules for:

- subsystem startup and shutdown
- config loading from known subtrees
- service registration
- publication of runtime state

Modules should be small, explicit, and tree-oriented.

### `ve::entry`

`ve::entry` is the process bootstrap API.

It is responsible for:

- loading the startup config into the node tree
- loading plugins
- creating and ordering modules
- starting the main loop
- shutting down in reverse order

Minimal form:

```cpp
#include <ve/entry.h>

int main(int argc, char* argv[]) {
    return ve::entry::exec(argc, argv);
}
```

Or step by step, when the application needs to act between phases:

```cpp
if (!ve::entry::setup(argc, argv)) return 2;   // config file + CLI
// ... read /ve/entry, write nodes this app owns ...
ve::entry::init();                             // plugins + modules + READY
int code = ve::entry::run();
ve::entry::deinit();
```

For an `AsioLoop`, `start()` and `exec()` are two mutually exclusive ways to
drive the same loop. `start()` creates a background worker and returns;
`exec()` dispatches on and blocks its calling thread. The default headless
`loop::main()` uses the internal `AsioMainLoop` implementation and is driven by
`entry::run()` through `exec()`, so idle time blocks in Asio's native event
wait and main-loop handlers retain main-thread affinity.
For `AsioMainLoop` and `QtMainLoop`, `quit()` returns from native `exec()` while preserving
dispatch for shutdown. The caller then invokes `deinit()` on the same thread,
outside the native event loop. Services wait for accepted async commands while
processing remaining main-loop work. Modules deinitialize, then destruct, in
reverse order; the restored core main loop stops last. Each loop provider
restores the previous main pointer and deletes its own resources. Built-in core
loops are deleted by `CoreLoops` at static destruction.

For independent loops, `quit()` ends dispatch. A worker created by `start()` is
joined and reaped by `stop()` before it is started or used through `exec()` again.

#### Startup config file

`setup()` loads **one** file, `ve.json` in the working directory by default.
Override it with `-c <path>` or a bare `*.json` positional. A missing file is
not an error: every setting has a built-in default. The file name carries no
meaning — `leo.json` and `ve.json` behave identically.

```json
{
  "app":       "leo",
  "log":       { "level": "info", "dir": "", "async": false },
  "version":   2,
  "blacklist": [ "ve.service.x" ],
  "plugins":   [ { "path": "veqt.dll", "enabled": true, "min_api": 0 } ],

  "modules": {
    "ve":  { "server": { "node": { "http": { "config": { "port": 12000 } } } } },
    "leo": { "robot":  { "controller": { "backend": "external" } } }
  }
}
```

The reserved top-level keys are the only ones VE interprets:

| Key | Meaning |
| --- | --- |
| `app` | Log app name |
| `log` | Levels, sinks, directory, asynchronous queue and flush settings; applied during `setup()` |
| `version` | Minimum VE version this config needs; `setup()` fails if it exceeds `VE_ENTRY_VERSION` |
| `blacklist` | Module keys to skip. `"a.b"` also skips `a.b.*` |
| `plugins` | Loaded in order at the top of `init()` |
| `modules` | Per-module config, keyed by node path |

Everything a module reads lives under `modules`, keyed by node path:
`modules/ve/server` is copied to `/ve/server`. Module keys use `.`
(`ve.server`), node paths use `/` (`ve/server`); they name the same thing.
Subtrees matching no loaded module are dropped. Because module config is nested
under `modules`, a module can be named anything without colliding with a
reserved key.

#### Thread pool and logging

Keep only the settings you want to change in `ve.json`. The repository's
[ve_full.json](../ve/cpp/program/ve_full.json) lists the built-in defaults for log,
core, client and server settings, including connection timeouts, port retry
limits and terminal options. It is a reference file and is never merged into
the startup configuration automatically. Missing settings use code defaults;
copy individual settings from the reference when you need an override.
Building and installing VE does not copy either JSON file next to the
executable. With no `ve.json`, startup uses only code defaults.
For example, disabling an HTTP listener only needs `"http": {"enable": false}`;
there is no need to repeat that listener's port, root or retry defaults.
Empty mount/plugin lists are defaults; see the browser configuration and
service documentation for concrete static mount and plugin examples.

The task pool is configured at compile time. Without a macro, `loop::pool()`
and `AsioPoolLoop` with an omitted/zero thread count use twice
`std::thread::hardware_concurrency()` (2 workers if the CPU count is unknown).
Define the positive integer macro `VE_LOOP_POOL_THREADS` when compiling
libve to override that count. CMake can set it directly:

```bash
cmake -S . -B build -DVE_LOOP_POOL_THREADS=8
# Return to automatic sizing:
cmake -S . -B build -DVE_LOOP_POOL_THREADS=
```

This count is not a JSON setting. An explicit `AsioPoolLoop(name, count)` uses
that count, and user-owned pools continue to be supplied with `loop::setPool()`.
Logging has its own optional queue and worker count:

```json
{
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
    "file": { "enabled": true, "pattern": "%L[%Y/%m/%d %H:%M:%S.%e] %v" }
  }
}
```

| Log setting | Default | Behavior |
| --- | --- | --- |
| `level` | `info` | `debug`, `info`, `warn`/`warning`, `error`, `critical`/`sudo`, `off`/`ignore`; `d/i/w/e/s` also work |
| `dir` | `./log`, with a platform fallback | Applied before creating the log file |
| `async` | `false` | Move sink formatting and I/O to a dedicated bounded queue; message stream formatting stays on the caller |
| `queue_size` | `8192` | Positive number of queued messages |
| `worker_threads` | `1` | Logging workers (1..1000), independent of the task pool; more than one can reorder output |
| `overflow_policy` | `block` | Wait for queue space; `overrun_oldest` overwrites the oldest queued message and can lose logs |
| `flush_interval_seconds` | `3` | Periodic flushing; `0` disables it |
| `flush_level` | `error` | Flush on this severity or higher; `off` disables this trigger |
| `console.enabled`, `file.enabled` | `true` | Enable each output; disabled file output creates no log directory/file |
| `console.level` | `debug` | Console threshold; independent from file output |
| `file.level` | Inherit `level` (`info` by default) | File output threshold |
| `console.pattern`, `file.pattern` | Existing console/file formats | spdlog format patterns |

`entry::setup()` applies these settings through `log::configure(Data*)`.
This is the only logging configuration API; pass a root Data containing
`app` and `log`, as in the JSON above:

```cpp
ve::Data config;
config.set("log/async", true);
config.set("log/dir", "./log");
bool ok = ve::log::configure(&config);
```

Each call replaces the complete snapshot: missing fields return to the defaults
above, rather than retaining earlier settings. VE reads the Data during the call
and does not retain it. Failed configuration leaves the current loggers intact.
Settings use `Data::get()` and the standard `Var` conversions with defaults.
Invalid numeric ranges or named levels/policies make `configure()` and `setup()` return `false`
with an error on stderr; configuration validation does not throw.
Configure before log producers start or after they stop. VE adds no
configuration mutex or shared-pointer synchronization to each log message;
spdlog still synchronizes shared output sinks and its asynchronous queue.
Console and file output share one dispatch (one enqueue in async mode); each
sink applies its own level and pattern.
VE owns its loggers directly. Its header-only spdlog registry is separate from
application registries, so application-side `spdlog::get()` cannot retrieve
VE's loggers by name. Configure them through JSON or `log::configure()`.

The early stream filter uses spdlog's `should_log()` without a separate VE level
cache. Filtered messages skip stream insertion and string allocation. Expressions
passed to `operator<<` are still evaluated by C++. With asynchronous logging,
`log::flush()` queues a flush request. The internal resource owner's destructor
stops periodic flushing, drains the worker pool and flushes sinks when the
configuration is replaced or the process exits normally. `entry::deinit()`
stops modules and leaves logging available. To release log resources earlier,
apply a configuration with both outputs disabled after producers stop.
Abrupt termination can still lose buffered logs.

For a local file-only comparison, build and run `ve_log_bench`. It reports both
producer time and time through final draining, plus dropped message counts:

```bash
cmake --build build --target ve_log_bench
./build/bin/ve_log_bench
```

Local Release measurements (three runs, median producer time; 256-byte payload,
file output under the temporary directory, console and periodic/severity flush
disabled):

| Mode | 1 producer, 50,000 messages | 4 producers, 200,000 messages |
| --- | --- | --- |
| Filtered | 3.45 ms | 3.58 ms |
| Synchronous | 19.22 ms | 133.15 ms |
| Async `block` | 29.57 ms | 255.20 ms |
| Async `overrun_oldest` | 24.71 ms, 7,621 messages dropped | 81.53 ms, 139,957 messages dropped |

The fast local file sink is cheaper synchronously in this workload. Async
logging moves output I/O off the caller but adds queue and scheduling costs;
`block` can still stall the caller under sustained load. The faster producer
time with `overrun_oldest` under contention comes with substantial data loss.
Keep the synchronous default and enable async for workloads that benefit from
moving slow output I/O to the background; measure with their actual sinks.

#### CLI flags

Recognized only by `setup(int, char**)`. Each writes straight into the node
tree, so there is no second representation to keep in sync.

| Flag | Effect |
| --- | --- |
| `-c <path>` / `--config <path>` | Startup config file |
| `<path>.json` | Same, as a bare positional (first wins) |
| `<path>.dll` / `.so` / `.dylib` | Appended to `plugins` |
| `-v` / `--verbose` | `verbose = true` |
| `-t` / `--terminal` | `modules/ve/client/terminal/stdio/enabled` |
| `-r [host:port]` / `--remote` | `modules/ve/client/terminal/tcp/*` |

`-t` and `-r` are mutually exclusive. Precedence is built-in defaults, then the
config file, then the CLI.

The remote terminal TCP client reads `host`, `port`, `connect_timeout_ms`, and
`disconnect_timeout_ms` from `modules.ve.client.terminal.tcp.config`. Both
timeouts default to 2000 ms in code and are listed in `ve_full.json`;
non-positive values fall back to that default.

**Unrecognized flags are ignored, not rejected.** They stay in `/ve/entry/argv`
(also reachable via `entry::args()`) for the application to parse. An app with
its own switches reads them there and writes the nodes it owns before calling
`init()` — so adding a flag to VE can never break a downstream launcher, and an
app never has to pre-register anything with VE.

There is deliberately no generic "override any path" flag. Settings belong in
the config file, where they are reviewable and diffable.

#### `/ve/entry` is staging only

`setup()` builds `/ve/entry`; `init()` copies `modules/*` onto the real module
subtrees and then **erases `/ve/entry`** once `READY` is reached. Anything you
need from it must be read before `READY`, or through `entry::verbose()` /
`entry::args()`.

## Core Usage Patterns

### Publish state

Use stable subtrees instead of loose globals.

```cpp
ve::d("sensor/state/online")->set(true);
ve::d("sensor/value/temperature")->set(23.5);
```

### Observe state

Use node signals when the tree itself is the contract.

```cpp
auto* sensor = ve::d("sensor");
sensor->watch(true);
sensor->connect<ve::Data::DATA_ACTIVATED>(sensor, [](int64_t signal, void* source) {
    (void)signal;
    (void)source;
});
```

### Synchronize subtrees

Use `copy()` when one tree should drive another.

```cpp
ve::Data snapshot;
snapshot.copy(ve::d("robot"), ve::Data::COPY_STRICT);
```

Use `COPY_STRICT` when the destination should mirror the source.
Use `COPY_DEFAULT` when the destination may carry local extra state.
Drop `COPY_REPLACE` to only fill in destination values that are still null.

## Concurrency

What may be called from several threads without your own locking:

- **`Data` value** — `get()` / `set()` / `update()` on the same node are safe.
  Scalar reads (bool, int, double, pointer) are lock-free; other types are
  copied under a short per-value spin lock. `update()` compares and replaces
  atomically: concurrent `update()`s with the same value change it once and
  fire `DATA_CHANGED` once.
- **`Data` children** — child queries and structural edits on one node
  (`child`, `count`, `children`, `insert`, `take`, `clear`, ...) serialize on
  `mutex()`. Returned `Data*` are not kept alive: don't remove a node another
  thread still uses.
- **Signals** — `connect` / `disconnect` / `trigger` are thread-safe. Slots run
  on the triggering thread, or on the `Loop` given to `connect()`.
  `DATA_CHANGED` fires on the thread that called `set()` / `update()`.
  `silent()` / `watch()` may also be toggled from any thread; an emission
  already in flight may still deliver once.
- **`Var` copies** — copies of one `Var` can be read and destroyed on different
  threads (string and binary share immutable storage). Mutating one `Var`
  object from several threads still needs external synchronization; a node's
  value is the exception above.
- **`Pipeline`** — `async()`, `sync()`, `cancel()` may come from any thread.
  `add()` / `addProc()` only work while idle. `sync()` returns after the run
  finished and cleaned up; after `cancel()` it still waits for the in-flight
  step.

## Service Defaults

The default VE runtime services are designed around the core tree:

- Terminal: inspect and mutate nodes interactively
- HTTP: scriptable access to node state
- WebSocket: live subscriptions for tools and UIs
- Binary TCP: efficient machine-facing IPC

Those services should remain thin layers over `Data`, `Var`, and `Command`.

## Core Boundaries

When writing core code:

- prefer clear semantics over adapter convenience
- avoid product-specific naming
- avoid transitional compatibility comments in stable headers
- add tests for behavior changes
- document new public behavior in `README.md`, `DESIGN.md`, and this guide when needed

## Related Documents

- [QUICK_REFERENCE.md](QUICK_REFERENCE.md)
- [DESIGN.md](DESIGN.md)
- [SERVICE.md](SERVICE.md)
- [CODING_STYLE.md](CODING_STYLE.md)
- [HISTORY.md](HISTORY.md)
