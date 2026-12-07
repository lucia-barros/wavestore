"""Python binding for WaveStore (ctypes over libwavestore.so).

Example
-------
>>> import numpy as np, wavestore
>>> with wavestore.Database("ecg.wsdb", create=True) as db:
...     sid = db.create_series("100/MLII", fs=360.0)
...     db.append(sid, np.array([1024, 1025, 1023], dtype=np.int32))
...     db.read(sid, 0, 3)
array([1024, 1025, 1023], dtype=int32)

The shared library is looked up in this order: the WAVESTORE_LIB environment
variable, then build/, build-release/ and build-rel/ at the repository root.
"""

from __future__ import annotations

import ctypes
import os
from pathlib import Path

import numpy as np

__all__ = ["Database", "WaveStoreError", "AGG_DTYPE", "codec_encode", "codec_decode", "load_library"]

# Mirrors ws_agg_t in include/wavestore/wavestore.h (24 bytes, no padding).
AGG_DTYPE = np.dtype([("count", "<u8"), ("min", "<i4"), ("max", "<i4"), ("sum", "<i8")])

_STATUS = {
    0: "ok",
    -1: "invalid argument",
    -2: "out of memory",
    -3: "I/O error",
    -4: "corrupt data",
    -5: "not a WaveStore file or unsupported version",
    -6: "all buffer-pool frames are pinned",
    -7: "not found",
    -8: "already exists",
    -9: "capacity limit reached",
    -10: "output buffer too small",
}


class WaveStoreError(RuntimeError):
    """Raised when a WaveStore C function returns an error status."""

    def __init__(self, status: int, where: str):
        self.status = status
        super().__init__(f"{where}: {_STATUS.get(status, 'unknown status')} ({status})")


class _SeriesInfo(ctypes.Structure):
    _fields_ = [("name", ctypes.c_char * 24), ("fs", ctypes.c_double), ("n_samples", ctypes.c_uint64)]


class _IoStats(ctypes.Structure):
    _fields_ = [
        ("page_reads", ctypes.c_uint64),
        ("page_writes", ctypes.c_uint64),
        ("cache_hits", ctypes.c_uint64),
        ("cache_misses", ctypes.c_uint64),
    ]


_I32P = ctypes.POINTER(ctypes.c_int32)
_U8P = ctypes.POINTER(ctypes.c_uint8)
_SIZEP = ctypes.POINTER(ctypes.c_size_t)
_lib = None


def _find_library() -> Path:
    env = os.environ.get("WAVESTORE_LIB")
    if env:
        return Path(env)
    root = Path(__file__).resolve().parents[2]
    for build in ("build", "build-release", "build-rel"):
        candidate = root / build / "libwavestore.so"
        if candidate.exists():
            return candidate
    raise FileNotFoundError(
        "libwavestore.so not found: build it with "
        "`cmake -S . -B build -DCMAKE_BUILD_TYPE=Release && cmake --build build` "
        "or set WAVESTORE_LIB"
    )


def load_library() -> ctypes.CDLL:
    """Loads libwavestore.so once and declares every C signature used here."""
    global _lib
    if _lib is not None:
        return _lib
    lib = ctypes.CDLL(str(_find_library()))
    c = ctypes
    sig = {
        "ws_open": [c.c_char_p, c.c_int, c.c_size_t, c.POINTER(c.c_void_p)],
        "ws_close": [c.c_void_p],
        "ws_flush": [c.c_void_p],
        "ws_create_series": [c.c_void_p, c.c_char_p, c.c_double, c.POINTER(c.c_uint32)],
        "ws_find_series": [c.c_void_p, c.c_char_p, c.POINTER(c.c_uint32)],
        "ws_series_count": [c.c_void_p, c.POINTER(c.c_uint32)],
        "ws_series_info": [c.c_void_p, c.c_uint32, c.POINTER(_SeriesInfo)],
        "ws_append": [c.c_void_p, c.c_uint32, _I32P, c.c_size_t],
        "ws_read": [c.c_void_p, c.c_uint32, c.c_uint64, c.c_uint64, _I32P, c.c_size_t, _SIZEP],
        "ws_window_agg": [
            c.c_void_p, c.c_uint32, c.c_uint64, c.c_uint64, c.c_uint64, c.c_void_p, c.c_size_t, _SIZEP,
        ],
        "ws_series_summary": [c.c_void_p, c.c_uint32, c.c_void_p],
        "ws_get_io_stats": [c.c_void_p, c.POINTER(_IoStats)],
        "ws_reset_io_stats": [c.c_void_p],
        "ws_drop_cache": [c.c_void_p],
        "ws_codec_decode": [_U8P, c.c_size_t, c.c_size_t, _I32P],
    }
    for name, argtypes in sig.items():
        fn = getattr(lib, name)
        fn.argtypes = argtypes
        fn.restype = c.c_int
    lib.ws_codec_encode.argtypes = [_I32P, c.c_size_t, _U8P, c.c_size_t, _SIZEP]
    lib.ws_codec_encode.restype = c.c_size_t
    _lib = lib
    return lib


def _check(status: int, where: str) -> None:
    if status != 0:
        raise WaveStoreError(status, where)


def _i32_ptr(a: np.ndarray):
    return a.ctypes.data_as(_I32P)


def _check_range(start: int, end: int) -> None:
    # ctypes silently wraps a negative int passed as uint64_t into a huge
    # index, which would turn a caller's mistake into an empty result.
    if start < 0 or end < 0:
        raise ValueError(f"sample indices must be non-negative, got start={start}, end={end}")


class Database:
    """A WaveStore database file. Use as a context manager or call close()."""

    def __init__(self, path: str | os.PathLike, create: bool = False, pool_frames: int = 256):
        self._lib = load_library()
        handle = ctypes.c_void_p()
        _check(
            self._lib.ws_open(os.fsencode(path), int(create), pool_frames, ctypes.byref(handle)),
            "ws_open",
        )
        self._db = handle

    # -- lifecycle -----------------------------------------------------------
    def close(self) -> None:
        if self._db:
            status = self._lib.ws_close(self._db)
            self._db = None
            _check(status, "ws_close")

    def __enter__(self) -> "Database":
        return self

    def __exit__(self, *exc) -> None:
        self.close()

    def flush(self) -> None:
        _check(self._lib.ws_flush(self._db), "ws_flush")

    # -- catalog -------------------------------------------------------------
    def create_series(self, name: str, fs: float) -> int:
        sid = ctypes.c_uint32()
        _check(self._lib.ws_create_series(self._db, name.encode(), fs, ctypes.byref(sid)), "ws_create_series")
        return sid.value

    def find_series(self, name: str) -> int:
        sid = ctypes.c_uint32()
        _check(self._lib.ws_find_series(self._db, name.encode(), ctypes.byref(sid)), "ws_find_series")
        return sid.value

    def series_count(self) -> int:
        n = ctypes.c_uint32()
        _check(self._lib.ws_series_count(self._db, ctypes.byref(n)), "ws_series_count")
        return n.value

    def series_info(self, sid: int) -> dict:
        info = _SeriesInfo()
        _check(self._lib.ws_series_info(self._db, sid, ctypes.byref(info)), "ws_series_info")
        return {"name": info.name.decode(), "fs": info.fs, "n_samples": info.n_samples}

    def __len__(self) -> int:
        return self.series_count()

    # -- data ----------------------------------------------------------------
    def append(self, sid: int, samples) -> None:
        a = np.ascontiguousarray(samples, dtype=np.int32)
        _check(self._lib.ws_append(self._db, sid, _i32_ptr(a), a.size), "ws_append")

    def read(self, sid: int, start: int, end: int) -> np.ndarray:
        _check_range(start, end)
        n_total = self.series_info(sid)["n_samples"]
        lo, hi = min(start, n_total), min(end, n_total)
        out = np.empty(max(hi - lo, 0), dtype=np.int32)
        n = ctypes.c_size_t()
        _check(self._lib.ws_read(self._db, sid, start, end, _i32_ptr(out), out.size, ctypes.byref(n)), "ws_read")
        return out[: n.value]

    def window_agg(self, sid: int, start: int, end: int, window: int) -> np.ndarray:
        """Returns a structured array with fields count, min, max, sum."""
        _check_range(start, end)
        n_total = self.series_info(sid)["n_samples"]
        lo, hi = min(start, n_total), min(end, n_total)
        nwin = (hi - lo + window - 1) // window if hi > lo and window > 0 else 0
        out = np.zeros(nwin, dtype=AGG_DTYPE)
        n = ctypes.c_size_t()
        _check(
            self._lib.ws_window_agg(self._db, sid, start, end, window, out.ctypes.data, out.size, ctypes.byref(n)),
            "ws_window_agg",
        )
        return out[: n.value]

    def series_summary(self, sid: int) -> np.void:
        out = np.zeros(1, dtype=AGG_DTYPE)
        _check(self._lib.ws_series_summary(self._db, sid, out.ctypes.data), "ws_series_summary")
        return out[0]

    # -- I/O accounting ------------------------------------------------------
    def io_stats(self) -> dict:
        s = _IoStats()
        _check(self._lib.ws_get_io_stats(self._db, ctypes.byref(s)), "ws_get_io_stats")
        return {name: getattr(s, name) for name, _ in _IoStats._fields_}

    def reset_io_stats(self) -> None:
        _check(self._lib.ws_reset_io_stats(self._db), "ws_reset_io_stats")

    def drop_cache(self) -> None:
        _check(self._lib.ws_drop_cache(self._db), "ws_drop_cache")


# -- codec helpers (used by the property tests) --------------------------------

def codec_encode(samples, cap: int) -> tuple[int, bytes]:
    """Encodes a prefix of samples into at most cap bytes; returns (count, payload)."""
    lib = load_library()
    a = np.ascontiguousarray(samples, dtype=np.int32)
    buf = (ctypes.c_uint8 * max(cap, 1))()
    used = ctypes.c_size_t()
    count = lib.ws_codec_encode(_i32_ptr(a), a.size, buf, cap, ctypes.byref(used))
    return count, bytes(buf[: used.value])


def codec_decode(payload: bytes, count: int) -> np.ndarray:
    """Decodes exactly count samples; raises WaveStoreError on corrupt input."""
    lib = load_library()
    buf = (ctypes.c_uint8 * max(len(payload), 1)).from_buffer_copy(payload or b"\0")
    out = np.empty(count, dtype=np.int32)
    _check(lib.ws_codec_decode(buf, len(payload), count, _i32_ptr(out)), "ws_codec_decode")
    return out
