"""Pure Python VersatileEngine — Data / Asset / Command layering & cross-process sync."""

from .asset import Asset, AssetMountTable, a, asset
from .asset_codec import AssetCodec, DEFAULT_CODEC, VeabCodec
from .command import CommandRegistry, Result, cmd, command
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
    CopyFlag,
    Data,
    DataEvent,
    batch,
    d,
    data,
)
from .schema import BinFormat, JsonFormat, SchemaFormat, SchemaRegistry, schema
from .sync import SyncHub, default_hub
from .transport import WsLink, attach_to, connect, create_app, mount, serve, unmount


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
    "data",
    "asset",
    "cmd",
    "command",
    "schema",
    "SchemaFormat",
    "SchemaRegistry",
    "JsonFormat",
    "BinFormat",
    "Data",
    "DataEvent",
    "Asset",
    "AssetMountTable",
    "AssetCodec",
    "VeabCodec",
    "DEFAULT_CODEC",
    "CommandRegistry",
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
    "DATA_ACTIVATED",
    "batch",
    "SyncHub",
    "default_hub",
    "serve",
    "create_app",
    "attach_to",
    "WsLink",
    "connect",
    "mount",
    "unmount",
]
