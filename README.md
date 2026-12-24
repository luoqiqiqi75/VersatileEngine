# VersatileEngine

```
 /\   /\ ___
 \ \ / /| __|
  \ v / | __|
   \_/  |___|  VersatileEngine (aka VeryEasy)
```

**A unified reactive Node (`Data` + `Asset`) and `Command` glue layer across C++, Python, and JavaScript**

[![License: LGPL v3](https://img.shields.io/badge/License-LGPLv3-blue.svg)](https://www.gnu.org/licenses/lgpl-3.0)
[![C++17](https://img.shields.io/badge/C%2B%2B-17-blue.svg)](https://isocpp.org/std/the-standard)
[![Python 3.10+](https://img.shields.io/badge/Python-3.10%2B-blue.svg)](https://www.python.org/)
[![TypeScript](https://img.shields.io/badge/TypeScript-5.x-blue.svg)](https://www.typescriptlang.org/)
[![CMake](https://img.shields.io/badge/CMake-3.15%2B-blue.svg)](https://cmake.org/)

---

VersatileEngine (**VE**, aka **VeryEasy**) provides native **C++17 (`ve/cpp`)**, **Python (`ve/py`)**, and **TypeScript/JavaScript (`ve/js`)** runtimes built around one idea:
**every process — backend C++, backend Python, or frontend JS — exposes a single observable node tree (`Data` + `Asset`) and a uniform `Command` layer instead of scattered ad-hoc stores, DTOs, and glue code**.

VE is not meant to replace Qt, ROS, DDS, web stacks, or your application framework.
It is meant to connect them through one inspectable model.

The nickname **VeryEasy** reflects the design philosophy: **99% configuration through JSON → Data tree, minimal C++ code**.
Modules focus on business logic, not configuration plumbing. `ve.exe + config.json` gets you running without writing a single line of C++.

Detailed design lineage is in [docs/HISTORY.md](docs/HISTORY.md).

## Why VE

- **Unified Data / Asset / Command layering**:
  - `Data` (`ve::d` / `d()`): mutable, ordered, reactive state tree with fine-grained signals and optional subtree bubbling (`watchAll(on, depth)`).
  - `Asset` (`ve::a` / `a()`): immutable, zero-reactive-overhead read-only tree shards backed by the unified cross-language `VEBN` `.bin` format (direct mmap in C++, optional GZIP compression and FNV-1a checksum).
  - `Command` (`ve::command` / `cmd`): introspectable command CRUD, dispatch, batching, and async execution.
- **Tri-language native parity**: pure C++17 (`ve/cpp`), pure Python (`ve/py`, zero C++ bind required), and pure TypeScript/JS (`ve/js` + `ve/react`) share identical tree semantics (`name#N`, `#N`, value + children coexistence, 2×2 `at`/`find`/`set`/`get`, `cd`) and interoperate seamlessly over Envelope v2.1 and `Node*Server` / `NodeClient`.
- **Glue layer, not forced rewrite**: adapters translate Qt, ROS/DDS, FastAPI, or React into the node tree instead of imposing a monolithic business framework.
- **Runtime-first debugging**: production processes can be inspected live with terminal REPL commands, `/d` `/a` `/cmd` HTTP routes, or WebSocket subscriptions without custom debug endpoints.

## Architecture

```
+-----------------------------------------------------------------------+
|  Adapters & Frontends                        qt/  ros/  FastAPI React |
|  Qt & QML | DDS & ROS | FastAPI | Browser & ve/react                  |
+-----------------------------------------------------------------------+
|  Node Service & Client Layer          Node*Server  <->  NodeClient    |
|  HTTP (/d /a /cmd /data /asset /command /ve) | WS | TCP | UDP | Bin   |
+-----------------------------------------------------------------------+
|  Core Runtimes                        ve/cpp/   ve/py/   ve/js/       |
|  Node (Data + Asset) | Command | Schema (json / bin / xml / md)       |
+-----------------------------------------------------------------------+
```

## Distinctive Ideas

### Data Tree as Bus

All durable runtime state lives in a hierarchical tree. A node has:

- a name
- a value (`ve::Var`)
- ordered children
- change, add, remove, reorder, and bubble signals

Modules do not need direct references to each other when they can agree on paths such as `ve/robot/state/power` or `browser/session/current`.

### Glue Layer Instead of Framework Rewrite

VE works best when each technology keeps doing what it is good at:

- **Core C++** owns domain logic and deterministic runtime behavior.
- **Qt and QML** own native desktop or embedded UI concerns.
- **ROS and DDS** own robotics transport and distributed topics.
- **Web clients** consume the same state through HTTP or WebSocket.

The VE layer exists to map those worlds into one shared tree and one consistent set of commands.

### One Runtime, Many Surfaces

The same process can expose:

- direct in-process C++ access through `ve::d()`
- terminal REPL on TCP port `10100` (bare output, default for scripts & AI agents)
- terminal REPL on TCP port `10000` (banner/title/color, human-only)
- HTTP node inspection on port `12000`
- WebSocket subscriptions on port `12100`
- binary IPC on port `11000`

That is the practical payoff of the architecture: the tree is not only a model, it is the runtime control surface.

### Minimal Application Shape

The smallest VE application is a normal `main()` plus configuration:

```cpp
#include <ve/entry.h>

int main(int argc, char* argv[]) {
    return ve::entry::exec(argc, argv);
}
```

`ve::entry` loads configuration into the node tree, loads plugins, creates modules, enters the main loop, and shuts everything down in reverse order.
Shutdown runs on the entry caller's thread after native loop execution returns.
The loop remains available for command cleanup until modules have been destroyed.

## Getting Started

### Prerequisites

- **Compiler**: C++17 capable (MSVC 2019+, GCC 7+, Clang 5+)
- **CMake**: 3.15 or later
- **Qt** (optional): 5.12+ or 6.x (only needed for `qt/` modules)
- **FastDDS** (optional): fastrtps + fastcdr (only needed for `ros/` DDS adapter)

> All other C++ dependencies (asio2, asio, spdlog, fmt, cereal, simdjson, pugixml, msgpack-c) are bundled in `ve/cpp/deps/` and require no separate installation.

### Building

```bash
# Configure (out-of-source builds enforced)
cmake -B build -DCMAKE_BUILD_TYPE=Release

# Build all
cmake --build build --config Release

# Build & run core tests only (no Qt / DDS required)
cmake -B build_test -DVE_BUILD_TEST=ON -DVE_BUILD_QT=OFF -DVE_BUILD_DDS=OFF
cmake --build build_test --target ve_test --config Debug
./build_test/bin/Debug/ve_test     # Windows
./build_test/ve_test               # Linux
```

### CMake Options

| Option | Default | Description |
|--------|---------|-------------|
| `VE_BUILD_TEST` | ON | Build `ve/cpp/test/` -> `ve_test` executable (pure C++, no deps beyond libve) |
| `VE_BUILD_EXAMPLE` | ON | Build example module DLLs (ve_example, etc.) |
| `VE_BUILD_QT` | ON | Build `qt/` -> `libveqt` (needs Qt5/Qt6) |
| `VE_BUILD_DDS` | ON | Build `ros/` -> `libvedds` (needs FastDDS) |
| `VE_INSTALL` | OFF | Install VE library, headers and CMake config |
| `VE_SANITIZE_THREAD` | OFF | Build libve and tests with ThreadSanitizer (GCC/Clang only); skips `test_data_bench.cpp`. If TSan aborts with "unexpected memory mapping", run under `setarch $(uname -m) -R` |

Local per-developer overrides go in `cmake/_local.cmake` (gitignored):

```cmake
set(VE_BUILD_TEST ON CACHE BOOL "" FORCE)
set(VE_BUILD_QT   OFF CACHE BOOL "" FORCE)
```

### Integration

**As a subdirectory** (default: no install; parent builds and links VE in-tree):

```cmake
add_subdirectory(path/to/VersatileEngine)
target_link_libraries(your_target PRIVATE ve)  # and optionally vedds if VE_BUILD_DDS=ON
```

**Install and use via find_package** (set `VE_INSTALL=ON` when building VE as top-level):

```bash
cd VersatileEngine && mkdir build && cd build
cmake .. -DCMAKE_INSTALL_PREFIX=/usr/local -DVE_INSTALL=ON
cmake --build . && cmake --install .
```

Then in another project:

```cmake
find_package(VersatileEngine REQUIRED)
target_link_libraries(myapp PRIVATE VersatileEngine::ve)
```

**`VE_INSTALL`** defaults to **OFF** (friendly to `add_subdirectory`). Set to ON when you want to install VE from a top-level build.

## Usage Examples

### Data Tree Operations Across C++, Python, and JavaScript

```cpp
// C++ (ve/cpp)
#include <ve/core/data.h>
#include <ve/core/asset.h>
#include <ve/core/command.h>

ve::d("robot/state/power")->set(1);
int power = ve::d("robot/state/power")->getInt();

ve::asset::mount("catalog", ve::Asset::open("catalog.bin"));
int dof = ve::a("catalog/arm6/dof")->getInt();

ve::command::reg("robot.home", []() {
    ve::d("robot/state/homed")->set(true);
    return ve::Result::ok();
}, "Home robot axes");
```

```python
# Python (ve/py)
import ve
from ve import Asset, a, asset, cmd, d

d("robot/state/power").set(1)
asset.mount("catalog", Asset.from_native({"arm6": {"dof": 6}}))

@cmd.reg("robot.home", desc="Home robot axes")
def home() -> dict:
    d("robot/state/homed").set(True)
    return {"homed": True}

# Expose NodeHttpServer + NodeWsServer (/ws, /d, /a, /cmd, /data, /asset, /command, /ve)
app = ve.create_app()
```

```ts
// TypeScript / JavaScript (ve/js + ve/react)
import ve, { a, cmd, d } from "ve";
import { useAsset, useData } from "ve/react";

const client = await ve.connect("ws://127.0.0.1:12000/ws");
await client.fetchAsset("catalog");
await client.subscribe("robot/state/power", { depth: 0, immediate: true });
await cmd.run("robot.home");

console.log(d("robot/state/power").get(), a("catalog/arm6/dof")?.get());
```

### Module Registration

```cpp
#include <ve/core/module.h>

class MyModule : public ve::Module
{
    void init() override {
        ve::d("/robot/state/power")->set(0);
    }

    void prepare() override {
        // resolve cross-module deps, connect peers
    }

    void ready() override {
        // all modules prepared, start working
    }

    void deinit() override {
        // cleanup
    }
};

VE_REGISTER_MODULE(my_module, MyModule)
```

### Application Entry Point

```cpp
#include <ve/entry.h>

int main(int argc, char* argv[]) {
    return ve::entry::exec(argc, argv);
}
```

Or step-by-step:

```cpp
#include <ve/entry.h>

int main(int argc, char* argv[]) {
    if (!ve::entry::setup("ve.json")) return 2;
    ve::entry::init();
    int code = ve::entry::run();    // blocks on event loop
    ve::entry::deinit();
    return code;
}
```

`setup()` loads a single startup config file — `ve.json` in the working
directory by default, overridable with `-c <path>`. It holds only what VE needs
to boot (`app`, `log`, `version`, `blacklist`, `plugins`) plus a `modules`
subtree that VE copies onto the node tree. See
[CORE.md](docs/CORE.md#veentry) for the format. Keep only needed overrides in
`ve.json`; [ve_full.json](ve/cpp/program/ve_full.json) lists the built-in defaults
for reference and is not loaded automatically. The default task pool uses CPU
count × 2; set the `VE_LOOP_POOL_THREADS` compile-time macro through CMake
with `-DVE_LOOP_POOL_THREADS=8` to override it. JSON files are repository
examples; building and installing VE does not copy them next to the executable.
A process without `ve.json` uses the code defaults.

### Terminal REPL

VE opens two TCP text REPLs on the same node tree:

- **Port 10100** — bare output (no banner, no title, no ANSI color). This is the default for any non-human consumer: scripts, CI checks, AI agents. Parse-friendly.
- **Port 10000** — banner + title + colored prompt, designed for a human at a terminal.

```bash
# scripts / AI agents — use 10100
nc localhost 10100

ve> ls /robot
state/
config/
value/

ve> get /robot/state/power
1

ve> set /robot/state/power 0
OK
```

Every server connection has its own execution loop (UDP uses one per peer).
Commands without a registered loop run serially there; commands with a registered
loop execute on that loop. For async submission, use
`async <command> [args]` (or `a <command> [args]`) in either TCP or stdio REPL, or top-level `"async":true` in a
native protocol request.
Connection cleanup waits for existing async requests to finish before stopping
the connection loop.

## Project Structure

```
VersatileEngine/
├── ve/
│   ├── cpp/                    Pure C++17 core (libve) + services + tests
│   │   ├── include/ve/         Public API headers
│   │   ├── src/                Core + service implementations
│   │   ├── deps/               Bundled C++ dependencies (asio2, simdjson, pugixml, etc.)
│   │   ├── test/               Unit & service tests
│   │   └── program/            ve.exe entry + modules
│   ├── js/                     JavaScript / TypeScript VE runtime & SDK
│   ├── py/                     Python VE runtime & client
│   └── spec/                   Cross-language conformance test vectors
├── benchmark/                  Cross-language comparison & benchmark suites
├── example/                    End-to-end showcase & client examples (nn_visualizer, py)
├── qt/                         Qt/QML adapter (libveqt, optional)
├── ros/                        DDS/ROS adapter (libvedds, optional)
├── cmake/                      Build utilities
└── docs/                       Documentation
```

See [docs/DESIGN.md](docs/DESIGN.md) for architecture and [docs/CORE.md](docs/CORE.md) for core runtime details.

## Performance

VE is designed for real-time systems with minimal overhead:

| Operation | Performance | Notes |
|-----------|-------------|-------|
| Data creation | ~50ns | Pool-allocated, inline storage |
| Value set + signal | ~200ns | Includes observer dispatch |
| Path lookup (`ve::d()`) | ~100ns/segment | Hash-based, cached |
| JSON export (10K nodes) | ~5ms | simdjson backend |
| Binary export (10K nodes) | ~2ms | Unified `VEBN` binary (`BinS` / `Asset`) |
| MD import (667 lines) | <10ms | Lightweight heading parser |
| WebSocket push latency | <1ms | Direct observer → socket |

Benchmarks run on Intel i7-12700K, Windows 11, MSVC 2022 Release build. See `ve/cpp/test/test_data_bench.cpp` for reproducible tests.

**Comparison with alternatives**:

| Feature | VE | Qt QObject | ROS2 Data | JSON-RPC |
|---------|----|-----------|-----------| ---------|
| Tree structure | ✅ Native | ❌ Manual | ❌ Manual | ❌ Manual |
| Change observation | ✅ Signals | ✅ Signals | ✅ Topics | ❌ Polling |
| Multi-protocol | ✅ 6 transports | ❌ D-Bus only | ✅ DDS | ✅ HTTP only |
| Zero-copy IPC | ✅ Binary TCP | ❌ | ✅ DDS | ❌ |
| AI-friendly docs | ✅ MD Schema | ❌ | ❌ | ❌ |
| Pure C++ core | ✅ | ❌ (moc) | ❌ (ROS deps) | ✅ |

## Core API Quick Reference

### Data Navigation

| Method | Description | Example |
|--------|-------------|---------|
| `ve::d("path")` | Global mutable `Data` lookup (`auto_create = true` by default) | `ve::d("robot/state/power")` |
| `ve::a("path")` | Global read-only `Asset` lookup across mounted `.bin` shards | `ve::a("catalog/arm6/dof")` |
| `data::root()` | Global `Data` root node | `ve::data::root()` |
| `find(path)` | Read-only subpath lookup (`nullptr` if absent) | `node->find("state/power")` |
| `at(path)` | Subpath lookup with auto-creation (`Data`) or read-only (`Asset`) | `node->at("state/power")` |
| `cd(path)` | Filesystem-style navigation supporting leading `/`, `.`, and `..` | `node->cd("../config")` |
| `child(name, overlap)` | Get named child by 0-based duplicate overlap index | `node->child("item", 1)` |
| `child(index)` | Get child by insertion order index | `node->child(0)` |
| `parent(level)` | Navigate up `level` ancestors (`1` = parent, `0` = self) | `node->parent(2)` |
| `sibling(offset)` | Navigate to neighbor node | `node->sibling(1)` |
| `reorder(...)` | Reorder direct children in-place (single `DATA_REORDERED` signal) | `node->reorder(0, 2)` / `node->reorder({"b", "a"})` |
| `copy(other, flags)` | Sync value and subtree from another node | `node->copy(src, Data::COPY_STRICT)` |
| `path()` | Full slash-separated key path from root | `node->path()` |

### Data Signals

| Signal | Description |
|--------|-------------|
| `DATA_CHANGED` | Data's own value changed |
| `DATA_ACTIVATED` | Any descendant changed (requires `watch(true)`) |
| `DATA_ADDED` | Direct child node added |
| `DATA_REMOVED` | Direct child node removed |
| `DATA_REORDERED` | Direct children order changed |

### Var Types

| Type | C++ | Size |
|------|-----|------|
| `NONE` | (empty) | 0 |
| `BOOL` | `bool` | inline |
| `INT` | `int64_t` (accepts `int`/`int64_t`) | inline |
| `DOUBLE` | `double` | inline |
| `STRING` | `std::string` | heap ptr |
| `BIN` | `std::vector<uint8_t>` | heap ptr |
| `LIST` | `std::vector<Var>` | heap ptr |
| `DICT` | `Dict<Var>` | heap ptr |
| `POINTER` | `void*` | inline |
| `CALLABLE` | `std::function<Var(const Var&)>` | heap ptr |
| `CUSTOM` | `CustomData*` | heap ptr |

### Service Endpoints

| Service | Port | Protocol | Description |
|---------|------|----------|-------------|
| Terminal (AI/script) | 10100 | TCP text | REPL, bare output. **Default for scripts and AI agents.** |
| Terminal (human) | 10000 | TCP text | REPL with banner/title/color. Human interactive only. |
| Binary TCP | 11000 | MessagePack | High-performance IPC |
| HTTP | 12000 | HTTP | `/d` `/a` `/cmd` + `/data` `/asset` `/command` + `/ve` |
| WebSocket | 12100 | WS JSON | Real-time Data change push |
| TCP | 12200 | JSON newline | Scripts, embedded tools |
| UDP | 12300 | JSON datagram | Fire-and-forget |
| Static | 12400 | HTTP | Frontend dist hosting |

### Serialization Formats

| Format | Command | Description |
|--------|---------|-------------|
| `json` | `schema json /path` | Schema-oriented JSON |
| `xml` | `schema xml /path` | pugixml-based XML |
| `md` | `schema md /path` | Markdown (headings → Data hierarchy) |
| `dump` | `schema dump /path` | Structural debug text (export only) |
| `bin` | `schema bin /path` | Unified `VEBN` binary (shared with `Asset`, optional GZIP & FNV-1a checksum) |
| `var` | `schema var /path` | Var tree as JSON |

`schema xml /path -d 1` limits export to direct children. Network `export`
accepts `format` plus that format's export options such as `depth`.
For bounded tree browsing, `meta` reads type and child count, `children` pages keys with `offset`, `limit`, `value`, `meta`;
see [Service Reference](docs/SERVICE.md) for request and reply fields.

Port rule: **first three digits** = service family (fixed); **last two** increment on bind failure. See [docs/SERVICE.md](docs/SERVICE.md) (*Port numbering*).

## Documentation

- [Quick Reference](docs/QUICK_REFERENCE.md)
- [Core API Guide](docs/CORE.md)
- [Design Guide](docs/DESIGN.md)
- [Service Reference](docs/SERVICE.md)
- [Coding Style](docs/CODING_STYLE.md)
- [History and Design Lineage](docs/HISTORY.md)
- [JavaScript / TypeScript Guide](ve/js/README.md)
- [Python Guide](ve/py/README.md)

## License

This project is licensed under the [GNU Lesser General Public License v3.0](LICENSE).

## Authors

See the [AUTHORS](AUTHORS) file.

- **Thilo** - Creator and primary maintainer
