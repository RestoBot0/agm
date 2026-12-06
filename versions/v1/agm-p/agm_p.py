#!/usr/bin/env python3
"""AGM-P V1 lossy wavelet codec SDK/CLI and PNG preconditioners."""

import argparse
import ctypes
import struct
import subprocess
import zlib
from pathlib import Path
from typing import Union

import numpy as np
from PIL import Image

_DIR = Path(__file__).resolve().parent
_LIB_PATH = _DIR / "libagm_p.so"
_C_PATH = _DIR / "agm_codec.c"
_H_PATH = _DIR / "agm_codec.h"

MAX_DECODE_PIXELS = 100_000_000


def _needs_build() -> bool:
    if not _LIB_PATH.exists():
        return True
    lib_mtime = _LIB_PATH.stat().st_mtime
    return any(p.exists() and p.stat().st_mtime > lib_mtime for p in (_C_PATH, _H_PATH))


if _needs_build():
    subprocess.check_call(["make", "-s", "-C", str(_DIR)])
_lib = ctypes.CDLL(str(_LIB_PATH))
_lib.agm_p_encode.argtypes = [ctypes.c_void_p, ctypes.c_int, ctypes.c_int,
                              ctypes.c_int, ctypes.c_int, ctypes.c_void_p,
                              ctypes.c_size_t]
_lib.agm_p_encode.restype = ctypes.c_size_t
_lib.agm_p_decode.argtypes = [ctypes.c_void_p, ctypes.c_size_t, ctypes.c_void_p]
_lib.agm_p_decode.restype = ctypes.c_int
_lib.agm_p_lattice_png_scanlines.argtypes = [
    ctypes.c_void_p, ctypes.c_int, ctypes.c_int, ctypes.c_int, ctypes.c_int,
    ctypes.c_void_p, ctypes.c_void_p]
_lib.agm_p_lattice_png_scanlines.restype = None
_lib.agm_p_manifold_png_engine.argtypes = [
    ctypes.c_void_p, ctypes.c_int, ctypes.c_int, ctypes.c_int, ctypes.c_int,
    ctypes.c_void_p, ctypes.c_void_p]
_lib.agm_p_manifold_png_engine.restype = None


def _prepare(img: np.ndarray):
    arr = np.asarray(img)
    if arr.dtype != np.uint8:
        raise ValueError("AGM-P V1 accepts uint8 samples only; convert explicitly before encoding")
    if arr.ndim == 2:
        h, w = arr.shape
        ch = 1
    elif arr.ndim == 3 and arr.shape[2] in (1, 3, 4):
        h, w, ch = arr.shape
        if ch == 4:
            arr, ch = np.ascontiguousarray(arr[:, :, :3]), 3
        elif ch == 1:
            arr = np.ascontiguousarray(arr[:, :, 0])
    else:
        raise ValueError(f"Unsupported image shape: {arr.shape}")
    if not (1 <= w <= 65535 and 1 <= h <= 65535):
        raise ValueError("AGM-P V1 dimensions must be between 1 and 65,535 pixels per side")
    return np.ascontiguousarray(arr), int(w), int(h), int(ch)


def get_info(data: bytes) -> dict:
    raw = bytes(data)
    if len(raw) < 15 or raw[:4] != b"AGMP":
        raise ValueError("Expected a complete AGM-P V1 AGMP header and payload (>= 15 bytes)")
    w = (raw[4] << 8) | raw[5]
    h = (raw[6] << 8) | raw[7]
    ch = raw[8]
    if w < 1 or h < 1 or ch not in (1, 3):
        raise ValueError(f"Invalid AGMP dimensions or channel count: {w}x{h}x{ch}")
    if not (1 <= int(raw[9]) <= 99) or int(raw[10]) not in (0, 1):
        raise ValueError(f"Invalid AGMP quality/subsampling: q={raw[9]}, sub_chroma={raw[10]}")
    return {"magic": "AGMP", "mode": "lossy",
            "width": w, "height": h,
            "channels": ch, "quality": int(raw[9]),
            "sub_chroma": int(raw[10]), "header_bytes": 11}


def encode(img: np.ndarray, quality: int = 85) -> bytes:
    """Encode a uint8 grayscale or RGB image to AGMP (quality 1..99)."""
    arr, w, h, ch = _prepare(img)
    q = max(1, min(99, int(quality)))
    raw_bytes = w * h * ch
    for mult in (2, 16):
        cap = raw_bytes * mult + 65536
        out = np.empty(cap, dtype=np.uint8)
        size = _lib.agm_p_encode(arr.ctypes.data, w, h, ch, q, out.ctypes.data, cap)
        if size:
            return out[:size].tobytes()
    raise RuntimeError("agm_p_encode failed")


def decode(data: bytes) -> np.ndarray:
    """Decode an AGMP stream to uint8 pixels."""
    info = get_info(data)
    w, h, ch = info["width"], info["height"], info["channels"]
    if w * h > MAX_DECODE_PIXELS:
        raise ValueError(f"Image exceeds the Python decoder limit of {MAX_DECODE_PIXELS:,} pixels")
    shape = (h, w) if ch == 1 else (h, w, ch)
    out = np.empty(shape, dtype=np.uint8)
    src = np.frombuffer(data, dtype=np.uint8)
    rc = _lib.agm_p_decode(src.ctypes.data, len(data), out.ctypes.data)
    if rc != 0:
        raise RuntimeError(f"agm_p_decode failed with status {rc}")
    return out


def _png_chunk(kind: bytes, payload: bytes) -> bytes:
    crc = zlib.crc32(payload, zlib.crc32(kind)) & 0xFFFFFFFF
    return struct.pack(">I", len(payload)) + kind + payload + struct.pack(">I", crc)


def _pack_png(scanlines: bytes, width: int, height: int, channels: int) -> bytes:
    color_type = 2 if channels == 3 else 0
    ihdr = struct.pack(">IIBBBBB", width, height, 8, color_type, 0, 0, 0)
    candidates = []
    for strategy in (zlib.Z_DEFAULT_STRATEGY, zlib.Z_FILTERED):
        obj = zlib.compressobj(9, zlib.DEFLATED, 15, 9, strategy)
        candidates.append(obj.compress(scanlines) + obj.flush())
    compressed = min(candidates, key=len)
    return (b"\x89PNG\r\n\x1a\n" + _png_chunk(b"IHDR", ihdr)
            + _png_chunk(b"IDAT", compressed) + _png_chunk(b"IEND", b""))


def compress_png_lattice(img: np.ndarray, max_delta: int = 1):
    """Create a PNG via AGM-P's quotient-lattice preconditioner; returns (png, reconstruction)."""
    arr, w, h, ch = _prepare(img)
    delta = max(0, min(16, int(max_delta)))
    scan = np.empty(h * (w * ch + 1), dtype=np.uint8)
    rec = np.empty_like(arr)
    _lib.agm_p_lattice_png_scanlines(arr.ctypes.data, w, h, ch, delta,
                                     scan.ctypes.data, rec.ctypes.data)
    return _pack_png(scan.tobytes(), w, h, ch), rec


def compress_png_manifold(img: np.ndarray, quality: int = 90):
    """Create a PNG through the AGM-P geodesic-manifold preconditioner."""
    arr, w, h, ch = _prepare(img)
    q = max(1, min(99, int(quality)))
    scan = np.empty(h * (w * ch + 1), dtype=np.uint8)
    rec = np.empty_like(arr)
    _lib.agm_p_manifold_png_engine(arr.ctypes.data, w, h, ch, q,
                                   rec.ctypes.data, scan.ctypes.data)
    return _pack_png(scan.tobytes(), w, h, ch), rec


def encode_file(input_path: Union[str, Path], output_path: Union[str, Path], quality: int = 85):
    image = Image.open(input_path)
    image = image.convert("L" if image.mode == "L" else "RGB")
    data = encode(np.asarray(image, dtype=np.uint8), quality)
    Path(output_path).write_bytes(data)
    return len(data)


def decode_file(input_path: Union[str, Path], output_path: Union[str, Path]):
    image = decode(Path(input_path).read_bytes())
    Image.fromarray(image).save(output_path)
    return image


def _main():
    parser = argparse.ArgumentParser(description="AGM-P V1 perceptual wavelet codec")
    sub = parser.add_subparsers(dest="command", required=True)
    enc = sub.add_parser("encode")
    enc.add_argument("input")
    enc.add_argument("output")
    enc.add_argument("-q", "--quality", type=int, default=85)
    dec = sub.add_parser("decode")
    dec.add_argument("input")
    dec.add_argument("output")
    info_parser = sub.add_parser("info")
    info_parser.add_argument("input")
    args = parser.parse_args()
    if args.command == "encode":
        if not (1 <= args.quality <= 99):
            parser.error("--quality must be in 1..99 (AGM-P V1 is lossy; use versions/v1/unified or versions/v2/agm-l for lossless)")
        size = encode_file(args.input, args.output, args.quality)
        print(f"Encoded {args.input} -> {args.output} [AGM-P V1 q={args.quality}]: {size:,} bytes")
    elif args.command == "decode":
        image = decode_file(args.input, args.output)
        print(f"Decoded {args.input} -> {args.output} ({image.shape[1]}x{image.shape[0]})")
    else:
        data = Path(args.input).read_bytes()
        print(f"File: {args.input} ({len(data):,} bytes) -> {get_info(data)}")


if __name__ == "__main__":
    _main()
