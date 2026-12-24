"""Pure Python VersatileEngine — Data / Asset / Command layering & cross-process sync."""

from .asset import Asset, AssetMountTable, a, asset
from .command import CommandRegistry, Result, cmd, command, version
from .data import (
    COPY_DEFAULT,
    COPY_INSERT,
    COPY_REMOVE,
    COPY_REPLACE,
    COPY_STRICT,
    COPY_UPDATE,
    DATA_ACTIVATED,
    DATA_ADDED,
    DATA_CHANGED,
    DATA_REMOVED,
    DATA_REORDERED,
    CopyFlag,
    Data,
    DataEvent,
    batch,
    d,
    data,
)
from .schema import SchemaFormat, SchemaRegistry, schema
from .transport import NodeClient, attach_to, connect, create_app, mount, serve, unmount


def get(path: str = "", default=None):
    return data.root().get(path, default=default)


def set(path: str, value):
    return data.root().set(path, value)


def mk(path: str) -> Data:
    return data.root().at(path)


def mk_path(path: str) -> Data:
    return data.root().at(path)


def rm(path: str) -> bool:
    return data.root().erase(path)


def ls(path: str = ""):
    node = d(path, False)
    return node.ls() if node is not None else []


def tree(path: str = "", depth: int = -1) -> str:
    node = d(path, False)
    return node.dump(depth) if node is not None else ""


async def run(key: str, params=None, **kwargs):
    return await cmd.run(key, params, **kwargs)


def search(
    pattern: str,
    *,
    root: str = "",
    mode: str = "contains",
    target: str = "key",
    case_sensitive: bool = False,
    top: int = 100,
):
    start = d(root, False) if root else data.root()
    return (
        start.search(
            pattern,
            mode=mode,
            target=target,
            case_sensitive=case_sensitive,
            top=top,
        )
        if start is not None
        else []
    )


__all__ = [
    "d",
    "a",
    "get",
    "set",
    "mk",
    "mk_path",
    "rm",
    "ls",
    "tree",
    "run",
    "search",
    "data",
    "asset",
    "cmd",
    "command",
    "version",
    "schema",
    "SchemaFormat",
    "SchemaRegistry",
    "Data",
    "DataEvent",
    "Asset",
    "AssetMountTable",
    "CommandRegistry",
    "NodeClient",
    "Result",
    "CopyFlag",
    "COPY_INSERT",
    "COPY_REMOVE",
    "COPY_UPDATE",
    "COPY_REPLACE",
    "COPY_DEFAULT",
    "COPY_STRICT",
    "DATA_CHANGED",
    "DATA_ADDED",
    "DATA_REMOVED",
    "DATA_REORDERED",
    "DATA_ACTIVATED",
    "batch",
    "serve",
    "create_app",
    "attach_to",
    "connect",
    "mount",
    "unmount",
]
