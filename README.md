# VersatileEngine

```
 /\   /\ ___
 \ \ / /| __|
  \ v / | __|
   \_/  |___|  VersatileEngine (aka VeryEasy)
```

**A reactive data tree and glue layer for C++ systems**

[![License: LGPL v3](https://img.shields.io/badge/License-LGPLv3-blue.svg)](https://www.gnu.org/licenses/lgpl-3.0)
[![C++17](https://img.shields.io/badge/C%2B%2B-17-blue.svg)](https://isocpp.org/std/the-standard)
[![CMake](https://img.shields.io/badge/CMake-3.15%2B-blue.svg)](https://cmake.org/)

---

VersatileEngine (**VE**, aka **VeryEasy**) is a pure C++17 core plus a set of adapters and services built around one idea:
**the running system should expose a single observable node tree instead of a pile of private state and ad hoc glue code**.

VE is not meant to replace Qt, ROS, DDS, web stacks, or your application framework.
It is meant to connect them through one inspectable model.

The nickname **VeryEasy** reflects the design philosophy: **99% configuration through JSON → Data tree, minimal C++ code**.
Modules focus on business logic, not configuration plumbing. `ve.exe + config.json` gets you running without writing a single line of C++.

Detailed design lineage is in [docs/HISTORY.md](docs/HISTORY.md).

## Why VE

- **Data tree as system bus**: `ve::Data` is both state storage and observation surface.
- **Glue layer, not forced rewrite**: adapters translate existing systems into the node tree instead of imposing a new business framework.
- **Same model for local and remote access**: C++, Terminal, HTTP, WebSocket, binary IPC, and DDS all talk to the same tree.
- **Runtime-first debugging**: production processes can be inspected with terminal commands, HTTP, or WebSocket without custom debug tooling.

## Architecture

```
+-----------------------------------------------------------------+
|  Programs and Adapters                           qt/ ros/ rtt/  |
|  Qt and QML | DDS and ROS | RTT and xcore | JS and tools        |
+-----------------------------------------------------------------+
|  Service Layer                                   ve/service/    |
|  Terminal REPL | HTTP API | WebSocket push | TCP Binary IPC     |
+-----------------------------------------------------------------+
|  Core Layer                          ve/cpp/ (pure C++17)       |
|  Data | Var | Object | Command | Module | Entry | Loop          |
+-----------------------------------------------------------------+
```

## Distinctive Ideas

### Data Tree as Bus

All durable runtime state lives in a hierarchical tree. A node has:

- a name
- a value (`ve::Var`)
- ordered children
- change, add, remove, and bubble signals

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
cmake -B build_test -DVE_BUILD_TEST=ON -DVE_BUILD_QT=OFF -DVE_BUILD_DDS=OFF -DVE_BUILD_RTT=OFF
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
| `VE_BUILD_RTT` | ON | Build `rtt/` -> `libvertt` (pure C++) |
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

### Data Tree Operations (Pure C++)

```cpp
#include <ve/core/data.h>

// Access nodes by slash path (auto-created)
auto* power = ve::d("/robot/state/power");
power->set(1);                       // implicit Var construction — no ve::Var(...) needed

// Read value (get("path") returns a Var; getInt/getDouble/getString read typed)
int val = ve::d("/robot/state/power")->getInt();

// Listen for value changes
power->connect(ve::Data::DATA_CHANGED, myObj, [](const ve::Var& args) {
    // args is {new_value, old_value}
});

// Subtree watching (bubbling)
auto* state = ve::d("/robot/state");
state->watch(true);
state->connect(ve::Data::DATA_ACTIVATED, myObj, [](const ve::Var& args) {
    // triggered when any descendant changes
});

// Slash-path accessor (shorthand)
auto* speed = ve::d("robot/config/speed");
speed->set(1.5);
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
├── rtt/                        RTT adapter (libvertt, pure C++)
├── cmake/                      Build utilities
└── docs/                       Documentation
```

See [CLAUDE.md](CLAUDE.md) for detailed architecture and [docs/DESIGN.md](docs/DESIGN.md) for design philosophy.

## Performance

VE is designed for real-time systems with minimal overhead:

| Operation | Performance | Notes |
|-----------|-------------|-------|
| Data creation | ~50ns | Pool-allocated, inline storage |
| Value set + signal | ~200ns | Includes observer dispatch |
| Path lookup (`ve::d()`) | ~100ns/segment | Hash-based, cached |
| JSON export (10K nodes) | ~5ms | simdjson backend |
| Binary export (10K nodes) | ~2ms | Zero-copy MessagePack |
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
| `ve::d("path")` | Global slash-path accessor that creates missing nodes | `ve::d("robot/state/power")` |
| `data::root()` | Global root node | `ve::data::root()` |
| `find(path)` | Read-only path lookup | `node->find("state/power")` |
| `at(path)` | Path lookup with creation | `node->at("state/power")` |
| `child(name, overlap)` | Get named child by overlap index | `node->child("item", 1)` |
| `child(index)` | Get child by insertion order index | `node->child(0)` |
| `parent(level)` | Navigate up N levels | `node->parent(2)` |
| `sibling(offset)` | Navigate to neighbor node | `node->sibling(1)` |
| `copy(other)` | Sync value and subtree from another node | `node->copy(template_node)` |
| `path()` | Full path from root | `node->path()` |

### Data Signals

| Signal | Description |
|--------|-------------|
| `DATA_CHANGED` | Data's own value changed |
| `DATA_ACTIVATED` | Any descendant changed (requires `watch(true)`) |
| `DATA_ADDED` | Direct child node added |
| `DATA_REMOVED` | Direct child node removed |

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
| `bin` | `schema bin /path` | CBS-compatible binary |
| `var` | `schema var /path` | Var tree as JSON |

`schema xml /path -d 1` limits export to direct children. Network `export`
accepts `format` plus that format's export options such as `depth`.
For bounded tree browsing, `meta` reads type and child count, `children` pages keys with `offset`, `limit`, `value`, `meta`;
see [Service Reference](docs/SERVICE.md) for request and reply fields.

Port rule: **first three digits** = service family (fixed); **last two** increment on bind failure. See [docs/SERVICE.md](docs/SERVICE.md) (*Port numbering*).

## Documentation

- [Service Reference](docs/SERVICE.md)
- [Design Guide](docs/DESIGN.md)
- [Core API Guide](docs/CORE.md)
- [Coding Style](docs/CODING_STYLE.md)
- [History and Design Lineage](docs/HISTORY.md)
- [HTTP and curl Debugging](docs/local-http-curl-debug.md)
- [Cursor MCP Quick Start](docs/cursor-mcp-usage.md)

## License

This project is licensed under the [GNU Lesser General Public License v3.0](LICENSE).

## Authors

See the [AUTHORS](AUTHORS) file.

- **Thilo** - Creator and primary maintainer
