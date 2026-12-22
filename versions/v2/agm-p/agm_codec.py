#!/usr/bin/env python3
"""
AGM (Anisotropic Geodesic Manifold) Native Image Codec — Python SDK & CLI
=========================================================================
Provides the Python SDK and CLI for AGM-P2 perceptual lossy encoding and the
AGM-L lossless mode. The P2 encoder preserves legacy AGM-P bytes unchanged when
its sparse-edge refinement is not selected; selected edge streams use a versioned
wrapper so their decoder reconstruction rules are explicit.

Native `.agm` Binary Format:
  1. `AGM-L` (Lossless):
     - `AGML`: original 9-byte grayscale/RGB range-coded stream.
     - `AGL2`: experimental RGBA bundle of lossless AGM-L RGB and alpha streams,
       created by the animation tooling and readable by the Python/C general decoders.

  2. Lossy quality 1..99: the P2 encoder may pass through a legacy `AGMP`
     stream byte-for-byte, emit compact `AGP2` version 2 for exact flat colors,
     or emit a 24-byte version-1 wrapper for selected sparse, axis-aligned edges.
     Version 1 stores payload lengths and CRC-32 checksums; RGBA alpha is AGM-L.
     AGM-L (`AGML`), legacy AGM-P (`AGMP`), and AGM-P2 (`AGP2`) remain readable.
"""

import argparse
import binascii
import ctypes
import io
import os
import struct
import subprocess
import sys
import zlib
from pathlib import Path
from typing import Dict, Tuple, Union

import numpy as np
from PIL import Image

_DIR = Path(__file__).resolve().parent
_LIB_PATH = _DIR / "libagm_p2.so"
_C_PATH = _DIR / "agm_codec.c"
_H_PATH = _DIR / "agm_codec.h"


def _needs_build() -> bool:
    if not _LIB_PATH.exists():
        return True
    lib_mtime = _LIB_PATH.stat().st_mtime
    return any(p.exists() and p.stat().st_mtime > lib_mtime for p in (_C_PATH, _H_PATH))


if _needs_build() and _C_PATH.exists():
    if (_DIR / "Makefile").exists():
        subprocess.check_call(["make", "-s", "-C", str(_DIR), f"OPENMP={os.environ.get('OPENMP', '1')}"])
    else:
        subprocess.check_call([
            os.environ.get("CC", "cc"), "-O3", "-std=c99", "-shared", "-fPIC",
            str(_C_PATH), "-lm", "-o", str(_LIB_PATH),
        ])

if not _LIB_PATH.exists():
    raise RuntimeError(f"Shared library not found at {_LIB_PATH}")

_lib = ctypes.CDLL(str(_LIB_PATH))

_lib.agm_encode.argtypes = [
    ctypes.c_void_p, ctypes.c_int, ctypes.c_int, ctypes.c_int,
    ctypes.c_int, ctypes.c_void_p, ctypes.c_size_t,
]
_lib.agm_encode.restype = ctypes.c_size_t

_lib.agm_decode.argtypes = [
    ctypes.c_void_p, ctypes.c_size_t, ctypes.c_void_p,
    ctypes.POINTER(ctypes.c_int), ctypes.POINTER(ctypes.c_int), ctypes.POINTER(ctypes.c_int),
]
_lib.agm_decode.restype = ctypes.c_int

_lib.agm_encode_lossless.argtypes = [
    ctypes.c_void_p, ctypes.c_int, ctypes.c_int, ctypes.c_int,
    ctypes.c_void_p, ctypes.c_size_t,
]
_lib.agm_encode_lossless.restype = ctypes.c_size_t

_lib.agm_decode_lossless.argtypes = [ctypes.c_void_p, ctypes.c_size_t, ctypes.c_void_p]
_lib.agm_decode_lossless.restype = ctypes.c_int

_lib.agm_encode_lossy.argtypes = [
    ctypes.c_void_p, ctypes.c_int, ctypes.c_int, ctypes.c_int,
    ctypes.c_int, ctypes.c_void_p, ctypes.c_size_t,
]
_lib.agm_encode_lossy.restype = ctypes.c_size_t

_lib.agm_encode_p2.argtypes = [
    ctypes.c_void_p, ctypes.c_int, ctypes.c_int, ctypes.c_int,
    ctypes.c_int, ctypes.c_void_p, ctypes.c_size_t,
]
_lib.agm_encode_p2.restype = ctypes.c_size_t

_lib.agm_decode_p2.argtypes = [ctypes.c_void_p, ctypes.c_size_t, ctypes.c_void_p]
_lib.agm_decode_p2.restype = ctypes.c_int

_lib.agm_decode_lossy.argtypes = [ctypes.c_void_p, ctypes.c_size_t, ctypes.c_void_p]
_lib.agm_decode_lossy.restype = ctypes.c_int

_lib.agm_manifold_png_engine.argtypes = [
    ctypes.c_void_p, ctypes.c_int, ctypes.c_int, ctypes.c_int,
    ctypes.c_int, ctypes.c_void_p, ctypes.c_void_p,
]
_lib.agm_manifold_png_engine.restype = None

_lib.agm_lattice_png_scanlines.argtypes = [
    ctypes.c_void_p, ctypes.c_int, ctypes.c_int, ctypes.c_int,
    ctypes.c_int, ctypes.c_void_p, ctypes.c_void_p,
]
_lib.agm_lattice_png_scanlines.restype = None


def _prepare_array(img: np.ndarray) -> Tuple[np.ndarray, int, int, int]:
    arr = np.asarray(img)
    if arr.dtype != np.uint8:
        raise ValueError("AGM-P2 accepts uint8 samples only; convert explicitly before encoding")
    if arr.ndim == 2:
        h, w = arr.shape
        ch = 1
    elif arr.ndim == 3:
        h, w, ch = arr.shape
        if ch == 1:
            arr = arr[:, :, 0]
        elif ch not in (3, 4):
            raise ValueError("Expected grayscale, RGB, or RGBA uint8 samples")
    else:
        raise ValueError(f"Unsupported image shape: {arr.shape}")
    if not (1 <= w <= 65535 and 1 <= h <= 65535):
        raise ValueError("AGM-P2 dimensions must be between 1 and 65,535 pixels per side")
    return np.ascontiguousarray(arr), int(w), int(h), int(ch)


def get_info(agm_bytes: bytes) -> Dict[str, Union[int, str]]:
    """Parse AGM-L, legacy AGM-P, or versioned AGM-P2 metadata."""
    raw = bytes(agm_bytes)
    if raw[:4] == b"AGL2":
        header_bytes = 32
        if len(raw) < header_bytes:
            raise ValueError("Truncated AGM-L RGBA header")
        (magic, version, channels, reserved, width, height, color_size, alpha_size,
         color_crc, alpha_crc) = struct.unpack(">4sBBHIIIIII", raw[:header_bytes])
        if magic != b"AGL2" or version != 1 or channels != 4 or reserved != 0:
            raise ValueError("Invalid or unsupported AGM-L RGBA header")
        if not width or not height or width > 65535 or height > 65535:
            raise ValueError("AGM-L RGBA dimensions are invalid")
        if header_bytes + color_size + alpha_size != len(raw):
            raise ValueError("AGM-L RGBA payload length mismatch")
        color = raw[header_bytes:header_bytes + color_size]
        alpha = raw[header_bytes + color_size:]
        if (zlib.crc32(color) & 0xFFFFFFFF) != color_crc or \
           (zlib.crc32(alpha) & 0xFFFFFFFF) != alpha_crc:
            raise ValueError("AGM-L RGBA checksum mismatch")
        color_info = get_info(color)
        alpha_info = get_info(alpha)
        if (color_info.get("magic") != "AGML" or color_info.get("channels") != 3 or
                color_info.get("width") != width or color_info.get("height") != height or
                alpha_info.get("magic") != "AGML" or alpha_info.get("channels") != 1 or
                alpha_info.get("width") != width or alpha_info.get("height") != height):
            raise ValueError("AGM-L RGBA component metadata mismatch")
        return {"magic": "AGL2", "mode": "lossless", "codec": "AGM-L RGBA",
                "version": "L2-RGBA.1", "width": width, "height": height,
                "channels": 4, "quality": 100, "header_bytes": header_bytes,
                "color_payload_bytes": color_size, "alpha_payload_bytes": alpha_size}
    if raw[:4] == b"AGP2":
        if len(raw) >= 5 and raw[4] == 2:
            if len(raw) < 15 or not (1 <= raw[5] <= 99) or raw[6] not in (1, 3, 4) or raw[7] != 1:
                raise ValueError("Invalid AGM-P2 compact-flat header")
            channels = int(raw[6])
            expected = 14 + channels
            if len(raw) != expected:
                raise ValueError("AGM-P2 compact-flat payload length mismatch")
            stored_crc = struct.unpack(">H", raw[-2:])[0]
            if binascii.crc_hqx(raw[:-2], 0xFFFF) != stored_crc:
                raise ValueError("AGM-P2 compact-flat checksum mismatch")
            width, height = struct.unpack(">HH", raw[8:12])
            if not width or not height:
                raise ValueError("AGM-P2 dimensions are invalid")
            return {"magic": "AGP2", "mode": "lossy", "codec": "AGM-P2",
                    "version": "P2.2", "width": width, "height": height,
                    "channels": channels, "quality": int(raw[5]),
                    "payload_quality": int(raw[5]), "refinement_mode": "constant",
                    "header_bytes": expected, "color_payload_bytes": 0,
                    "alpha_payload_bytes": 0}
        if len(raw) < 24 or raw[4] != 1 or not (1 <= raw[5] <= 99) or raw[6] not in (1, 3, 4) or raw[7] > 9:
            raise ValueError("Invalid or unsupported AGM-P2 header")
        color_size = struct.unpack(">I", raw[8:12])[0]
        alpha_size = struct.unpack(">I", raw[12:16])[0]
        color_crc = struct.unpack(">I", raw[16:20])[0]
        alpha_crc = struct.unpack(">I", raw[20:24])[0]
        if 24 + color_size + alpha_size != len(raw):
            raise ValueError("AGM-P2 payload length mismatch")
        color = raw[24:24 + color_size]
        alpha = raw[24 + color_size:]
        if (zlib.crc32(color) & 0xFFFFFFFF) != color_crc:
            raise ValueError("AGM-P2 color payload checksum mismatch")
        target_quality = int(raw[5])
        payload_quality = int(color[9]) if len(color) > 9 else 0
        if raw[7] in (8, 9):
            minimum_payload_quality = target_quality - ((100 - target_quality) ** 2 + 99) // 100
            quality_valid = minimum_payload_quality <= payload_quality <= target_quality
        else:
            quality_valid = payload_quality == target_quality
        if len(color) < 11 or color[:4] != b"AGMP" or not quality_valid:
            raise ValueError("AGM-P2 color payload/header mismatch")
        if raw[6] == 4:
            if not alpha or alpha[:4] != b"AGML" or (zlib.crc32(alpha) & 0xFFFFFFFF) != alpha_crc:
                raise ValueError("AGM-P2 alpha payload is missing or invalid")
        elif alpha_size or alpha_crc:
            raise ValueError("Unexpected AGM-P2 alpha payload")
        info = get_info(color)
        if not (1 <= int(info["width"]) <= 65535 and 1 <= int(info["height"]) <= 65535):
            raise ValueError("AGM-P2 dimensions are invalid")
        if raw[6] == 4 and (info["channels"] != 3 or alpha[8] != 1 or
                            alpha[4:8] != color[4:8]):
            raise ValueError("AGM-P2 channel metadata mismatch")
        info.update({
            "magic": "AGP2", "mode": "lossy", "codec": "AGM-P2",
            "version": "P2.1", "channels": int(raw[6]),
            "quality": int(raw[5]), "payload_quality": int(color[9]),
            "refinement_mode": int(raw[7]), "header_bytes": 24, "color_payload_bytes": color_size,
            "alpha_payload_bytes": alpha_size,
        })
        return info
    if len(raw) < 9 or raw[:3] != b"AGM":
        raise ValueError("Not a valid AGM stream")
    magic = raw[:4].decode("ascii", errors="replace")
    w = (raw[4] << 8) | raw[5]
    h = (raw[6] << 8) | raw[7]
    ch = raw[8]
    if w < 1 or h < 1 or ch not in (1, 3):
        raise ValueError(f"Invalid AGM header dimensions/channels: {w}x{h}x{ch}")
    if magic == "AGML":
        if len(raw) < 13:
            raise ValueError("Truncated AGML stream (missing range-coder payload)")
        return {"magic": "AGML", "mode": "lossless", "width": w,
                "height": h, "channels": ch, "quality": 100, "header_bytes": 9}
    if magic == "AGMP":
        if len(raw) < 15:
            raise ValueError("Truncated legacy AGM-P header or range-coder payload")
        if not (1 <= int(raw[9]) <= 99) or int(raw[10]) not in (0, 1):
            raise ValueError(f"Invalid AGMP quality/subsampling: q={raw[9]}, sub_chroma={raw[10]}")
        return {"magic": "AGMP", "mode": "lossy", "codec": "AGM-P v1",
                "width": w, "height": h, "channels": ch,
                "quality": int(raw[9]), "sub_chroma": int(raw[10]), "header_bytes": 11}
    raise ValueError(f"Unknown AGM stream signature: {magic}")


def _encode_with_growth(c_fn, arr: np.ndarray, w: int, h: int, ch: int, *extra: int) -> bytes:
    raw_bytes = w * h * ch
    for mult in (2, 16):
        cap = raw_bytes * mult + 131072
        out = np.empty(cap, dtype=np.uint8)
        sz = c_fn(
            arr.ctypes.data_as(ctypes.c_void_p), w, h, ch, *extra,
            out.ctypes.data_as(ctypes.c_void_p), cap,
        )
        if sz:
            return out[:sz].tobytes()
    raise RuntimeError(f"{getattr(c_fn, '__name__', 'AGM-P2 encode')} failed")


def encode_lossless(img: np.ndarray) -> bytes:
    """Encodes an image into a bit-exact lossless `AGML` (.agm) bitstream."""
    arr, w, h, ch = _prepare_array(img)
    if ch == 4:
        raise ValueError(
            "AGM-P2 quality=100 (AGML) supports grayscale/RGB only; use versions/v2/agm-l "
            "(AGM-L V2) for lossless RGBA, or quality 1..99 for lossy RGBA with exact alpha"
        )
    return _encode_with_growth(_lib.agm_encode_lossless, arr, w, h, ch)


def encode_lossy(img: np.ndarray, quality: int = 85) -> bytes:
    """Encode via P2; flat colors/selected edges may yield AGP2, otherwise AGM-P can pass through."""
    arr, w, h, ch = _prepare_array(img)
    q = max(1, min(99, int(quality)))
    return _encode_with_growth(_lib.agm_encode_p2, arr, w, h, ch, q)


def encode(img: np.ndarray, quality: int = 100) -> bytes:
    """
    Unified Native `.agm` encoder:
      - quality >= 100 -> `AGM-L` (Mathematically Bit-Exact Lossless `.agm`)
      - quality 1..99  -> P2 selection: unchanged AGM-P pass-through or AGP2 edge refinement
    """
    if int(quality) >= 100:
        return encode_lossless(img)
    return encode_lossy(img, quality=int(quality))


MAX_DECODE_PIXELS = 100_000_000


def decode(data: bytes) -> np.ndarray:
    """Decode AGM-L, AGM-L RGBA, legacy AGM-P, or versioned AGM-P2 bytes."""
    if data[:8] == b"\x89PNG\r\n\x1a\n" or data[:4] == b"RIFF" or data[:2] == b"\xff\xd8":
        return np.array(Image.open(io.BytesIO(data)))
    if data[:4] == b"AGL2":
        info = get_info(data)
        header_bytes = int(info["header_bytes"])
        color_size = int(info["color_payload_bytes"])
        color = decode(data[header_bytes:header_bytes + color_size])
        alpha = decode(data[header_bytes + color_size:])
        return np.dstack((color, alpha))
    info = get_info(data)
    w, h, ch = info["width"], info["height"], info["channels"]
    if w * h > MAX_DECODE_PIXELS:
        raise ValueError(f"Image exceeds the Python decoder limit of {MAX_DECODE_PIXELS:,} pixels")
    shape = (h, w) if ch == 1 else (h, w, ch)
    out = np.empty(shape, dtype=np.uint8)
    buf = np.frombuffer(data, dtype=np.uint8)
    cw, ch_out, cch = ctypes.c_int(), ctypes.c_int(), ctypes.c_int()
    rc = _lib.agm_decode(
        buf.ctypes.data_as(ctypes.c_void_p), len(data),
        out.ctypes.data_as(ctypes.c_void_p),
        ctypes.byref(cw), ctypes.byref(ch_out), ctypes.byref(cch),
    )
    if rc != 0:
        raise RuntimeError(f"agm_decode failed with status {rc} (invalid or truncated stream)")
    if (cw.value, ch_out.value, cch.value) != (w, h, ch):
        raise RuntimeError("agm_decode returned inconsistent image dimensions")
    return out


decode_lossless = decode
decode_lossy = decode


def encode_file(input_path: Union[str, Path], output_path: Union[str, Path], quality: int = 100) -> int:
    """Reads an image file (PNG/JPG/WebP) and writes a Native `.agm` file."""
    im = Image.open(input_path)
    if im.mode in ("1", "L", "I;16", "I"):
        im = im.convert("L")
    elif "A" in im.getbands() or "transparency" in im.info:
        im = im.convert("RGBA")
    else:
        im = im.convert("RGB")
    arr = np.array(im, dtype=np.uint8)
    agm_bytes = encode(arr, quality=quality)
    Path(output_path).write_bytes(agm_bytes)
    return len(agm_bytes)


def decode_file(input_path: Union[str, Path], output_path: Union[str, Path]) -> np.ndarray:
    """Reads a Native `.agm` file and saves the reconstructed image (e.g. `.png`)."""
    raw = Path(input_path).read_bytes()
    arr = decode(raw)
    Image.fromarray(arr).save(output_path)
    return arr


def _make_png_chunk(chunk_type: bytes, data: bytes) -> bytes:
    crc = zlib.crc32(chunk_type)
    crc = zlib.crc32(data, crc) & 0xFFFFFFFF
    return struct.pack(">I", len(data)) + chunk_type + data + struct.pack(">I", crc)


def _pack_standard_png(scanlines: bytes, w: int, h: int, channels: int) -> bytes:
    color_type = 2 if channels == 3 else 0
    ihdr = struct.pack(">IIBBBBB", w, h, 8, color_type, 0, 0, 0)
    best_idat = None
    for strat in (zlib.Z_DEFAULT_STRATEGY, zlib.Z_FILTERED):
        comp = zlib.compressobj(level=9, method=zlib.DEFLATED, wbits=15, memLevel=9, strategy=strat)
        idat = comp.compress(scanlines) + comp.flush()
        if best_idat is None or len(idat) < len(best_idat):
            best_idat = idat
    return (
        b"\x89PNG\r\n\x1a\n"
        + _make_png_chunk(b"IHDR", ihdr)
        + _make_png_chunk(b"IDAT", best_idat)
        + _make_png_chunk(b"IEND", b"")
    )


def compress_universal(
    img: np.ndarray,
    fmt: str = "agm",
    tier: str = "ultra",
) -> Tuple[bytes, np.ndarray, dict]:
    """
    Compresses `img` into either Native `.AGM` (`AGML` / `AGMP`) or standard `.PNG`, `.WEBP`, `.JPG`.
    """
    arr, w, h, ch = _prepare_array(img)
    fmt = fmt.lower().strip().lstrip(".")
    if fmt == "jpeg":
        fmt = "jpg"
    tier = tier.lower().strip()

    if fmt == "agm":
        agm_q_map = {"exact": 100, "ultra": 92, "high": 82, "max": 68}
        q = agm_q_map.get(tier, 100)
        out_bytes = encode(arr, quality=q)
        final_rec = arr.copy() if q >= 100 else decode(out_bytes)
        max_err = int(np.max(np.abs(arr.astype(np.int16) - final_rec.astype(np.int16))))
        engine_desc = (
            "Native AGM-L (Geodesic + Biharmonic + Bilateral Lifting + RLS + 64-bit Range Coder, Bit-Exact)"
            if q >= 100
            else f"Native AGM-P2 selection (AGM-P pass-through or sparse-edge refinement, q={q})"
        )
        return out_bytes, final_rec, {
            "format": "AGM",
            "tier": tier,
            "delta_lsb": max_err,
            "max_pixel_error": max_err,
            "engine": engine_desc,
        }

    tier_to_delta = {"exact": 0, "ultra": 1, "high": 2, "max": 4}
    delta = tier_to_delta.get(tier, 1)
    scanlines = np.empty(h * (w * ch + 1), dtype=np.uint8)
    rec = np.empty_like(arr)

    _lib.agm_lattice_png_scanlines(
        arr.ctypes.data_as(ctypes.c_void_p),
        w, h, ch, delta,
        scanlines.ctypes.data_as(ctypes.c_void_p),
        rec.ctypes.data_as(ctypes.c_void_p),
    )

    if fmt == "png":
        out_bytes = _pack_standard_png(scanlines.tobytes(), w, h, ch)
        final_rec = rec
        engine_desc = (
            f"Quotient-Lattice PNG (s={2*delta+1}, ±{delta} LSB max error)"
            if delta > 0
            else "Sliding-Window Shannon-Entropy Bit-Exact PNG (0 LSB error)"
        )
    elif fmt == "webp":
        pil_img = Image.fromarray(rec if ch == 3 else rec.reshape(h, w))
        buf = io.BytesIO()
        pil_img.save(buf, format="WEBP", lossless=True, quality=100, method=4)
        out_bytes = buf.getvalue()
        final_rec = rec
        engine_desc = f"Quotient-Lattice WebP-Lossless (s={2*delta+1}, ±{delta} LSB max error)"
    elif fmt == "jpg":
        jpg_q_map = {"exact": 98, "ultra": 92, "high": 85, "max": 75}
        jpg_q = jpg_q_map.get(tier, 90)
        pil_img = Image.fromarray(rec if ch == 3 else rec.reshape(h, w))
        buf = io.BytesIO()
        subsampling = 0 if tier in ("exact", "ultra") else 2
        pil_img.save(buf, format="JPEG", quality=jpg_q, optimize=True, subsampling=subsampling)
        out_bytes = buf.getvalue()
        dec_img = Image.open(io.BytesIO(out_bytes)).convert("RGB" if ch == 3 else "L")
        final_rec = np.ascontiguousarray(np.array(dec_img), dtype=np.uint8)
        engine_desc = f"Quotient-Lattice + Optimal Huffman JPEG (q={jpg_q})"
    else:
        raise ValueError(f"Unsupported format: {fmt}")

    max_err = int(np.max(np.abs(arr.astype(np.int16) - final_rec.astype(np.int16))))
    return out_bytes, final_rec, {
        "format": fmt.upper(),
        "tier": tier,
        "delta_lsb": delta,
        "max_pixel_error": max_err,
        "engine": engine_desc,
    }


def _main():
    parser = argparse.ArgumentParser(description="AGM Native Image Codec CLI (.agm)")
    sub = parser.add_subparsers(dest="cmd")

    p_enc = sub.add_parser("encode", help="Encode an image (PNG/JPG/WebP) to Native .agm")
    p_enc.add_argument("input", help="Input image path")
    p_enc.add_argument("output", help="Output .agm path")
    p_enc.add_argument("-q", "--quality", type=int, default=100, help="Quality: 100 = Bit-Exact Lossless (AGM-L); 1..99 = AGM-P2 selection with legacy pass-through or edge refinement")

    p_dec = sub.add_parser("decode", help="Decode a Native .agm file back to PNG/JPG/WebP")
    p_dec.add_argument("input", help="Input .agm path")
    p_dec.add_argument("output", help="Output image path (e.g. out.png)")

    p_info = sub.add_parser("info", help="Inspect header of a Native .agm file")
    p_info.add_argument("input", help="Input .agm path")

    args = parser.parse_args()
    if args.cmd == "encode":
        if not (1 <= args.quality <= 100):
            parser.error("--quality must be in 1..100 (100 = AGML lossless Gray/RGB, 1..99 = AGM-P2 selection)")
        sz = encode_file(args.input, args.output, quality=args.quality)
        mode_str = "AGM-L (Bit-Exact Lossless)" if args.quality == 100 else f"AGM-P2 selection (Lossy q={args.quality})"
        print(f"Encoded {args.input} -> {args.output} [{mode_str}]: {sz:,} bytes")
    elif args.cmd == "decode":
        arr = decode_file(args.input, args.output)
        print(f"Decoded {args.input} -> {args.output} ({arr.shape[1]}x{arr.shape[0]})")
    elif args.cmd == "info":
        raw = Path(args.input).read_bytes()
        info = get_info(raw)
        print(f"File: {args.input} ({len(raw):,} bytes) -> {info}")
    else:
        parser.print_help()


if __name__ == "__main__":
    _main()
