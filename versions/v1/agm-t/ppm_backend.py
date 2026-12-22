"""ctypes binding for the native Method-D PPM coder and the C BWT.

``encode`` / ``decode`` wrap the C99 Method-D range coder; ``bwt_transform``
wraps the radix-doubling Burrows-Wheeler transform used by the generic and XML
candidates. The shared library is built on first use and rebuilt whenever the
C source is newer.
"""
from __future__ import annotations
import ctypes
import os
import subprocess
from pathlib import Path

HERE = Path(__file__).resolve().parent
SRC = HERE / "native_method_d_full.c"
LIB = HERE / "libagmt_md.so"


def build() -> Path:
    subprocess.run(
        [os.environ.get("CC", "cc"), "-O2", "-std=c99", "-Wall", "-Wextra",
         "-shared", "-fPIC", "-o", str(LIB), str(SRC)],
        check=True,
    )
    return LIB


def _needs_build() -> bool:
    return not LIB.exists() or (SRC.exists() and SRC.stat().st_mtime > LIB.stat().st_mtime)


def _load():
    if _needs_build():
        build()
    lib = ctypes.CDLL(str(LIB))
    lib.agmt_md_encode.argtypes = [
        ctypes.c_char_p, ctypes.c_size_t, ctypes.c_int, ctypes.c_uint32,
        ctypes.POINTER(ctypes.c_uint32), ctypes.c_int,
        ctypes.POINTER(ctypes.POINTER(ctypes.c_uint8)),
        ctypes.POINTER(ctypes.c_size_t), ctypes.POINTER(ctypes.c_uint64),
    ]
    lib.agmt_md_encode.restype = ctypes.c_int
    lib.agmt_md_decode.argtypes = [
        ctypes.c_uint64, ctypes.c_char_p, ctypes.c_size_t, ctypes.c_size_t,
        ctypes.c_int, ctypes.c_uint32, ctypes.POINTER(ctypes.c_uint32),
        ctypes.c_int, ctypes.POINTER(ctypes.POINTER(ctypes.c_uint8)),
    ]
    lib.agmt_md_decode.restype = ctypes.c_int
    lib.agmt_bwt_transform.argtypes = [
        ctypes.c_char_p, ctypes.c_size_t,
        ctypes.POINTER(ctypes.POINTER(ctypes.c_uint8)),
        ctypes.POINTER(ctypes.c_uint32),
    ]
    lib.agmt_bwt_transform.restype = ctypes.c_int
    lib.agmt_md_free.argtypes = [ctypes.c_void_p]
    return lib


_LIB = None


def lib():
    global _LIB
    if _LIB is None:
        _LIB = _load()
    return _LIB


def encode(data: bytes, max_order: int, rescale_at: int, model_limits, mtf_children=False):
    L = lib()
    limits = (ctypes.c_uint32 * 9)(*model_limits)
    out = ctypes.POINTER(ctypes.c_uint8)()
    out_n = ctypes.c_size_t()
    bits = ctypes.c_uint64()
    rc = L.agmt_md_encode(data, len(data), max_order, rescale_at, limits,
                          int(mtf_children), ctypes.byref(out),
                          ctypes.byref(out_n), ctypes.byref(bits))
    if rc:
        raise RuntimeError(f"agmt_md_encode failed ({rc})")
    try:
        return int(bits.value), ctypes.string_at(out, out_n.value)
    finally:
        L.agmt_md_free(out)


def decode(bit_count, packed, expected_size, max_order, rescale_at, model_limits,
           mtf_children=False):
    L = lib()
    limits = (ctypes.c_uint32 * 9)(*model_limits)
    out = ctypes.POINTER(ctypes.c_uint8)()
    rc = L.agmt_md_decode(bit_count, packed, len(packed), expected_size, max_order,
                          rescale_at, limits, int(mtf_children), ctypes.byref(out))
    if rc:
        raise RuntimeError(f"agmt_md_decode failed ({rc})")
    try:
        return ctypes.string_at(out, expected_size)
    finally:
        L.agmt_md_free(out)


def bwt_transform(data: bytes):
    L = lib()
    out = ctypes.POINTER(ctypes.c_uint8)()
    primary = ctypes.c_uint32()
    rc = L.agmt_bwt_transform(data, len(data), ctypes.byref(out),
                              ctypes.byref(primary))
    if rc:
        raise RuntimeError(f"agmt_bwt_transform failed ({rc})")
    try:
        return ctypes.string_at(out, len(data)), int(primary.value)
    finally:
        L.agmt_md_free(out)
