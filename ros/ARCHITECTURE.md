# ve/ros Architecture

`ve/ros` is the official ROS-facing layer for VersatileEngine.

It is intentionally split into two concerns:

1. Core ROS integration
2. Project-specific protocol adapters

## Core ROS Integration

The core layer belongs in `ve/ros` and should stay stable across projects.

Responsibilities:

- backend registry and runtime selection
- ROS environment inspection and discovery helpers
- official `RosModule` commands such as `ros.info`, `ros.backend.*`, `ros.env`
- typed topic publish/subscribe support
- typed service support and `ve::command` exposure
- parser registry for common payload formats

This layer should eventually support multiple backends:

- `rclcpp` as the primary ROS2 backend
- native Fast DDS as a performance-oriented backend

## Project Adapters

Project-specific adapters should not live in the `ve/ros` core.

Examples:

- string payloads that contain JSON or YAML
- vendor-specific command naming
- legacy ROS topics and services with inconsistent schemas
- custom translation from ROS messages to a project's VE node model

These adapters should plug into `ve/ros` through parser registration and
backend-neutral command/topic/service interfaces.

## Current Incremental Refactor

This repository currently ships:

- backend-neutral public headers in `include/ve/ros/*.h`
- a payload parser registry in `ve/ros/parser.h`
- a runtime/backend registry in `ve/ros/backend.h` and `ve/ros/runtime.h`
- a primary `rclcpp` backend in `src/backend/rclcpp`
- a secondary Fast DDS backend in `src/backend/fastdds`
- a single official `RosModule` in `src/module/ros_module.cpp`

## Dynamic Typesupport Boundaries

Dynamic topics and dynamic services use different native object contracts:

- Topic publish/subscribe exchanges serialized messages. The bridge may create a
  C message with `rosidl_generator_c`, inspect it with
  `rosidl_typesupport_introspection_c`, and serialize it with the matching C
  typesupport before passing the serialized buffer to rclcpp.
- `rclcpp::GenericClient` exchanges deserialized C++ request and response
  objects. The service bridge must allocate from the C++ introspection
  `size_of_`, call its `init_function`, access fields through
  `rosidl_typesupport_introspection_cpp`, and call `fini_function` before
  releasing the object.

Never pass a C message object directly to `GenericClient`. Numeric-only
messages can appear layout-compatible, but fields such as `string`, sequences,
and nested messages require constructed C++ objects. Generic service calls are
therefore enabled only when rclcpp provides `GenericClient` (rclcpp 28+, ROS 2
Jazzy), while older dynamic topic support remains available independently.

Legacy `data.h`, `veRos`, `veFastDDS`, and public `ve/ros/dds/*` entry points
have been removed from the public surface.

## Command instructions

Command docs (`description`, `category`, `usage`, `input_schema`, `output_schema`)
live in `res/service/ros.json`, mirroring VE core's `ve/cpp/res/service/*.json`. The
file is embedded into `libveros` via `ve_embed_files()` and loaded at module
`init()` with `JsonS::toData(command::factory().data(), res::read("ve/service/ros.json"))`.

`registerCommands()` only binds callables — it carries no inline doc strings.
Each command's `instruction` subtree merges onto the same factory node that the
callable is registered on (keyed by the dotted name, e.g. `ros.topic.info` →
`ros/topic/info/instruction`). The `input_schema` is what lets CLI tokens bind to
the input node in the REPL and what `help`/`describe` render across every
interface. To change a command's docs or argument schema, edit the JSON — no
recompile of the registration logic is needed.

