"""Pure Python VE Command layer — CRUD registry + schema + local/remote execution."""

from __future__ import annotations

import inspect
from dataclasses import dataclass, field
from typing import Any, Awaitable, Callable, Dict, FrozenSet, List, Optional, Tuple

from .data import Data

CMD_SEP = "."


@dataclass
class Result:
    code: int = 0
    message: str = ""
    data: Any = None

    SUCCESS = 0
    FAILED = -1
    ACCEPTED = 1

    def is_success(self) -> bool:
        return self.code == self.SUCCESS

    def is_error(self) -> bool:
        return self.code < 0

    def is_accepted(self) -> bool:
        return self.code > 0

    def __bool__(self) -> bool:
        return self.is_success()

    @classmethod
    def ok(cls, data: Any = None, message: str = "") -> "Result":
        return cls(cls.SUCCESS, message, data)

    @classmethod
    def fail(cls, message: str = "", code: int = FAILED, data: Any = None) -> "Result":
        return cls(code if code < 0 else cls.FAILED, message, data)

    @classmethod
    def accept(cls, message: str = "", code: int = ACCEPTED, data: Any = None) -> "Result":
        return cls(code if code > 0 else cls.ACCEPTED, message, data)

    def to_dict(self) -> Dict[str, Any]:
        out: Dict[str, Any] = {"code": self.code}
        if self.message:
            out["message"] = self.message
        if self.data is not None:
            out["data"] = self.data
        return out


def _py_type_to_json_type(annotation: Any) -> Dict[str, Any]:
    if annotation is inspect._empty or annotation is Any:
        return {}
    if annotation is bool:
        return {"type": "boolean"}
    if annotation is int:
        return {"type": "integer"}
    if annotation is float:
        return {"type": "number"}
    if annotation is str:
        return {"type": "string"}
    if annotation is list or getattr(annotation, "__origin__", None) is list:
        return {"type": "array"}
    if annotation is dict or getattr(annotation, "__origin__", None) is dict:
        return {"type": "object"}
    return {}


def _infer_input_schema(fn: Callable[..., Any]) -> Dict[str, Any]:
    sig = inspect.signature(fn)
    props: Dict[str, Any] = {}
    required: List[str] = []
    for name, param in sig.parameters.items():
        if param.kind in (inspect.Parameter.VAR_POSITIONAL, inspect.Parameter.VAR_KEYWORD):
            continue
        prop = _py_type_to_json_type(param.annotation)
        if param.default is not inspect._empty:
            prop["default"] = param.default
        else:
            required.append(name)
        props[name] = prop
    return {"type": "object", "properties": props, "required": required}


def _analyze_fn(fn: Callable[..., Any]) -> Tuple[Optional[FrozenSet[str]], bool]:
    sig = inspect.signature(fn)
    has_var_kw = any(p.kind == inspect.Parameter.VAR_KEYWORD for p in sig.parameters.values())
    param_names = None if has_var_kw else frozenset(sig.parameters.keys())
    return param_names, inspect.iscoroutinefunction(fn)


@dataclass
class _CommandEntry:
    name: str
    fn: Optional[Callable[..., Any]]
    description: str
    input_schema: Dict[str, Any]
    output_schema: Dict[str, Any]
    origin: str = "local"
    raw: bool = False
    param_names: Optional[FrozenSet[str]] = field(default=None, repr=False)
    is_async: bool = field(default=False, repr=False)

    def to_meta(self) -> Dict[str, Any]:
        return {
            "name": self.name,
            "description": self.description,
            "input_schema": self.input_schema,
            "output_schema": self.output_schema,
            "origin": self.origin,
        }


_RemoteRunner = Callable[[str, Dict[str, Any]], Awaitable[Result]]


class CommandRegistry:
    """Command registry supporting CRUD, schema introspection, and bidirectional RPC."""

    def __init__(self) -> None:
        self._local: Dict[str, _CommandEntry] = {}
        self._remote: Dict[str, Dict[str, Tuple[_CommandEntry, _RemoteRunner]]] = {}
        self._listeners: List[Callable[[str, str, Optional[Dict[str, Any]]], None]] = []

    def _notify(self, op: str, name: str, meta: Optional[Dict[str, Any]] = None) -> None:
        for fn in list(self._listeners):
            fn(op, name, meta)

    def on_change(self, fn: Callable[[str, str, Optional[Dict[str, Any]]], None]) -> Callable[[], None]:
        self._listeners.append(fn)

        def unsub() -> None:
            if fn in self._listeners:
                self._listeners.remove(fn)

        return unsub

    # --- CRUD ---

    def reg(
        self,
        key: str,
        fn: Optional[Callable[..., Any]] = None,
        *,
        desc: str = "",
        description: str = "",
        input_schema: Optional[Dict[str, Any]] = None,
        output_schema: Optional[Dict[str, Any]] = None,
        raw: bool = False,
    ) -> Any:
        """Register a command. Usable directly or as ``@cmd.reg('robot.move', desc='...')``."""
        final_desc = description or desc

        def _attach(func: Callable[..., Any]) -> Callable[..., Any]:
            existed = key in self._local
            schema_in = input_schema if input_schema is not None else (
                {"type": "object", "properties": {}} if raw else _infer_input_schema(func)
            )
            param_names, is_async = (None, inspect.iscoroutinefunction(func)) if raw else _analyze_fn(func)
            entry = _CommandEntry(
                name=key,
                fn=func,
                description=final_desc or (inspect.getdoc(func) or "").splitlines()[0] if inspect.getdoc(func) else final_desc,
                input_schema=schema_in,
                output_schema=output_schema or {"type": "object"},
                origin="local",
                raw=raw,
                param_names=param_names,
                is_async=is_async,
            )
            self._local[key] = entry
            self._notify("update" if existed else "reg", key, entry.to_meta())
            return func

        if fn is not None:
            return _attach(fn)
        return _attach

    def update(
        self,
        key: str,
        fn: Optional[Callable[..., Any]] = None,
        *,
        desc: Optional[str] = None,
        description: Optional[str] = None,
        input_schema: Optional[Dict[str, Any]] = None,
        output_schema: Optional[Dict[str, Any]] = None,
        raw: Optional[bool] = None,
    ) -> bool:
        existing = self._local.get(key)
        if existing is None:
            if fn is None:
                return False
            self.reg(
                key,
                fn,
                desc=description or desc or "",
                input_schema=input_schema,
                output_schema=output_schema,
                raw=bool(raw),
            )
            return True
        new_fn = fn if fn is not None else existing.fn
        assert new_fn is not None
        new_raw = existing.raw if raw is None else raw
        new_desc = (
            description
            if description is not None
            else (desc if desc is not None else existing.description)
        )
        new_in = (
            input_schema
            if input_schema is not None
            else (_infer_input_schema(new_fn) if (fn is not None and not new_raw) else existing.input_schema)
        )
        param_names, is_async = (
            (None, inspect.iscoroutinefunction(new_fn)) if new_raw else _analyze_fn(new_fn)
        )
        entry = _CommandEntry(
            name=key,
            fn=new_fn,
            description=new_desc,
            input_schema=new_in,
            output_schema=output_schema if output_schema is not None else existing.output_schema,
            origin="local",
            raw=new_raw,
            param_names=param_names,
            is_async=is_async,
        )
        self._local[key] = entry
        self._notify("update", key, entry.to_meta())
        return True

    def unreg(self, key: str) -> bool:
        if key not in self._local:
            return False
        del self._local[key]
        self._notify("unreg", key, None)
        return True

    # --- internal remote peer command mirroring ---

    def _pick_remote(self, key: str) -> Optional[Tuple[_CommandEntry, _RemoteRunner]]:
        by_origin = self._remote.get(key)
        if not by_origin:
            return None
        return next(iter(by_origin.values()))

    def _reg_remote(self, meta: Dict[str, Any], origin: str, runner: _RemoteRunner) -> None:
        name = meta["name"]
        entry = _CommandEntry(
            name=name,
            fn=None,
            description=meta.get("description", ""),
            input_schema=meta.get("input_schema", {"type": "object", "properties": {}}),
            output_schema=meta.get("output_schema", {"type": "object"}),
            origin=origin,
        )
        by_origin = self._remote.get(name)
        existed = bool(by_origin)
        if by_origin is None:
            by_origin = {}
            self._remote[name] = by_origin
        by_origin[origin] = (entry, runner)
        self._notify("update" if existed else "reg", name, entry.to_meta())

    def _unreg_remote(self, name: str, origin: Optional[str] = None) -> None:
        by_origin = self._remote.get(name)
        if not by_origin:
            return
        if origin is not None:
            if origin not in by_origin:
                return
            del by_origin[origin]
            if by_origin:
                return
        del self._remote[name]
        self._notify("unreg", name, None)

    def _clear_remote_origin(self, origin: str) -> None:
        names = [k for k, by_origin in list(self._remote.items()) if origin in by_origin]
        for name in names:
            self._unreg_remote(name, origin)

    def _list_meta(self, local_only: bool = False) -> List[Dict[str, Any]]:
        out: List[Dict[str, Any]] = []
        for k in self.keys(local_only=local_only):
            meta = self.describe(k)
            if meta is not None:
                out.append(meta)
        return out

    # --- introspection ---

    def has(self, key: str) -> bool:
        return key in self._local or self._pick_remote(key) is not None

    def keys(self, prefix: str = "", local_only: bool = False) -> List[str]:
        all_keys = set(self._local.keys())
        if not local_only:
            for k, by_origin in self._remote.items():
                if by_origin:
                    all_keys.add(k)
        out = sorted(all_keys)
        if prefix:
            out = [k for k in out if k.startswith(prefix)]
        return out

    def list(self, prefix: str = "") -> List[str]:
        return self.keys(prefix)

    def describe(self, key: str) -> Optional[Dict[str, Any]]:
        if key in self._local:
            return self._local[key].to_meta()
        picked = self._pick_remote(key)
        if picked is not None:
            return picked[0].to_meta()
        return None

    def clear(self) -> None:
        self._local.clear()
        self._remote.clear()

    # --- execution ---

    async def run(self, key: str, params: Optional[Dict[str, Any]] = None, **kwargs: Any) -> Result:
        merged: Dict[str, Any] = {}
        if params:
            merged.update(params)
        if kwargs:
            merged.update(kwargs)

        if key in self._local:
            return await self._run_local(self._local[key], merged)
        picked = self._pick_remote(key)
        if picked is not None:
            _entry, runner = picked
            return await runner(key, merged)
        return Result.fail(f"command not found: {key}", code=-3)

    async def _run_local(self, entry: _CommandEntry, params: Dict[str, Any]) -> Result:
        fn = entry.fn
        if fn is None:
            return Result.fail(f"command has no handler: {entry.name}")
        try:
            if entry.raw:
                ctx = Data("_ctx")
                in_d = Data("_in")
                in_d.from_native(params)
                out_d = Data("_out")
                ret = fn(ctx, in_d, out_d)
                if inspect.isawaitable(ret):
                    ret = await ret
                if isinstance(ret, Result):
                    if ret.data is None and (out_d.get() is not None or out_d.count() > 0):
                        ret.data = out_d.to_native()
                    return ret
                return Result.ok(out_d.to_native() if ret is None else ret)

            pnames = entry.param_names
            if pnames is None or not params:
                ret = fn(**params) if params else fn()
            else:
                if pnames.issuperset(params):
                    ret = fn(**params)
                else:
                    ret = fn(**{k: v for k, v in params.items() if k in pnames})
            if entry.is_async or inspect.isawaitable(ret):
                ret = await ret
            if isinstance(ret, Result):
                return ret
            return Result.ok(ret)
        except Exception as exc:
            return Result.fail(str(exc))


command = CommandRegistry()
cmd = command
