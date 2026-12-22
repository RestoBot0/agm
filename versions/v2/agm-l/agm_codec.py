#!/usr/bin/env python3
"""Python wrapper and CLI for the AGM-L2 2.3ex lossless image format.

Build the native library explicitly with ``make`` before importing this module.
Requires NumPy and Pillow for the Python API/CLI, plus zlib and optionally OpenMP
for the C library.
"""
from __future__ import annotations

import argparse
import ctypes
import os
import subprocess
import sys
from pathlib import Path
from typing import Dict, Union

import numpy as np
from PIL import Image

_DIR = Path(__file__).resolve().parent
if sys.platform == "win32":
    _LIB_PATH = _DIR / "agm_l2.dll"
elif sys.platform == "darwin":
    _LIB_PATH = _DIR / "libagm_l2.dylib"
else:
    _LIB_PATH = _DIR / "libagm_l2.so"
# `make` produces libagm_l2.so on all POSIX hosts (including macOS unless renamed).
if not _LIB_PATH.exists() and (_DIR / "libagm_l2.so").exists():
    _LIB_PATH = _DIR / "libagm_l2.so"

# Python-side decode allocation cap (the C container itself permits up to 256 MP).
MAX_DECODE_PIXELS = 100_000_000

class _Library:
    def __init__(self, path: Path):
        self.lib = ctypes.CDLL(str(path))
        p8 = ctypes.POINTER(ctypes.c_uint8)
        pu32 = ctypes.POINTER(ctypes.c_uint32)
        pu64 = ctypes.POINTER(ctypes.c_uint64)
        self.lib.agm_v2_bound.argtypes = [ctypes.c_uint32, ctypes.c_uint32, ctypes.c_uint8,
                                         ctypes.c_uint32, ctypes.c_uint32]
        self.lib.agm_v2_bound.restype = ctypes.c_size_t
        self.lib.agm_v2_encode.argtypes = [p8, ctypes.c_size_t, ctypes.c_uint32, ctypes.c_uint32,
            ctypes.c_uint8, ctypes.c_uint32, ctypes.c_uint32, ctypes.c_int, ctypes.c_int,
            p8, ctypes.c_size_t, ctypes.POINTER(ctypes.c_size_t)]
        self.lib.agm_v2_encode.restype = ctypes.c_int
        self.lib.agm_v2_encode_reftile.argtypes = [p8, ctypes.c_size_t, ctypes.c_uint32,
            ctypes.c_uint32, ctypes.c_uint8, ctypes.c_uint32, ctypes.c_uint32,
            ctypes.c_int, p8, ctypes.c_size_t, ctypes.POINTER(ctypes.c_size_t)]
        self.lib.agm_v2_encode_reftile.restype = ctypes.c_int
        self.lib.agm_v2_encode_reftile_ex.argtypes = self.lib.agm_v2_encode_reftile.argtypes
        self.lib.agm_v2_encode_reftile_ex.restype = ctypes.c_int
        self.lib.agm_v2_read_info.argtypes = [p8, ctypes.c_size_t, pu32, pu32,
            ctypes.POINTER(ctypes.c_uint8), pu32, pu32, pu32, pu64]
        self.lib.agm_v2_read_info.restype = ctypes.c_int
        self.lib.agm_v2_decode.argtypes = [p8, ctypes.c_size_t, p8, ctypes.c_size_t, ctypes.c_int]
        self.lib.agm_v2_decode.restype = ctypes.c_int
        self.lib.agm_v2_status_string.argtypes = [ctypes.c_int]
        self.lib.agm_v2_status_string.restype = ctypes.c_char_p

    def check(self, status: int) -> None:
        if status:
            message = self.lib.agm_v2_status_string(status).decode("utf-8", "replace")
            raise ValueError(f"AGM-L2 error {status}: {message}")


_LIB_INSTANCE = None

def _load() -> _Library:
    global _LIB_INSTANCE
    if _LIB_INSTANCE is None:
        if not _LIB_PATH.exists():
            raise RuntimeError(
                f"AGM-L2 native library not found at {_LIB_PATH}. Build it explicitly first: make"
            )
        sources = (_DIR / "agm_codec.c", _DIR / "agm_codec.h", _DIR / "agm_l1_core.c",
                   _DIR / "agm_l1_core.h", _DIR / "agm_bilateral_lut.h")
        lib_mtime = _LIB_PATH.stat().st_mtime
        if any(p.exists() and p.stat().st_mtime > lib_mtime for p in sources):
            subprocess.check_call(["make", "-s", "-C", str(_DIR), f"OPENMP={os.environ.get('OPENMP', '1')}"])
        _LIB_INSTANCE = _Library(_LIB_PATH)
    return _LIB_INSTANCE


def _prepare(image: np.ndarray):
    arr = np.asarray(image)
    if arr.dtype != np.uint8:
        raise ValueError("AGM-L2 accepts only uint8 samples; convert explicitly before encoding")
    if arr.ndim == 2:
        h, w = arr.shape
        ch = 1
    elif arr.ndim == 3 and arr.shape[2] in (3, 4):
        h, w, ch = arr.shape
    else:
        raise ValueError("Expected grayscale (H,W), RGB (H,W,3), or RGBA (H,W,4) uint8 pixels")
    if w < 1 or h < 1 or w > 0xFFFFFFFF or h > 0xFFFFFFFF:
        raise ValueError("Invalid image dimensions")
    arr = np.ascontiguousarray(arr)
    return arr, int(w), int(h), int(ch)


def encode(image: np.ndarray, *, tile=(128, 128), level: int = 1, threads: int = 0) -> bytes:
    """Encode a grayscale, RGB, or RGBA uint8 array to a lossless AGM-L2 bitstream."""
    arr, w, h, ch = _prepare(image)
    if len(tile) != 2:
        raise ValueError("tile must be a (width, height) pair")
    tw, th = map(int, tile)
    lib = _load()
    bound = lib.lib.agm_v2_bound(w, h, ch, tw, th)
    if not bound:
        raise ValueError("Image/tile dimensions exceed AGM-L2 limits")
    out = np.empty(bound, dtype=np.uint8)
    out_size = ctypes.c_size_t()
    status = lib.lib.agm_v2_encode(
        arr.ctypes.data_as(ctypes.POINTER(ctypes.c_uint8)), arr.nbytes,
        w, h, ch, tw, th, int(level), int(threads),
        out.ctypes.data_as(ctypes.POINTER(ctypes.c_uint8)), out.size, ctypes.byref(out_size),
    )
    lib.check(status)
    return out[:out_size.value].tobytes()


def encode_reftile(image: np.ndarray, *, tile=(128, 128), threads: int = 0) -> bytes:
    """Encode RefTile losslessly; AGM-L2 2.3ex adaptively routes eligible RGB inputs."""
    arr, w, h, ch = _prepare(image)
    if len(tile) != 2:
        raise ValueError("tile must be a (width, height) pair")
    tw, th = map(int, tile)
    lib = _load()
    bound = lib.lib.agm_v2_bound(w, h, ch, tw, th)
    if not bound:
        raise ValueError("Image/tile dimensions exceed AGM-L2 limits")
    out = np.empty(bound, dtype=np.uint8)
    out_size = ctypes.c_size_t()
    status = lib.lib.agm_v2_encode_reftile(
        arr.ctypes.data_as(ctypes.POINTER(ctypes.c_uint8)), arr.nbytes,
        w, h, ch, tw, th, int(threads),
        out.ctypes.data_as(ctypes.POINTER(ctypes.c_uint8)), out.size, ctypes.byref(out_size),
    )
    lib.check(status)
    return out[:out_size.value].tobytes()


def encode_reftile_ex(image: np.ndarray, *, tile=(128, 128), threads: int = 0) -> bytes:
    """Explicit AGM-L2 2.3ex adaptive RefTile entry point.

    AGM-L2 2.3ex's normal multi-tile RGB path uses the same selector: low-texture
    images stay one tile, near-random data uses raw storage, and the middle band
    may use multi-tile prior-10 wavefront coding. The entropy thresholds remain
    experimental; validate size and speed on the target corpus.
    """
    arr, w, h, ch = _prepare(image)
    if len(tile) != 2:
        raise ValueError("tile must be a (width, height) pair")
    tw, th = map(int, tile)
    lib = _load()
    bound = lib.lib.agm_v2_bound(w, h, ch, tw, th)
    if not bound:
        raise ValueError("Image/tile dimensions exceed AGM-L2 limits")
    out = np.empty(bound, dtype=np.uint8)
    out_size = ctypes.c_size_t()
    status = lib.lib.agm_v2_encode_reftile_ex(
        arr.ctypes.data_as(ctypes.POINTER(ctypes.c_uint8)), arr.nbytes,
        w, h, ch, tw, th, int(threads),
        out.ctypes.data_as(ctypes.POINTER(ctypes.c_uint8)), out.size, ctypes.byref(out_size),
    )
    lib.check(status)
    return out[:out_size.value].tobytes()


def get_info(data: bytes) -> Dict[str, Union[int, str]]:
    """Validate the AGM-L2 header/directory and return basic metadata."""
    lib = _load()
    raw = bytes(data)
    buf = ctypes.cast(ctypes.c_char_p(raw), ctypes.POINTER(ctypes.c_uint8))
    w, h, ch = ctypes.c_uint32(), ctypes.c_uint32(), ctypes.c_uint8()
    tw, th, count, fsize = ctypes.c_uint32(), ctypes.c_uint32(), ctypes.c_uint32(), ctypes.c_uint64()
    status = lib.lib.agm_v2_read_info(buf, len(raw), ctypes.byref(w), ctypes.byref(h),
        ctypes.byref(ch), ctypes.byref(tw), ctypes.byref(th), ctypes.byref(count), ctypes.byref(fsize))
    lib.check(status)
    return {"magic": "AGM2", "version": f"2.{raw[5]}", "mode": "lossless",
            "width": w.value, "height": h.value, "channels": ch.value,
            "tile_width": tw.value, "tile_height": th.value,
            "tile_count": count.value, "file_size": fsize.value}


def decode(data: bytes, *, threads: int = 0) -> np.ndarray:
    """Decode and checksum-verify an AGM-L2 image."""
    raw = bytes(data)
    info = get_info(raw)
    if int(info["width"]) * int(info["height"]) > MAX_DECODE_PIXELS:
        raise ValueError(f"Image exceeds the Python decoder limit of {MAX_DECODE_PIXELS:,} pixels")
    shape = (info["height"], info["width"]) if info["channels"] == 1 else (
        info["height"], info["width"], info["channels"])
    out = np.empty(shape, dtype=np.uint8)
    lib = _load()
    src = ctypes.cast(ctypes.c_char_p(raw), ctypes.POINTER(ctypes.c_uint8))
    status = lib.lib.agm_v2_decode(src, len(raw),
        out.ctypes.data_as(ctypes.POINTER(ctypes.c_uint8)), out.nbytes, int(threads))
    lib.check(status)
    return out


def encode_file(src: Union[str, Path], dst: Union[str, Path], *, tile=(128,128), level=1, threads=0, codec="zlib"):
    im = Image.open(src)
    if im.mode in ("1", "L", "I;16", "I"):
        im = im.convert("L")
    elif "A" in im.getbands() or "transparency" in im.info:
        im = im.convert("RGBA")
    else:
        im = im.convert("RGB")
    arr = np.asarray(im, dtype=np.uint8)
    if codec == "reftile":
        payload = encode_reftile(arr, tile=tile, threads=threads)
    elif codec == "reftile-ex":
        payload = encode_reftile_ex(arr, tile=tile, threads=threads)
    elif codec == "zlib":
        payload = encode(arr, tile=tile, level=level, threads=threads)
    else:
        raise ValueError("codec must be 'zlib', 'reftile', or experimental 'reftile-ex'")
    Path(dst).write_bytes(payload)
    return len(payload)


def decode_file(src: Union[str, Path], dst: Union[str, Path], *, threads=0):
    arr = decode(Path(src).read_bytes(), threads=threads)
    Image.fromarray(arr).save(dst)
    return arr


def _main():
    parser = argparse.ArgumentParser(description="AGM-L2 2.3ex lossless image codec")
    subs = parser.add_subparsers(dest="cmd", required=True)
    pe = subs.add_parser("encode", help="encode an image to AGM-L2")
    pe.add_argument("input"); pe.add_argument("output")
    pe.add_argument("--tile", type=int, default=128, help="square tile side in pixels")
    pe.add_argument("--level", type=int, choices=range(10), default=1, help="zlib effort, 0 disables compression")
    pe.add_argument("--threads", type=int, default=0, help="OpenMP threads; 0 uses runtime default")
    pe.add_argument("--codec", choices=("zlib", "reftile", "reftile-ex"), default="zlib",
                    help="zlib, RefTile, or experimental AGM-L2 2.3ex hybrid wavefront tiles")
    pd = subs.add_parser("decode", help="decode AGM-L2 to an image")
    pd.add_argument("input"); pd.add_argument("output"); pd.add_argument("--threads", type=int, default=0)
    pi = subs.add_parser("info", help="validate and inspect AGM-L2 stream metadata")
    pi.add_argument("input")
    args = parser.parse_args()
    if args.cmd == "encode":
        size = encode_file(args.input, args.output, tile=(args.tile,args.tile), level=args.level,
                           threads=args.threads, codec=args.codec)
        print(f"Encoded {args.input} -> {args.output} [AGM-L2 2.3ex {args.codec} lossless]: {size:,} bytes")
    elif args.cmd == "decode":
        arr = decode_file(args.input, args.output, threads=args.threads)
        print(f"Decoded {args.input} -> {args.output} ({arr.shape[1]}x{arr.shape[0]})")
    else:
        print(get_info(Path(args.input).read_bytes()))

if __name__ == "__main__":
    _main()
