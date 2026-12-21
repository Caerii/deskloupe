"""DeskLoupe Python binding: a pure-Python ctypes wrapper over deskloupe.dll.

No third-party dependencies. The DLL is found, in order, from the ``dll``
argument, the ``DESKLOUPE_DLL`` environment variable, or next to this module.

    import deskloupe
    with deskloupe.Engine(max_zoom=12, zoom_response=0.2) as eng:
        eng.zoom_by(1.25)
        print(eng.stats())

Functions are bound lazily, so a DLL that lacks a newer export only fails when
that particular function is used.
"""
from __future__ import annotations

import ctypes
import enum
import os
from ctypes import (CFUNCTYPE, POINTER, Structure, c_char_p, c_double, c_int,
                    c_int32, c_uint32, c_void_p, c_wchar_p)
from typing import Callable, Optional

__all__ = ["Engine", "PanMode", "Filter", "ColorFilter", "CaptureBackend",
           "Stats", "Config", "load", "version", "restore_cursor", "selftest",
           "DeskLoupeError"]

HEADER_VERSION = "0.2.0"


class DeskLoupeError(RuntimeError):
    pass


class PanMode(enum.IntEnum):
    PROPORTIONAL = 0
    EDGE = 1
    CENTER = 2


class Filter(enum.IntEnum):
    SMOOTH = 0
    PIXELS = 1


class ColorFilter(enum.IntEnum):
    NONE = 0
    INVERT = 1
    GRAYSCALE = 2


class CaptureBackend(enum.IntEnum):
    AUTO = 0
    DUPLICATION = 1
    WGC = 2


# void (*dl_log_fn)(void* user, const char* line)
LogFn = CFUNCTYPE(None, c_void_p, c_char_p)


class _DlConfig(Structure):
    _fields_ = [
        ("size", c_uint32),
        ("max_zoom", c_double),
        ("zoom_response", c_double),
        ("pan_response", c_double),
        ("edge_margin", c_double),
        ("pan_mode", c_int32),
        ("follow_pointer", c_int32),
        ("follow_focus", c_int32),
        ("focus_response", c_double),
        ("magnify_cursor", c_int32),
        ("cursor_max_scale", c_double),
        ("cursor_predict", c_double),
        ("filter", c_int32),
        ("pixels_above", c_double),
        ("sharpness", c_double),
        ("linear_light", c_int32),
        ("color", c_int32),
        ("allow_hdr", c_int32),
        ("capture", c_int32),
        ("presenter", c_int32),
        ("log", LogFn),
        ("log_user", c_void_p),
    ]


class _DlStats(Structure):
    _fields_ = [
        ("size", c_uint32),
        ("zoom", c_double),
        ("target_zoom", c_double),
        ("active", c_int32),
        ("hdr", c_int32),
        ("monitor_left", c_int32),
        ("monitor_top", c_int32),
        ("monitor_right", c_int32),
        ("monitor_bottom", c_int32),
        ("refresh_hz", c_double),
        ("fps", c_double),
        ("frame_p50_ms", c_double),
        ("frame_p95_ms", c_double),
        ("backend", c_char_p),
        ("presenter_visible", c_int32),
    ]


class Stats:
    """Snapshot of engine state (see dl_stats)."""

    def __init__(self, raw: _DlStats):
        self.zoom = raw.zoom
        self.target_zoom = raw.target_zoom
        self.active = bool(raw.active)
        self.hdr = bool(raw.hdr)
        self.monitor = (raw.monitor_left, raw.monitor_top,
                        raw.monitor_right, raw.monitor_bottom)
        self.refresh_hz = raw.refresh_hz
        self.fps = raw.fps
        self.frame_p50_ms = raw.frame_p50_ms
        self.frame_p95_ms = raw.frame_p95_ms
        self.backend = (raw.backend or b"").decode("ascii", "replace")
        self.presenter_visible = bool(raw.presenter_visible)

    def __repr__(self):
        return ("Stats(zoom=%.3f, target_zoom=%.3f, active=%s, hdr=%s, monitor=%s, "
                "refresh_hz=%.1f, fps=%.1f, p50=%.2fms, p95=%.2fms, backend=%r, presenter_visible=%s)"
                % (self.zoom, self.target_zoom, self.active, self.hdr, self.monitor,
                   self.refresh_hz, self.fps, self.frame_p50_ms,
                   self.frame_p95_ms, self.backend, self.presenter_visible))


# Config fields that can be set by keyword, with enum coercion where relevant.
_ENUM_FIELDS = {"pan_mode": PanMode, "filter": Filter, "color": ColorFilter,
                "capture": CaptureBackend}
_BOOL_FIELDS = {"follow_pointer", "follow_focus", "magnify_cursor",
                "linear_light", "allow_hdr", "presenter"}


class Config:
    """Mutable configuration, initialised with the engine's own defaults."""

    def __init__(self, dll: Optional[ctypes.CDLL] = None, **fields):
        object.__setattr__(self, "_raw", _DlConfig())
        _bind(dll or load()).config_init(ctypes.byref(self._raw))
        for k, v in fields.items():
            setattr(self, k, v)

    def __getattr__(self, name):
        if name in ("log", "log_user") or name.startswith("_"):
            raise AttributeError(name)
        if name not in {f[0] for f in _DlConfig._fields_}:
            raise AttributeError(name)
        value = getattr(self._raw, name)
        if name in _ENUM_FIELDS:
            return _ENUM_FIELDS[name](value)
        if name in _BOOL_FIELDS:
            return bool(value)
        return value

    def __setattr__(self, name, value):
        if name in ("log", "log_user", "size") or name not in {f[0] for f in _DlConfig._fields_}:
            raise AttributeError("unknown or read-only config field %r" % name)
        if name in _ENUM_FIELDS:
            value = int(_ENUM_FIELDS[name](value))
        elif name in _BOOL_FIELDS:
            value = 1 if value else 0
        setattr(self._raw, name, value)


# ---- DLL loading -----------------------------------------------------------

_dll_cache: dict = {}


def _find_dll(path: Optional[str]) -> str:
    candidates = []
    if path:
        candidates.append(path)
    env = os.environ.get("DESKLOUPE_DLL")
    if env:
        candidates.append(env)
    candidates.append(os.path.join(os.path.dirname(os.path.abspath(__file__)), "deskloupe.dll"))
    for c in candidates:
        if os.path.isdir(c):
            c = os.path.join(c, "deskloupe.dll")
        if os.path.isfile(c):
            return os.path.abspath(c)
    raise DeskLoupeError("deskloupe.dll not found; pass its path, set DESKLOUPE_DLL, "
                         "or put it next to deskloupe.py (tried: %s)" % ", ".join(candidates))


def load(path: Optional[str] = None) -> ctypes.CDLL:
    """Load (and cache) the DLL. The first successful load wins per resolved path."""
    full = _find_dll(path)
    if full not in _dll_cache:
        if hasattr(os, "add_dll_directory"):
            os.add_dll_directory(os.path.dirname(full))
        _dll_cache[full] = ctypes.CDLL(full)
    return _dll_cache[full]


class _Api:
    """Lazy per-function binding, so missing newer exports only fail on use."""

    _SIGS = {
        "config_init": ("dl_config_init", None, [POINTER(_DlConfig)]),
        "create": ("dl_create", c_void_p, [POINTER(_DlConfig)]),
        "destroy": ("dl_destroy", None, [c_void_p]),
        "zoom_by": ("dl_zoom_by", None, [c_void_p, c_double]),
        "zoom_to": ("dl_zoom_to", None, [c_void_p, c_double]),
        "reset": ("dl_reset", None, [c_void_p]),
        "toggle": ("dl_toggle", None, [c_void_p, c_double]),
        "set_focus_rect": ("dl_set_focus_rect", None, [c_void_p, c_int32, c_int32, c_int32, c_int32]),
        "configure": ("dl_configure", None, [c_void_p, POINTER(_DlConfig)]),
        "current_zoom": ("dl_current_zoom", c_double, [c_void_p]),
        "is_active": ("dl_is_active", c_int, [c_void_p]),
        "get_stats": ("dl_get_stats", c_int, [c_void_p, POINTER(_DlStats)]),
        "restore_cursor": ("dl_restore_cursor", None, []),
        "selftest": ("dl_selftest", c_int, [c_wchar_p, c_int, c_int, c_double, LogFn, c_void_p]),
        "version": ("dl_version", c_char_p, []),
    }

    def __init__(self, dll):
        self._dll = dll
        self._bound = {}

    def __getattr__(self, name):
        if name.startswith("_") or name not in self._SIGS:
            raise AttributeError(name)
        if name not in self._bound:
            cname, res, args = self._SIGS[name]
            try:
                fn = getattr(self._dll, cname)
            except AttributeError:
                raise DeskLoupeError("this deskloupe.dll does not export %s" % cname) from None
            fn.restype, fn.argtypes = res, args
            self._bound[name] = fn
        return self._bound[name]


_api_cache: dict = {}


def _bind(dll) -> _Api:
    key = id(dll)
    if key not in _api_cache:
        _api_cache[key] = _Api(dll)
    return _api_cache[key]


# ---- module-level helpers --------------------------------------------------

def version(dll: Optional[str] = None) -> str:
    return _bind(load(dll)).version().decode("ascii")


def restore_cursor(dll: Optional[str] = None) -> None:
    _bind(load(dll)).restore_cursor()


def selftest(directory: str, x: int, y: int, zoom: float = 3.0,
             log: Optional[Callable[[str], None]] = None, dll: Optional[str] = None) -> int:
    """Run the offscreen self-test. Returns 0 when every check passes."""
    api = _bind(load(dll))
    cb = LogFn(lambda _u, line: log(line.decode("utf-8", "replace"))) if log else LogFn()
    return api.selftest(directory, x, y, zoom, cb, None)


# ---- Engine ----------------------------------------------------------------

class Engine:
    """One DeskLoupe engine (render thread plus overlay). Use as a context manager.

    Keyword arguments set dl_config fields (``max_zoom=12``, ``pan_mode=PanMode.EDGE``).
    ``log`` is an optional ``callable(str)`` invoked on the render thread.
    """

    def __init__(self, dll: Optional[str] = None, log: Optional[Callable[[str], None]] = None,
                 **config_fields):
        self._lib = load(dll)
        self._api = _bind(self._lib)
        self.config = Config(self._lib, **config_fields)
        self._log = log
        self._cb = None
        self._handle = None
        if log is not None:
            # Keep a reference for the engine's lifetime: the DLL calls it from another thread.
            def _thunk(_user, line, _log=log):
                try:
                    _log(line.decode("utf-8", "replace"))
                except Exception:
                    pass
            self._cb = LogFn(_thunk)
            self.config._raw.log = self._cb
        handle = self._api.create(ctypes.byref(self.config._raw))
        if not handle:
            raise DeskLoupeError("dl_create failed")
        self._handle = handle

    def _h(self):
        if not self._handle:
            raise DeskLoupeError("engine is closed")
        return self._handle

    def close(self) -> None:
        if self._handle:
            self._api.destroy(self._handle)
            self._handle = None
            self._cb = None

    def __enter__(self):
        return self

    def __exit__(self, *exc):
        self.close()

    def __del__(self):
        try:
            self.close()
        except Exception:
            pass

    def zoom_by(self, factor: float) -> None:
        self._api.zoom_by(self._h(), factor)

    def zoom_to(self, zoom: float) -> None:
        self._api.zoom_to(self._h(), zoom)

    def reset(self) -> None:
        self._api.reset(self._h())

    def toggle(self, zoom: float = 2.0) -> None:
        self._api.toggle(self._h(), zoom)

    def set_focus_rect(self, left: int, top: int, right: int, bottom: int) -> None:
        self._api.set_focus_rect(self._h(), left, top, right, bottom)

    def apply_config(self) -> None:
        """Push the (modified) ``self.config`` to the engine."""
        self._api.configure(self._h(), ctypes.byref(self.config._raw))

    @property
    def zoom(self) -> float:
        return self._api.current_zoom(self._h())

    @property
    def active(self) -> bool:
        return bool(self._api.is_active(self._h()))

    def stats(self) -> Stats:
        raw = _DlStats()
        raw.size = ctypes.sizeof(_DlStats)
        if self._api.get_stats(self._h(), ctypes.byref(raw)) != 0:
            raise DeskLoupeError("dl_get_stats failed")
        return Stats(raw)
