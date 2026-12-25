"""Unified VersatileEngine client."""

from typing import Any, Callable, Dict, List, Optional
from .transports import (
    Transport, HttpRestTransport,
    TcpJsonTransport, MsgPackTransport, NotifyCallback, _UNSET
)


def parse_url(url: str) -> tuple:
    """Parse URL into (scheme, host, port)."""
    if "://" in url:
        scheme, rest = url.split("://", 1)
    else:
        scheme = "tcp"
        rest = url

    if ":" in rest:
        host, port_str = rest.rsplit(":", 1)
        try:
            port = int(port_str)
        except ValueError:
            host = rest
            port = None
    else:
        host = rest
        port = None

    return scheme, host, port


class VeClient:
    """VersatileEngine client supporting multiple transports.

    Usage:
        # TCP JSON (default, pure stdlib)
        client = VeClient()
        client = VeClient("tcp://localhost:12200")

        # HTTP native protocol (/ve + /d)
        client = VeClient("http://localhost:12000")

        # MessagePack (high-performance)
        client = VeClient("tcp://localhost:11000", transport="msgpack")

        # Operations (aligned with JS veservice.js)
        tree = client.get("/config")           # Get tree (depth=-1)
        value = client.val("/config/port")     # Get single value
        client.val("/test", 42)                # Set single value
        client.set("/config", {"port": 8080})  # Set tree structure
        client.trigger("/test")                # Trigger DATA_CHANGED
        client.list("/")                       # List children

        # Subscribe (TCP JSON and MsgPack only)
        unsub = client.subscribe("/test", lambda path, value: print(f"{path} = {value}"))
        unsub()  # unsubscribe

        # Command (named params match the command's input_schema)
        client.command("search", {"pattern": "config", "top": 5})
    """

    def __init__(self, url: str = "tcp://localhost:12200",
                 transport: str = None, timeout: int = 30):
        if transport is None:
            transport = self._detect_transport(url)

        self._transport = self._create_transport(transport, url, timeout)

    @staticmethod
    def _detect_transport(url: str) -> str:
        scheme, _, _ = parse_url(url)
        if scheme in ("http", "https"):
            return "http"
        return "tcp"

    @staticmethod
    def _create_transport(name: str, url: str, timeout: int) -> Transport:
        scheme, host, port = parse_url(url)

        if name == "tcp":
            port = port or 12200
            return TcpJsonTransport(host, port, timeout)
        elif name == "msgpack":
            port = port or 11000
            return MsgPackTransport(host, port, timeout)
        elif name == "http":
            base_url = url if "://" in url else f"http://{url}"
            return HttpRestTransport(base_url, timeout)
        elif name == "jsonrpc":
            raise ValueError('JSON-RPC is no longer supported; use transport="http" (POST /ve)')
        else:
            raise ValueError(f"Unknown transport: {name!r}")

    def get(self, path: str = "/", depth: int = -1) -> Any:
        """Get node tree or value (default depth=-1 returns full tree)."""
        return self._transport.get(path, depth)

    def set(self, path: str, tree: Any) -> bool:
        """Import a subtree at path (merge)."""
        return self._transport.set(path, tree)

    def val(self, path: str, value: Any = _UNSET) -> Any:
        """Get or set a single node value.

        val(path) -> returns current value
        val(path, value) -> sets value, returns success status
        """
        return self._transport.val(path, value)

    def trigger(self, path: str) -> bool:
        """Trigger DATA_CHANGED on node (re-fire signal without changing value)."""
        return self._transport.trigger(path)

    def rm(self, path: str) -> bool:
        """Remove node at path."""
        return self._transport.rm(path)

    def reorder(
        self,
        path: str,
        *,
        order: Optional[List[Any]] = None,
        from_index: Optional[int] = None,
        to_index: Optional[int] = None,
    ) -> Dict:
        """Reorder direct children at path via order=[...] or from_index/to_index."""
        params: Dict[str, Any] = {"path": path.lstrip("/")}
        if order is not None:
            params["order"] = list(order)
        elif from_index is not None and to_index is not None:
            params["from"] = from_index
            params["to"] = to_index
        else:
            raise ValueError("specify either order=[...] or both from_index and to_index")
        return self._transport.op("reorder", **params)

    def list(self, path: str = "/") -> List[Dict]:
        """List children at path."""
        return self._transport.list(path)

    def tree(self, path: str = "/") -> Dict:
        """Get subtree as dict."""
        return self._transport.tree(path)

    def command(self, name: str, args: Optional[Dict] = None) -> Any:
        """Run a command."""
        return self._transport.command(name, args)

    def cmds(self) -> List[Dict]:
        """List available commands (name + help)."""
        return self._transport.cmds()

    def op(self, op: str, **params) -> Any:
        """Raw op call — send any v2.2 envelope op directly.

        Server-side ops (pull/push/get/set/children/erase/reorder/trigger/
        subscribe/unsubscribe/commands/describe/...) are routed by name; this
        lets new server ops be reached without a dedicated wrapper.

        Example:
            instr = client.op("describe", name="ros.topic.list")
        """
        return self._transport.op(op, **params)

    def describe(self, name: str) -> Dict:
        """Fetch a command's instruction subtree.

        Returns a dict with name + description / usage / input_schema /
        output_schema / category as published by the server (the
        `<key>/instruction` subtree on the factory node).
        """
        return self._transport.op("describe", name=name)

    def batch(self, items: List[Dict]) -> List[Any]:
        """Execute batch operations."""
        return self._transport.batch(items)

    def subscribe(self, path: str, callback: NotifyCallback,
                  depth: int = -1, once: bool = False,
                  immediate: bool = False) -> Callable[[], None]:
        """Subscribe to node changes. Returns an unsubscribe function.

        callback(path: str, data: Any) is called on each DATA_CHANGED event.
        depth controls push payload: -1 full subtree, 0 value only, N levels.
        once auto-unsubscribes after the first push; immediate returns the
        current state in the subscribe reply.

        Supported on TCP JSON and MsgPack transports.
        """
        return self._transport.subscribe(path, callback, depth=depth,
                                          once=once, immediate=immediate)

    def unsubscribe(self, path: str) -> None:
        """Remove all subscriptions for a path."""
        self._transport.unsubscribe(path)

    def ping(self) -> bool:
        """Test connection."""
        return self._transport.ping()

    def close(self):
        """Close connection."""
        if hasattr(self._transport, 'close'):
            self._transport.close()
