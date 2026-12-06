#!/usr/bin/env python3
"""Reproducible benchmark: AGM image formats V2 vs V1 (plus PNG / WebP / JPEG references).

Lossless:
  - AGM-L V1          (versions/v1/unified, "AGML" 9-byte header)
  - AGM-L V2 (2.3ex)  (versions/v2/agm-l,  "AGM2" v2.3 tiled container: zlib / RefTile / RefTile-EX)
  - Reference: PNG-9 (optimize=True), WebP-Lossless (quality=100, method=6)

Lossy:
  - AGM-P V1          (versions/v1/unified, "AGMP" 11-byte header)
  - AGM-P2 V2 cand.   (versions/v2/agm-p,  "AGP2" v1/v2 or byte-identical "AGMP" passthrough)
  - Standalone V1 P   (versions/v1/agm-p,  "AGMP" -- verified byte-identical to unified V1)
  - Reference: JPEG (optimize=True), WebP lossy (method=6), both at equal quality and at
    matched byte budgets (exact Pareto upper envelope over q=1..99 for AGM).

Note on naming: implementation "2.3ex" is the development revision of AGM-L that
publishes as **V2** (AGM-L2). This script reports it as "AGM-L V2 (2.3ex)".

Usage:
    python3 benchmarks/benchmark_v2_vs_v1.py
    python3 benchmarks/benchmark_v2_vs_v1.py --quick                  # fast CI smoke run
    python3 benchmarks/benchmark_v2_vs_v1.py --source-root /path/to/unmodified/AGM-Combined-2.3ex-repo
    python3 benchmarks/benchmark_v2_vs_v1.py --check-hashes benchmarks/results/baseline_unmodified.json
"""
from __future__ import annotations

import argparse
import csv
import hashlib
import importlib.util
import io
import json
import math
import os
import platform
import statistics
import subprocess
import sys
import time
from dataclasses import dataclass
from datetime import datetime, timezone
from pathlib import Path
from typing import Any, Callable

import numpy as np
from PIL import Image

REPO_ROOT = Path(__file__).resolve().parents[1]
DEFAULT_OUT = REPO_ROOT / "benchmarks"
MAIN_QUALITIES = (30, 50, 75, 85, 95)
RD_REFERENCE_QUALITIES = (75, 90)


# ---------------------------------------------------------------------------
# Module loading (V1, V2 AGM-L and V2 AGM-P all name their wrapper agm_codec.py)
# ---------------------------------------------------------------------------
def _run_make(directory: Path) -> None:
    openmp = os.environ.get("OPENMP", "1")
    subprocess.run(["make", "-s", f"OPENMP={openmp}"], cwd=directory, check=True)


def _load_module(name: str, path: Path, make_dir: Path | None = None, lib_name: str | None = None):
    if make_dir is not None and lib_name is not None and not (make_dir / lib_name).exists():
        _run_make(make_dir)
    spec = importlib.util.spec_from_file_location(name, path)
    if spec is None or spec.loader is None:
        raise ImportError(f"Cannot load {path}")
    mod = importlib.util.module_from_spec(spec)
    sys.modules[name] = mod
    spec.loader.exec_module(mod)
    return mod


@dataclass
class Codecs:
    v1: Any
    l2: Any
    p2: Any
    p1_standalone: Any


def load_codecs(root: Path) -> Codecs:
    v1_dir = root / "versions" / "v1" / "unified"
    l2_dir = root / "versions" / "v2" / "agm-l"
    p2_dir = root / "versions" / "v2" / "agm-p"
    p1s_dir = root / "versions" / "v1" / "agm-p"
    v1 = _load_module("bench_agm_v1", v1_dir / "agm_codec.py", v1_dir, "libagm.so")
    l2 = _load_module("bench_agm_v2_l", l2_dir / "agm_codec.py", l2_dir, "libagm_l2.so")
    p2 = _load_module("bench_agm_v2_p", p2_dir / "agm_codec.py", p2_dir, "libagm_p2.so")
    p1s = _load_module("bench_agm_v1_standalone_p", p1s_dir / "agm_p.py", p1s_dir, "libagm_p.so")
    return Codecs(v1=v1, l2=l2, p2=p2, p1_standalone=p1s)


# ---------------------------------------------------------------------------
# Image corpus: bundled scikit-image standard images + targeted synthetic cases
# ---------------------------------------------------------------------------
@dataclass
class Sample:
    name: str
    category: str
    image: np.ndarray  # uint8 (H,W), (H,W,3), or (H,W,4)
    source: str

    @property
    def height(self) -> int:
        return int(self.image.shape[0])

    @property
    def width(self) -> int:
        return int(self.image.shape[1])

    @property
    def channels(self) -> int:
        return 1 if self.image.ndim == 2 else int(self.image.shape[2])

    @property
    def pixels(self) -> int:
        return self.height * self.width

    @property
    def raw_bytes(self) -> int:
        return int(self.image.nbytes)


SKIMAGE_FILES = [
    ("astronaut", "astronaut.png", "photo RGB"),
    ("coffee", "coffee.png", "photo RGB"),
    ("chelsea", "chelsea.png", "photo RGB (fine fur)"),
    ("camera", "camera.png", "photo gray"),
    ("page", "page.png", "scanned text gray"),
    ("text", "text.png", "rendered text gray"),
    ("coins", "coins.png", "objects on flat bg gray"),
    ("grass", "grass.png", "high-freq texture gray"),
    ("gravel", "gravel.png", "stochastic texture gray"),
    ("phantom", "phantom.png", "piecewise-smooth RGB"),
    ("logo", "logo.png", "RGBA transparency"),
]


def _value_noise(h: int, w: int, rng: np.random.Generator) -> np.ndarray:
    acc = np.zeros((h, w), dtype=np.float64)
    yy, xx = np.mgrid[0:h, 0:w]
    for scale, amp in ((64, 0.45), (32, 0.25), (16, 0.15), (8, 0.10), (4, 0.05)):
        gh, gw = h // scale + 2, w // scale + 2
        grid = rng.standard_normal((gh, gw))
        fy, fx = yy / scale, xx / scale
        iy, ix = fy.astype(int), fx.astype(int)
        ty, tx = fy - iy, fx - ix
        ty, tx = ty * ty * (3 - 2 * ty), tx * tx * (3 - 2 * tx)
        v00, v01 = grid[iy, ix], grid[iy, ix + 1]
        v10, v11 = grid[iy + 1, ix], grid[iy + 1, ix + 1]
        acc += amp * ((1 - ty) * ((1 - tx) * v00 + tx * v01) + ty * ((1 - tx) * v10 + tx * v11))
    return acc


def _fallback_samples() -> list[Sample]:
    """Deterministic procedural fallback when scikit-image is unavailable."""
    rng = np.random.default_rng(20261205)
    out: list[Sample] = []
    for name, cat in (("proc_photo_a", "procedural photo RGB"), ("proc_photo_b", "procedural photo RGB")):
        chans = []
        for c in range(3):
            n = _value_noise(384, 512, rng)
            chans.append(np.clip(128 + 55 * n + 12 * (c - 1), 0, 255))
        out.append(Sample(name, cat, np.stack(chans, axis=-1).astype(np.uint8), "procedural fallback"))
    for name, cat, freq in (("proc_texture_a", "procedural texture gray", 1.0),
                            ("proc_texture_b", "procedural texture gray", 2.3)):
        yy, xx = np.mgrid[0:384, 0:384]
        n = _value_noise(384, 384, rng)
        g = 128 + 50 * np.sin(xx * 0.15 * freq + 3 * n) + 25 * n
        out.append(Sample(name, cat, np.clip(g, 0, 255).astype(np.uint8), "procedural fallback"))
    rgba = np.zeros((300, 300, 4), dtype=np.uint8)
    yy, xx = np.mgrid[0:300, 0:300]
    rgba[..., :3] = np.stack([xx % 256, yy % 256, (xx + yy) % 256], axis=-1).astype(np.uint8)
    rgba[..., 3] = np.where((xx - 150) ** 2 + (yy - 150) ** 2 < 120 ** 2, 255, 0).astype(np.uint8)
    out.append(Sample("proc_rgba", "procedural RGBA", rgba, "procedural fallback"))
    return out


def synthetic_samples() -> list[Sample]:
    """Targeted cases that exercise V2's adaptive selectors (P2 modes 8/9, flat v2, L2 raw gate)."""
    vstep = np.empty((256, 256, 3), dtype=np.uint8)
    vstep[:, :128] = (30, 40, 50)
    vstep[:, 128:] = (210, 200, 190)

    hstep = np.empty((256, 256, 3), dtype=np.uint8)
    hstep[:128, :] = (30, 40, 50)
    hstep[128:, :] = (210, 200, 190)

    flat = np.empty((128, 128, 3), dtype=np.uint8)
    flat[:] = (37, 149, 211)

    noise = np.random.default_rng(42).integers(0, 256, (256, 256, 3), dtype=np.uint8)

    rgba_hidden = np.empty((128, 128, 4), dtype=np.uint8)
    rng = np.random.default_rng(7)
    rgba_hidden[..., :3] = rng.integers(0, 256, (128, 128, 3), dtype=np.uint8)
    rgba_hidden[..., 3] = np.where(np.arange(128)[None, :] < 64, 0, 255).astype(np.uint8)

    return [
        Sample("syn_vstep", "synthetic axis-aligned vertical edge RGB", vstep, "synthetic"),
        Sample("syn_hstep", "synthetic axis-aligned horizontal edge RGB", hstep, "synthetic"),
        Sample("syn_flat", "synthetic constant-color RGB", flat, "synthetic"),
        Sample("syn_noise", "synthetic uniform-random RGB", noise, "synthetic (seed 42)"),
        Sample("syn_rgba_hidden", "synthetic RGBA with hidden RGB under alpha=0", rgba_hidden, "synthetic (seed 7)"),
    ]


def build_corpus(quick: bool = False) -> tuple[list[Sample], str]:
    samples: list[Sample] = []
    try:
        import skimage  # noqa: F401
        data_dir = Path(skimage.__file__).resolve().parent / "data"
        for name, fname, cat in SKIMAGE_FILES:
            path = data_dir / fname
            if not path.exists():
                continue
            with Image.open(path) as im:
                arr = np.array(im)
            if arr.dtype != np.uint8:
                continue
            samples.append(Sample(name, cat, np.ascontiguousarray(arr), f"scikit-image data/{fname}"))
        corpus_kind = f"scikit-image {skimage.__version__} bundled data/ + deterministic synthetic"
    except ImportError:
        corpus_kind = "procedural fallback (scikit-image not installed) + deterministic synthetic"
        samples = _fallback_samples()

    samples.extend(synthetic_samples())
    if quick:
        keep = {"astronaut", "camera", "logo", "syn_vstep", "syn_hstep", "syn_flat", "syn_noise"}
        picked = [s for s in samples if s.name in keep]
        samples = picked if len(picked) >= 4 else samples[:3] + synthetic_samples()[:4]
    return samples, corpus_kind


# ---------------------------------------------------------------------------
# Metrics (self-contained PSNR + Wang et al. 2004 Gaussian SSIM)
# ---------------------------------------------------------------------------
def mse(a: np.ndarray, b: np.ndarray) -> float:
    diff = a.astype(np.float64) - b.astype(np.float64)
    return float(np.mean(diff * diff))


def psnr_from_mse(m: float) -> float:
    return float("inf") if m <= 0.0 else 10.0 * math.log10((255.0 * 255.0) / m)


def psnr(a: np.ndarray, b: np.ndarray) -> float:
    return psnr_from_mse(mse(a, b))


def _gaussian_kernel_1d(radius: int = 5, sigma: float = 1.5) -> np.ndarray:
    x = np.arange(-radius, radius + 1, dtype=np.float64)
    k = np.exp(-(x * x) / (2.0 * sigma * sigma))
    return k / k.sum()


_GAUSS11 = _gaussian_kernel_1d(5, 1.5)


def _blur_sep(img: np.ndarray, kernel: np.ndarray = _GAUSS11) -> np.ndarray:
    """Separable convolution with symmetric ('reflect101'/half-sample symmetric) padding."""
    r = len(kernel) // 2
    p = np.pad(img, [(r, r), (r, r)] + [(0, 0)] * (img.ndim - 2), mode="symmetric")
    out = np.zeros_like(img, dtype=np.float64)
    for i, wgt in enumerate(kernel):
        out += wgt * p[i:i + img.shape[0], r:r + img.shape[1]]
    p2 = np.pad(out, [(r, r), (r, r)] + [(0, 0)] * (img.ndim - 2), mode="symmetric")
    out2 = np.zeros_like(img, dtype=np.float64)
    for j, wgt in enumerate(kernel):
        out2 += wgt * p2[r:r + img.shape[0], j:j + img.shape[1]]
    return out2


def ssim(a: np.ndarray, b: np.ndarray) -> float:
    """Mean SSIM over channels (Wang et al. 2004: 11x11 Gaussian sigma=1.5, K1=0.01, K2=0.03)."""
    if min(a.shape[0], a.shape[1]) < 11:
        return float("nan")
    x = a.astype(np.float64)
    y = b.astype(np.float64)
    if x.ndim == 2:
        x, y = x[..., None], y[..., None]
    c1, c2 = (0.01 * 255.0) ** 2, (0.03 * 255.0) ** 2
    mux, muy = _blur_sep(x), _blur_sep(y)
    sxx = _blur_sep(x * x) - mux * mux
    syy = _blur_sep(y * y) - muy * muy
    sxy = _blur_sep(x * y) - mux * muy
    num = (2.0 * mux * muy + c1) * (2.0 * sxy + c2)
    den = (mux * mux + muy * muy + c1) * (sxx + syy + c2)
    # Match standard practice: discard the 5-pixel border affected by padding.
    score = num[5:-5, 5:-5] / den[5:-5, 5:-5]
    return float(np.mean(score))


def sha256_hex(data: bytes) -> str:
    return hashlib.sha256(data).hexdigest()


def timed(fn: Callable[[], Any], repeats: int) -> tuple[Any, float]:
    fn()  # warmup (outside measurement)
    times = []
    result = None
    for _ in range(repeats):
        t0 = time.perf_counter()
        result = fn()
        times.append(time.perf_counter() - t0)
    return result, float(statistics.median(times))


# ---------------------------------------------------------------------------
# Reference codecs (Pillow)
# ---------------------------------------------------------------------------
def _pil_from(arr: np.ndarray) -> Image.Image:
    return Image.fromarray(arr)


def encode_png(arr: np.ndarray) -> bytes:
    buf = io.BytesIO()
    _pil_from(arr).save(buf, format="PNG", compress_level=9, optimize=True)
    return buf.getvalue()


def _mode_for_channels(channels: int) -> str:
    return {1: "L", 3: "RGB", 4: "RGBA"}[channels]


def decode_png(data: bytes, channels: int) -> np.ndarray:
    with Image.open(io.BytesIO(data)) as im:
        return np.array(im.convert(_mode_for_channels(channels)))


def encode_webp_lossless(arr: np.ndarray) -> bytes:
    buf = io.BytesIO()
    # exact=True is required to preserve hidden RGB under alpha=0 (default False alters it).
    _pil_from(arr).save(buf, format="WEBP", lossless=True, quality=100, method=6, exact=True)
    return buf.getvalue()


def decode_webp(data: bytes, channels: int) -> np.ndarray:
    with Image.open(io.BytesIO(data)) as im:
        return np.array(im.convert(_mode_for_channels(channels)))


def encode_jpeg(arr: np.ndarray, quality: int) -> bytes:
    im = _pil_from(arr)
    if im.mode == "RGBA":
        im = im.convert("RGB")
    buf = io.BytesIO()
    im.save(buf, format="JPEG", quality=int(quality), optimize=True)
    return buf.getvalue()


def decode_jpeg(data: bytes, channels: int) -> np.ndarray:
    with Image.open(io.BytesIO(data)) as im:
        return np.array(im.convert("RGB" if channels >= 3 else "L"))


def encode_webp_lossy(arr: np.ndarray, quality: int) -> bytes:
    buf = io.BytesIO()
    _pil_from(arr).save(buf, format="WEBP", quality=int(quality), method=6)
    return buf.getvalue()


# ---------------------------------------------------------------------------
# Benchmark runners
# ---------------------------------------------------------------------------
def run_lossless(samples: list[Sample], codecs: Codecs, repeats: int, hashes_only: bool = False) -> list[dict[str, Any]]:
    rows: list[dict[str, Any]] = []
    v1_baseline: dict[tuple[str, int], int] = {}

    for s in samples:
        img = s.image
        # V1 supports Gray/RGB only (its wrapper silently drops alpha); benchmark V1 on RGB
        # for RGBA inputs and mark channels_coded=3 so comparisons stay explicit and honest.
        v1_img = img[..., :3] if s.channels == 4 else img

        lossless_variants: list[tuple[str, Callable[[], bytes], Callable[[bytes], np.ndarray], str, int]] = []

        def enc_v1(a=v1_img):
            return codecs.v1.encode(a, quality=100)

        lossless_variants.append(("AGM-L V1 (AGML)", enc_v1, codecs.v1.decode, "AGML", v1_img.shape[-1] if v1_img.ndim == 3 else 1))
        lossless_variants.extend([
            ("AGM-L V2 zlib L1 t128", lambda a=img: codecs.l2.encode(a, tile=(128, 128), level=1, threads=0),
             codecs.l2.decode, "AGM2", s.channels),
            ("AGM-L V2 zlib L9 t512", lambda a=img: codecs.l2.encode(a, tile=(512, 512), level=9, threads=0),
             codecs.l2.decode, "AGM2", s.channels),
            ("AGM-L V2 RefTile t128 thr=0", lambda a=img: codecs.l2.encode_reftile(a, tile=(128, 128), threads=0),
             codecs.l2.decode, "AGM2", s.channels),
            ("AGM-L V2 RefTile t512 thr=1", lambda a=img: codecs.l2.encode_reftile(a, tile=(512, 512), threads=1),
             codecs.l2.decode, "AGM2", s.channels),
            ("AGM-L V2 RefTile t512 thr=0", lambda a=img: codecs.l2.encode_reftile(a, tile=(512, 512), threads=0),
             codecs.l2.decode, "AGM2", s.channels),
            ("AGM-L V2 RefTile-EX t512 thr=0", lambda a=img: codecs.l2.encode_reftile_ex(a, tile=(512, 512), threads=0),
             codecs.l2.decode, "AGM2", s.channels),
        ])
        if not hashes_only:
            lossless_variants.extend([
                ("PNG-9 (optimize)", lambda a=img: encode_png(a), lambda b, ch=s.channels: decode_png(b, ch), "PNG", s.channels),
                ("WebP-Lossless (m=6)", lambda a=img: encode_webp_lossless(a), lambda b, ch=s.channels: decode_webp(b, ch), "WEBP", s.channels),
            ])

        for codec_name, enc_fn, dec_fn, family, ch_coded in lossless_variants:
            if hashes_only:
                stream = enc_fn()
                dec = dec_fn(stream)
                enc_s = dec_s = float("nan")
            else:
                stream, enc_s = timed(enc_fn, repeats)
                dec, dec_s = timed(lambda: dec_fn(stream), repeats)
            target = v1_img if family == "AGML" else img
            exact = bool(np.array_equal(dec, target))
            if not exact:
                raise AssertionError(f"LOSSLESS FAILURE: {codec_name} on {s.name} is not bit-exact!")
            npix_coded = s.width * s.height
            raw_coded = npix_coded * ch_coded
            n_bytes = len(stream)
            extra: dict[str, Any] = {}
            if family == "AGM2":
                info = codecs.l2.get_info(stream)
                extra = {"version": info.get("version"), "tile_count": info.get("tile_count")}
            key = (s.name, ch_coded)
            if family == "AGML":
                v1_baseline[key] = n_bytes
            base_bytes = v1_baseline.get(key)
            vs_v1_pct = (100.0 * (n_bytes - base_bytes) / base_bytes) if base_bytes else float("nan")
            rows.append({
                "image": s.name,
                "category": s.category,
                "width": s.width,
                "height": s.height,
                "image_channels": s.channels,
                "channels_coded": ch_coded,
                "raw_bytes_coded": raw_coded,
                "codec": codec_name,
                "format_family": family,
                "bytes": n_bytes,
                "bits_per_pixel": 8.0 * n_bytes / npix_coded,
                "compression_ratio": raw_coded / n_bytes,
                "savings_vs_v1_pct": -vs_v1_pct,
                "encode_s": enc_s,
                "decode_s": dec_s,
                "encode_mpix_s": (npix_coded / 1e6) / enc_s if enc_s > 0 else float("inf"),
                "decode_mpix_s": (npix_coded / 1e6) / dec_s if dec_s > 0 else float("inf"),
                "bit_exact": exact,
                "tile_count": extra.get("tile_count", ""),
                "format_version": extra.get("version", ""),
                "sha256": sha256_hex(stream),
            })
        print(f"  [lossless] {s.name:16s} ({s.width}x{s.height}x{s.channels}) done", flush=True)
    return rows


def best_at_or_under_budget(
    budget: int,
    encode_q: Callable[[int], bytes],
    q_min: int,
    q_max: int,
) -> tuple[int, bytes, bool]:
    """Binary-search largest quality whose stream fits in `budget`, checking neighbors.

    Returns (quality, stream, feasible). `feasible=False` when even q_min exceeds budget
    (JPEG/WebP headers alone can exceed tiny AGM flat-image budgets).
    """
    lo_bytes = encode_q(q_min)
    if len(lo_bytes) > budget:
        return q_min, lo_bytes, False
    hi_bytes = encode_q(q_max)
    if len(hi_bytes) <= budget:
        return q_max, hi_bytes, True
    lo, hi = q_min, q_max
    best_q, best_b = q_min, lo_bytes
    while lo <= hi:
        mid = (lo + hi) // 2
        b = lo_bytes if mid == q_min else (hi_bytes if mid == q_max else encode_q(mid))
        if len(b) <= budget:
            best_q, best_b = mid, b
            lo = mid + 1
        else:
            hi = mid - 1
    for q in range(max(q_min, best_q - 2), min(q_max, best_q + 3) + 1):
        b = encode_q(q)
        if len(b) <= budget and q > best_q:
            best_q, best_b = q, b
    return best_q, best_b, True


def run_lossy(
    samples: list[Sample],
    codecs: Codecs,
    repeats: int,
    quick: bool = False,
    hashes_only: bool = False,
) -> tuple[list[dict[str, Any]], list[dict[str, Any]], dict[str, Any]]:
    lossy_rows: list[dict[str, Any]] = []
    rd_rows: list[dict[str, Any]] = []
    p2_audit = {
        "agp2_streams_checked": 0,
        "size_and_mse_guarantee_holds": True,
        "standalone_v1_matches_unified": True,
        "p2_modes_seen": {},
    }
    qualities = MAIN_QUALITIES if quick else range(1, 100)

    for s in samples:
        img = s.image
        cmp_img = img[..., :3] if s.channels == 4 else img
        cmp_ch = 3 if cmp_img.ndim == 3 else 1

        # Full quality sweep for exact Pareto upper envelope (non-monotonic P2 selector safe).
        sweep_p2: list[tuple[int, int, float, float]] = []  # (q, bytes, psnr, ssim)
        sweep_v1: list[tuple[int, int, float, float]] = []

        for q in qualities:
            timed_q = q in MAIN_QUALITIES
            rep = repeats if timed_q else 1

            if hashes_only:
                b_v1 = codecs.v1.encode(img, quality=q)
                d_v1 = codecs.v1.decode(b_v1)
                b_p2 = codecs.p2.encode(img, quality=q)
                d_p2 = codecs.p2.decode(b_p2)
                v1_enc_s = v1_dec_s = p2_enc_s = p2_dec_s = float("nan")
                b_jpg = b_webp = b""
                d_jpg = d_webp = None
                jpg_enc_s = jpg_dec_s = webp_enc_s = webp_dec_s = float("nan")
                timed_q = False
            elif timed_q:
                b_v1, v1_enc_s = timed(lambda: codecs.v1.encode(img, quality=q), rep)
                d_v1, v1_dec_s = timed(lambda: codecs.v1.decode(b_v1), rep)
                b_p2, p2_enc_s = timed(lambda: codecs.p2.encode(img, quality=q), rep)
                d_p2, p2_dec_s = timed(lambda: codecs.p2.decode(b_p2), rep)
                b_jpg, jpg_enc_s = timed(lambda: encode_jpeg(img, q), rep)
                d_jpg, jpg_dec_s = timed(lambda: decode_jpeg(b_jpg, cmp_ch), rep)
                b_webp, webp_enc_s = timed(lambda: encode_webp_lossy(img, q), rep)
                d_webp, webp_dec_s = timed(lambda: decode_webp(b_webp, s.channels), rep)
            else:
                b_v1 = codecs.v1.encode(img, quality=q)
                d_v1 = codecs.v1.decode(b_v1)
                b_p2 = codecs.p2.encode(img, quality=q)
                d_p2 = codecs.p2.decode(b_p2)
                v1_enc_s = v1_dec_s = p2_enc_s = p2_dec_s = float("nan")
                b_jpg = b_webp = b""
                d_jpg = d_webp = None
                jpg_enc_s = jpg_dec_s = webp_enc_s = webp_dec_s = float("nan")

            if d_v1.shape != cmp_img.shape or d_p2.shape != img.shape:
                raise AssertionError(f"Decoded shape mismatch on {s.name} q={q}: "
                                     f"V1 {d_v1.shape}, P2 {d_p2.shape}, expected {img.shape}")
            m_v1 = mse(cmp_img, d_v1)
            d_p2_cmp = d_p2[..., :3] if s.channels == 4 else d_p2
            m_p2 = mse(cmp_img, d_p2_cmp)
            p_v1, p_p2 = psnr_from_mse(m_v1), psnr_from_mse(m_p2)
            ss_v1 = ssim(cmp_img, d_v1)
            ss_p2 = ssim(cmp_img, d_p2_cmp)
            sweep_v1.append((q, len(b_v1), p_v1, ss_v1))
            sweep_p2.append((q, len(b_p2), p_p2, ss_p2))

            if s.channels != 4:
                b_p1s = codecs.p1_standalone.encode(img, quality=q)
                if b_p1s != b_v1:
                    p2_audit["standalone_v1_matches_unified"] = False

            info_p2 = codecs.p2.get_info(b_p2)
            magic_p2 = str(info_p2["magic"])
            mode = str(info_p2.get("refinement_mode", "passthrough" if magic_p2 == "AGMP" else ""))
            mode_key = f"{magic_p2}:{mode}"
            p2_audit["p2_modes_seen"][mode_key] = p2_audit["p2_modes_seen"].get(mode_key, 0) + 1

            if magic_p2 == "AGP2" and s.channels != 4 and info_p2.get("version") == "P2.1":
                p2_audit["agp2_streams_checked"] += 1
                # P2's published contract: complete size <= same-quality V1 AND strictly lower MSE.
                if not (len(b_p2) <= len(b_v1) and m_p2 < m_v1):
                    p2_audit["size_and_mse_guarantee_holds"] = False
                    raise AssertionError(
                        f"P2 contract violated on {s.name} q={q}: "
                        f"P2 {len(b_p2)}B/MSE {m_p2} vs V1 {len(b_v1)}B/MSE {m_v1}"
                    )

            if hashes_only:
                for cname, fam, blob, ver, rmode in (
                    ("AGM-P V1 (AGMP)", "AGMP", b_v1, "1", ""),
                    ("AGM-P2 V2 candidate", magic_p2, b_p2, str(info_p2.get("version", "v1")), mode),
                ):
                    lossy_rows.append({
                        "image": s.name, "category": s.category, "image_channels": s.channels,
                        "quality": q, "codec": cname, "format_family": fam, "format_version": ver,
                        "refinement_mode": rmode, "payload_quality": q, "bytes": len(blob),
                        "bits_per_pixel": 8.0 * len(blob) / s.pixels,
                        "psnr_db": psnr_from_mse(m_v1 if cname.startswith("AGM-P V1") else m_p2),
                        "ssim": float("nan"), "alpha_exact": "",
                        "encode_s": float("nan"), "decode_s": float("nan"),
                        "sha256": sha256_hex(blob),
                    })
                continue
            if not timed_q:
                continue

            entries = [
                ("AGM-P V1 (AGMP)", "AGMP", b_v1, d_v1, cmp_img, v1_enc_s, v1_dec_s, "1", ""),
                ("AGM-P2 V2 candidate", magic_p2, b_p2, d_p2_cmp, cmp_img, p2_enc_s, p2_dec_s,
                 str(info_p2.get("version", "v1")), mode),
                ("JPEG (optimize)", "JPEG", b_jpg, d_jpg, cmp_img, jpg_enc_s, jpg_dec_s, "", ""),
                ("WebP lossy (m=6)", "WEBP", b_webp, d_webp[..., :cmp_ch] if s.channels == 4 else d_webp,
                 cmp_img, webp_enc_s, webp_dec_s, "", ""),
            ]
            for cname, fam, blob, dec, ref, es, ds, ver, rmode in entries:
                m = mse(ref, dec)
                lossy_rows.append({
                    "image": s.name,
                    "category": s.category,
                    "image_channels": s.channels,
                    "quality": q,
                    "codec": cname,
                    "format_family": fam,
                    "format_version": ver,
                    "refinement_mode": rmode,
                    "payload_quality": info_p2.get("payload_quality", q) if cname.startswith("AGM-P2") else q,
                    "bytes": len(blob),
                    "bits_per_pixel": 8.0 * len(blob) / s.pixels,
                    "psnr_db": psnr_from_mse(m),
                    "ssim": ssim(ref, dec),
                    "alpha_exact": bool(np.array_equal(img[..., 3], d_p2[..., 3])) if (s.channels == 4 and cname.startswith("AGM-P2")) else "",
                    "encode_s": es,
                    "decode_s": ds,
                    "sha256": sha256_hex(blob),
                })

        # Matched-byte rate-distortion at each main P2 quality budget (skip tiny flat budgets
        # where JPEG/WebP cannot fit even at minimum quality; still recorded with feasible=False).
        for q_target in (() if hashes_only else ((75,) if quick else MAIN_QUALITIES)):
            budget = next(b for q, b, _, _ in sweep_p2 if q == q_target)
            p2_at_q = next((p, ss) for q, _, p, ss in sweep_p2 if q == q_target)
            v1_env = max(((p, ss, q) for q, b, p, ss in sweep_v1 if b <= budget), default=(float("nan"), float("nan"), -1))
            p2_env = max(((p, ss, q) for q, b, p, ss in sweep_p2 if b <= budget), default=(float("nan"), float("nan"), -1))

            jq, jb, j_ok = best_at_or_under_budget(budget, lambda qq: encode_jpeg(img, qq), 1, 100)
            wq, wb, w_ok = best_at_or_under_budget(budget, lambda qq: encode_webp_lossy(img, qq), 0, 100)
            jp = psnr(cmp_img, decode_jpeg(jb, cmp_ch))
            jd = decode_webp(wb, s.channels)
            wp = psnr(cmp_img, jd[..., :cmp_ch] if s.channels == 4 else jd)

            rd_rows.append({
                "direction": "match_AGM_P2_bytes",
                "image": s.name,
                "anchor": f"AGM-P2 q={q_target}",
                "budget_bytes": budget,
                "agm_p2_same_q_psnr_db": p2_at_q[0],
                "agm_p2_same_q_ssim": p2_at_q[1],
                "agm_v1_best_q": v1_env[2],
                "agm_v1_best_psnr_db": v1_env[0],
                "agm_p2_best_q": p2_env[2],
                "agm_p2_best_psnr_db": p2_env[0],
                "jpeg_q": jq,
                "jpeg_bytes": len(jb),
                "jpeg_feasible": j_ok,
                "jpeg_psnr_db": jp,
                "delta_psnr_vs_jpeg_db": p2_at_q[0] - jp if j_ok else float("nan"),
                "webp_q": wq,
                "webp_bytes": len(wb),
                "webp_feasible": w_ok,
                "webp_psnr_db": wp,
                "delta_psnr_vs_webp_db": p2_at_q[0] - wp if w_ok else float("nan"),
            })

        # Reverse direction: match reference JPEG/WebP byte budgets with best AGM-P2 q in 1..99.
        if not quick and not hashes_only:
            for ref_q in RD_REFERENCE_QUALITIES:
                for ref_name, ref_blob, ref_dec in (
                    ("JPEG", encode_jpeg(img, ref_q), None),
                    ("WebP", encode_webp_lossy(img, ref_q), None),
                ):
                    budget = len(ref_blob)
                    d = decode_jpeg(ref_blob, cmp_ch) if ref_name == "JPEG" else decode_webp(ref_blob, s.channels)
                    ref_psnr = psnr(cmp_img, d[..., :cmp_ch] if s.channels == 4 else d)
                    v1_env = max(((p, ss, q, b) for q, b, p, ss in sweep_v1 if b <= budget),
                                 default=(float("nan"), float("nan"), -1, 0))
                    p2_env = max(((p, ss, q, b) for q, b, p, ss in sweep_p2 if b <= budget),
                                 default=(float("nan"), float("nan"), -1, 0))
                    rd_rows.append({
                        "direction": f"match_{ref_name}_q{ref_q}_bytes",
                        "image": s.name,
                        "anchor": f"{ref_name} q={ref_q}",
                        "budget_bytes": budget,
                        "agm_p2_same_q_psnr_db": ref_psnr,
                        "agm_p2_same_q_ssim": float("nan"),
                        "agm_v1_best_q": v1_env[2],
                        "agm_v1_best_psnr_db": v1_env[0],
                        "agm_p2_best_q": p2_env[2],
                        "agm_p2_best_psnr_db": p2_env[0],
                        "jpeg_q": ref_q if ref_name == "JPEG" else "",
                        "jpeg_bytes": budget if ref_name == "JPEG" else "",
                        "jpeg_feasible": True,
                        "jpeg_psnr_db": ref_psnr if ref_name == "JPEG" else float("nan"),
                        "delta_psnr_vs_jpeg_db": p2_env[0] - ref_psnr if (ref_name == "JPEG" and p2_env[2] > 0) else float("nan"),
                        "webp_q": ref_q if ref_name == "WebP" else "",
                        "webp_bytes": budget if ref_name == "WebP" else "",
                        "webp_feasible": True,
                        "webp_psnr_db": ref_psnr if ref_name == "WebP" else float("nan"),
                        "delta_psnr_vs_webp_db": p2_env[0] - ref_psnr if (ref_name == "WebP" and p2_env[2] > 0) else float("nan"),
                    })
        print(f"  [lossy]    {s.name:16s} ({s.width}x{s.height}x{s.channels}) done", flush=True)

    return lossy_rows, rd_rows, p2_audit


# ---------------------------------------------------------------------------
# Reporting
# ---------------------------------------------------------------------------
def _write_csv(path: Path, rows: list[dict[str, Any]]) -> None:
    if not rows:
        return
    path.parent.mkdir(parents=True, exist_ok=True)
    with path.open("w", newline="", encoding="utf-8") as f:
        writer = csv.DictWriter(f, fieldnames=list(rows[0].keys()))
        writer.writeheader()
        writer.writerows(rows)


def _fmt_bytes(n: float) -> str:
    return f"{n:,.0f}"


def _fmt_pct(x: float) -> str:
    if math.isnan(x):
        return "—"
    return f"{x:+.2f}%"


def _fmt_db(x: float) -> str:
    if math.isinf(x):
        return "∞ (exact)"
    if math.isnan(x):
        return "—"
    return f"{x:.2f}"


def _fmt_delta_db(a: float, b: float) -> str:
    if math.isnan(a) or math.isnan(b):
        return "—"
    if math.isinf(a) and math.isinf(b):
        return "both exact"
    if math.isinf(a):
        return "+∞ (exact)"
    if math.isinf(b):
        return "−∞"
    return f"{a - b:+.2f} dB"


def _speedup_phrase(ref_s: float, new_s: float) -> str:
    ratio = ref_s / new_s if new_s > 0 else float("inf")
    return f"{ratio:.2f}× faster than" if ratio >= 1.0 else f"{1.0 / ratio:.2f}× slower than"


def _group_lossless(rows: list[dict[str, Any]]) -> dict[str, list[dict[str, Any]]]:
    out: dict[str, list[dict[str, Any]]] = {}
    for r in rows:
        out.setdefault(r["codec"], []).append(r)
    return out


def write_markdown_report(
    path: Path,
    lossless: list[dict[str, Any]],
    lossy: list[dict[str, Any]],
    rd: list[dict[str, Any]],
    summary: dict[str, Any],
) -> None:
    env = summary["environment"]
    groups = _group_lossless(lossless)
    order = list(dict.fromkeys(r["codec"] for r in lossless))
    rgb_gray_lossless = [r for r in lossless if r["image_channels"] in (1, 3)]
    rgba_lossless = [r for r in lossless if r["image_channels"] == 4]
    real_rgb_names = {s["name"] for s in summary["corpus"]
                      if not s["name"].startswith("syn_") and s["channels"] in (1, 3)}

    lines: list[str] = []
    lines.append("# AGM Image Formats — V2 vs V1 Benchmark Report")
    lines.append("")
    lines.append(f"*Generated {summary['generated_utc']} by `benchmarks/benchmark_v2_vs_v1.py`.*")
    if summary.get("hardening_parity_md"):
        lines.append("")
        lines.extend(summary["hardening_parity_md"])
    lines.append("")
    lines.append("> **Versioning note:** implementation **2.3ex** (`AGM-L2-2.3ex`) is the development revision of "
                 "AGM-L that publishes as **V2** (`AGM-L V2`, on-disk magic `AGM2`, format version `2.3`). "
                 "`AGM-P2` (AGM-P V2) uses conservative candidate selection: unless its sparse-edge selector or "
                 "compact flat-color path wins strictly, it emits the V1 `AGMP` bitstream unchanged.")
    lines.append("")
    lines.append("## Environment & Methodology")
    lines.append("")
    lines.append(f"- **Machine / OS:** {env['platform']}, {env['cpu_count']} logical CPUs")
    lines.append(f"- **Compiler:** `{env['compiler']}`; OpenMP={env['openmp']}")
    lines.append(f"- **Python / NumPy / Pillow:** {env['python']} / {env['numpy']} / {env['pillow']}")
    lines.append(f"- **Corpus:** {summary['corpus_kind']} ({len(summary['corpus'])} images). "
                 "Timings are medians of "
                 f"{summary['repeats']} measured runs after 1 warmup, executed sequentially in one process.")
    lines.append("- **Correctness:** every lossless stream is asserted bit-exact (`np.array_equal`); "
                 "every emitted `AGP2` v1 edge-refined stream is asserted to satisfy P2's contract "
                 "(complete size ≤ same-quality V1 **and** strictly lower MSE).")
    lines.append("- **Alpha honesty:** V1 has no RGBA support (its wrapper drops alpha). For RGBA images, "
                 "V1 is timed on the RGB channels only (`channels_coded=3`); V2 AGM-L codes all 4 channels "
                 "losslessly, including hidden RGB under `alpha=0`. Aggregate totals below separate RGB/gray from RGBA.")
    lines.append("")

    # Aggregate lossless over RGB/Gray images
    lines.append("## 1. Lossless Summary (Gray + RGB images)")
    lines.append("")
    real_rgb_rows = [r for r in rgb_gray_lossless if r["image"] in real_rgb_names]
    lines.append(f"Aggregated over the **{len(real_rgb_names)} real Gray/RGB standard images** "
                 "(exact byte sums; positive savings = smaller file):")
    lines.append("")
    lines.append("| Codec | Total bytes | Savings vs V1 | Savings vs PNG-9 | Mean enc MPix/s | Mean dec MPix/s | Bit-exact |")
    lines.append("|---|---:|---:|---:|---:|---:|:---:|")
    png_total = sum(r["bytes"] for r in real_rgb_rows if r["codec"] == "PNG-9 (optimize)")
    v1_total = sum(r["bytes"] for r in real_rgb_rows if r["codec"] == "AGM-L V1 (AGML)")
    for cname in order:
        rs = [r for r in real_rgb_rows if r["codec"] == cname]
        if not rs:
            continue
        tot = sum(r["bytes"] for r in rs)
        sav_v1 = 100.0 * (1.0 - tot / v1_total)
        sav_png = 100.0 * (1.0 - tot / png_total)
        enc_m = statistics.mean(r["encode_mpix_s"] for r in rs)
        dec_m = statistics.mean(r["decode_mpix_s"] for r in rs)
        lines.append(f"| {cname} | {_fmt_bytes(tot)} | {_fmt_pct(sav_v1)} | {_fmt_pct(sav_png)} | "
                     f"{enc_m:.2f} | {dec_m:.2f} | {'✅' if all(r['bit_exact'] for r in rs) else '❌'} |")
    lines.append("")

    lines.append("Aggregated over **all Gray + RGB images (real + synthetic edge/flat/noise)**:")
    lines.append("")
    lines.append("| Codec | Total bytes | Savings vs V1 | Wins vs V1 (images) |")
    lines.append("|---|---:|---:|---:|")
    n_rgb_imgs = len({r["image"] for r in rgb_gray_lossless})
    v1_bytes_by_img = {r["image"]: r["bytes"] for r in rgb_gray_lossless if r["codec"] == "AGM-L V1 (AGML)"}
    v1_tot = sum(v1_bytes_by_img.values())
    for cname in order:
        rs = [r for r in rgb_gray_lossless if r["codec"] == cname]
        tot = sum(r["bytes"] for r in rs)
        wins_str = "— (baseline)" if cname == "AGM-L V1 (AGML)" else (
            f"{sum(1 for r in rs if r['bytes'] < v1_bytes_by_img[r['image']])}/{n_rgb_imgs}")
        sav = 100.0 * (1.0 - tot / v1_tot)
        lines.append(f"| {cname} | {_fmt_bytes(tot)} | {_fmt_pct(sav)} | {wins_str} |")
    lines.append("")

    # Per-image lossless table (subset of columns for readability)
    lines.append("### Per-image lossless sizes (bytes) — real images")
    lines.append("")
    cols = ["AGM-L V1 (AGML)", "AGM-L V2 RefTile t128 thr=0", "AGM-L V2 RefTile t512 thr=1",
            "AGM-L V2 zlib L1 t128", "PNG-9 (optimize)", "WebP-Lossless (m=6)"]
    short = {"AGM-L V1 (AGML)": "V1 AGML", "AGM-L V2 RefTile t128 thr=0": "V2 RefTile t128",
             "AGM-L V2 RefTile t512 thr=1": "V2 RefTile t512 (1T)", "AGM-L V2 zlib L1 t128": "V2 zlib L1",
             "PNG-9 (optimize)": "PNG-9", "WebP-Lossless (m=6)": "WebP-LL"}
    lines.append("| Image | Dims | " + " | ".join(short[c] for c in cols) + " | Best V2 vs V1 |")
    lines.append("|---|---|" + "---:|" * (len(cols) + 1))
    v2_reftile_names = {"AGM-L V2 RefTile t128 thr=0", "AGM-L V2 RefTile t512 thr=1", "AGM-L V2 RefTile t512 thr=0"}
    for s in summary["corpus"]:
        if s["name"] not in real_rgb_names:
            continue
        rs = [r for r in rgb_gray_lossless if r["image"] == s["name"]]
        by_c = {r["codec"]: r for r in rs}
        v1_b = by_c["AGM-L V1 (AGML)"]["bytes"]
        best_v2 = min((r for r in rs if r["codec"] in v2_reftile_names), key=lambda r: r["bytes"])
        delta = 100.0 * (1.0 - best_v2["bytes"] / v1_b)
        cells = [f"{by_c[c]['bytes']:,}" for c in cols]
        lines.append(f"| {s['name']} | {s['width']}×{s['height']}×{s['channels']} | "
                     + " | ".join(cells) + f" | {_fmt_pct(delta)} |")
    lines.append("")

    lines.append("### Per-image lossless sizes (bytes) — synthetic selector cases")
    lines.append("")
    lines.append("| Image | " + " | ".join(short[c] for c in cols[:4]) + " | V2 RefTile t512 tiles | V2 t512 vs V1 |")
    lines.append("|---|" + "---:|" * 6)
    for s in summary["corpus"]:
        if not s["name"].startswith("syn_") or s["channels"] == 4:
            continue
        rs = [r for r in rgb_gray_lossless if r["image"] == s["name"]]
        by_c = {r["codec"]: r for r in rs}
        v1_b = by_c["AGM-L V1 (AGML)"]["bytes"]
        r512 = by_c["AGM-L V2 RefTile t512 thr=1"]
        delta = 100.0 * (1.0 - r512["bytes"] / v1_b)
        cells = [f"{by_c[c]['bytes']:,}" for c in cols[:4]]
        lines.append(f"| {s['name']} | " + " | ".join(cells) +
                     f" | {r512['tile_count']} | {_fmt_pct(delta)} |")
    lines.append("")

    # RGBA section
    if rgba_lossless:
        lines.append("### RGBA lossless (full 4 channels, hidden RGB under alpha=0 preserved)")
        lines.append("")
        lines.append("| Image | Dims | V1 (RGB only, alpha dropped) | V2 RefTile t512 thr=0 (RGBA) | V2 zlib L1 (RGBA) | PNG-9 (RGBA) | WebP-LL (RGBA) |")
        lines.append("|---|---|---:|---:|---:|---:|---:|")
        for s in summary["corpus"]:
            if s["channels"] != 4:
                continue
            rs = [r for r in rgba_lossless if r["image"] == s["name"]]
            by_c = {r["codec"]: r for r in rs}
            lines.append(
                f"| {s['name']} | {s['width']}×{s['height']}×4 | "
                f"{by_c['AGM-L V1 (AGML)']['bytes']:,} *(RGB only)* | "
                f"{by_c['AGM-L V2 RefTile t512 thr=0']['bytes']:,} | "
                f"{by_c['AGM-L V2 zlib L1 t128']['bytes']:,} | "
                f"{by_c['PNG-9 (optimize)']['bytes']:,} | "
                f"{by_c['WebP-Lossless (m=6)']['bytes']:,} |"
            )
        lines.append("")

    # Lossy summary
    lines.append("## 2. Lossy Summary — V1 AGM-P vs V2 AGM-P2 Candidate")
    lines.append("")
    audit = summary["p2_audit"]
    mode_labels = {
        "AGMP:passthrough": "`AGMP` passthrough (=V1)",
        "AGP2:constant": "`AGP2` v2 exact flat color",
        "AGP2:0": "`AGP2` v1 mode 0 (RGBA + lossless alpha)",
        "AGP2:8": "`AGP2` v1 mode 8 (vertical edge)",
        "AGP2:9": "`AGP2` v1 mode 9 (horizontal edge)",
    }
    lines.append(f"- **P2 selector activity across all {summary['lossy_evaluations']} lossy encodes:** "
                 + ", ".join(f"{mode_labels.get(k, k)} × {v}" for k, v in sorted(audit["p2_modes_seen"].items())))
    lines.append(f"- **P2 size-and-MSE contract:** {'✅ held on all ' + str(audit['agp2_streams_checked']) + ' emitted AGP2 v1 edge streams' if audit['size_and_mse_guarantee_holds'] else '❌ VIOLATED'}")
    lines.append(f"- **Standalone `versions/v1/agm-p` vs unified V1 `AGMP`:** "
                 f"{'✅ byte-identical on every Gray/RGB encode' if audit['standalone_v1_matches_unified'] else '❌ mismatch'}")
    lines.append("")
    lines.append("### Same-quality comparison at q = 75 and q = 85 (RGB/Gray images)")
    lines.append("")
    for q_show in (75, 85):
        lines.append(f"**Quality q = {q_show}**")
        lines.append("")
        lines.append("| Image | V1 bytes | V1 PSNR | V1 SSIM | P2 stream | P2 bytes | P2 PSNR | P2 SSIM | ΔPSNR (P2−V1) | JPEG PSNR | WebP PSNR |")
        lines.append("|---|---:|---:|---:|---|---:|---:|---:|---:|---:|---:|")
        imgs_in_order = [s["name"] for s in summary["corpus"] if s["channels"] in (1, 3)]
        for name in imgs_in_order:
            rs = {r["codec"]: r for r in lossy if r["image"] == name and r["quality"] == q_show}
            if not rs:
                continue
            v1r, p2r = rs["AGM-P V1 (AGMP)"], rs["AGM-P2 V2 candidate"]
            jpg_r, wp_r = rs["JPEG (optimize)"], rs["WebP lossy (m=6)"]
            tag = p2r["format_family"] + (f" {p2r['refinement_mode']}" if p2r["format_family"] == "AGP2" else " (=V1)")
            lines.append(
                f"| {name} | {v1r['bytes']:,} | {_fmt_db(v1r['psnr_db'])} | {v1r['ssim']:.4f} | `{tag}` | "
                f"{p2r['bytes']:,} | {_fmt_db(p2r['psnr_db'])} | {p2r['ssim']:.4f} | "
                f"{_fmt_delta_db(p2r['psnr_db'], v1r['psnr_db'])} | {_fmt_db(jpg_r['psnr_db'])} | {_fmt_db(wp_r['psnr_db'])} |"
            )
        lines.append("")

    # Matched-byte RD summary
    lines.append("## 3. Matched-Byte Rate–Distortion vs JPEG & WebP")
    lines.append("")
    lines.append("For each P2 stream at quality `q`, JPEG (`optimize=True`, q∈1..100) and WebP (`method=6`, q∈0..100) "
                 "are searched for the highest quality that fits in **≤ the same byte budget**. "
                 "Conversely, for JPEG/WebP reference budgets (q=75, 90), AGM-P2 picks the **exact Pareto-best** "
                 "quality across the full q=1..99 sweep that fits in ≤ that budget.")
    lines.append("")
    match_agm = [r for r in rd if r["direction"] == "match_AGM_P2_bytes" and r["image"] in real_rgb_names]
    lines.append("### Real images at matched AGM-P2 byte budgets (mean ΔPSNR = AGM-P2 − reference)")
    lines.append("")
    lines.append("| Budget anchor | Images | vs JPEG mean ΔPSNR | AGM wins vs JPEG | vs WebP mean ΔPSNR | AGM wins vs WebP |")
    lines.append("|---|---:|---:|---:|---:|---:|")
    for q_target in MAIN_QUALITIES:
        sub = [r for r in match_agm if r["anchor"] == f"AGM-P2 q={q_target}"]
        if not sub:
            continue
        jf = [r for r in sub if r["jpeg_feasible"] and math.isfinite(r["delta_psnr_vs_jpeg_db"])]
        wf = [r for r in sub if r["webp_feasible"] and math.isfinite(r["delta_psnr_vs_webp_db"])]
        jd = statistics.mean(r["delta_psnr_vs_jpeg_db"] for r in jf) if jf else float("nan")
        wd = statistics.mean(r["delta_psnr_vs_webp_db"] for r in wf) if wf else float("nan")
        jw = sum(1 for r in sub if r["jpeg_feasible"] and r["delta_psnr_vs_jpeg_db"] > 0)
        ww = sum(1 for r in sub if r["webp_feasible"] and r["delta_psnr_vs_webp_db"] > 0)
        lines.append(f"| AGM-P2 q={q_target} bytes | {len(sub)} | {jd:+.2f} dB | {jw}/{len(jf)} | {wd:+.2f} dB | {ww}/{len(wf)} |")
    lines.append("")
    rev = [r for r in rd if r["direction"].startswith("match_JPEG") or r["direction"].startswith("match_WebP")]
    if rev:
        lines.append("### Real images at matched reference budgets (best AGM-P2 q∈1..99 ≤ budget)")
        lines.append("")
        lines.append("| Reference budget | Images | Mean ref PSNR | Mean best AGM-P2 PSNR | Mean ΔPSNR | AGM wins |")
        lines.append("|---|---:|---:|---:|---:|---:|")
        for direction in sorted({r["direction"] for r in rev}):
            sub = [r for r in rev if r["direction"] == direction and r["image"] in real_rgb_names
                   and r["agm_p2_best_q"] > 0 and math.isfinite(r["agm_p2_best_psnr_db"])]
            if not sub:
                continue
            is_jpg = direction.startswith("match_JPEG")
            deltas = [(r["delta_psnr_vs_jpeg_db"] if is_jpg else r["delta_psnr_vs_webp_db"]) for r in sub]
            refs = [(r["jpeg_psnr_db"] if is_jpg else r["webp_psnr_db"]) for r in sub]
            p2s = [r["agm_p2_best_psnr_db"] for r in sub]
            wins = sum(1 for d in deltas if d > 0)
            lines.append(f"| {direction.replace('match_', '').replace('_bytes', '').replace('_', ' ')} | {len(sub)} | "
                         f"{statistics.mean(refs):.2f} dB | {statistics.mean(p2s):.2f} dB | "
                         f"{statistics.mean(deltas):+.2f} dB | {wins}/{len(sub)} |")
        lines.append("")

    # Findings
    lines.append("## 4. Key Findings: V2 vs V1")
    lines.append("")
    real_l = [r for r in real_rgb_rows if r["codec"] == "AGM-L V2 RefTile t512 thr=1"]
    v1_l = {r["image"]: r for r in real_rgb_rows if r["codec"] == "AGM-L V1 (AGML)"}
    t512_wins = sum(1 for r in real_l if r["bytes"] < v1_l[r["image"]]["bytes"])
    t128_l = [r for r in real_rgb_rows if r["codec"] == "AGM-L V2 RefTile t128 thr=0"]
    t128_wins = sum(1 for r in real_l if r["bytes"] > 0 and
                    next(x for x in t128_l if x["image"] == r["image"])["bytes"] < v1_l[r["image"]]["bytes"])
    tot_v1 = sum(r["bytes"] for r in real_rgb_rows if r["codec"] == "AGM-L V1 (AGML)")
    tot_512 = sum(r["bytes"] for r in real_l)
    tot_128 = sum(r["bytes"] for r in t128_l)
    v1_enc = statistics.mean(r["encode_s"] for r in real_rgb_rows if r["codec"] == "AGM-L V1 (AGML)")
    v2_1t_enc = statistics.mean(r["encode_s"] for r in real_l)
    v2_0t_enc = statistics.mean(r["encode_s"] for r in real_rgb_rows if r["codec"] == "AGM-L V2 RefTile t512 thr=0")
    zlib_enc = statistics.mean(r["encode_s"] for r in real_rgb_rows if r["codec"] == "AGM-L V2 zlib L1 t128")

    lines.append(f"1. **Lossless size (AGM-L V2 `2.3ex` vs V1):** with large tiles (`--tile 512`), V2 RefTile is smaller "
                 f"on **{t512_wins}/{len(real_l)}** real images, totaling {_fmt_bytes(tot_512)} B vs V1's {_fmt_bytes(tot_v1)} B "
                 f"(**{100.0 * (1 - tot_512 / tot_v1):+.2f}%**). With the default 128-px tiles, predictor/RLS resets at tile "
                 f"boundaries cost compression on smooth/high-frequency images: V2 t128 wins {t128_wins}/{len(t128_l)} "
                 f"(total **{100.0 * (1 - tot_128 / tot_v1):+.2f}%** vs V1). Use `--tile 512` (or larger) when ratio matters most; "
                 "use smaller tiles when independent-tile random access / parallelism matters.")
    lines.append(f"2. **Lossless speed:** V1 is single-threaded C99 (mean {v1_enc*1e3:.1f} ms/image encode on real Gray/RGB images). "
                 f"V2 RefTile t512 single-threaded is {_speedup_phrase(v1_enc, v2_1t_enc)} V1 ({v2_1t_enc*1e3:.1f} ms), "
                 f"and with OpenMP (`--threads 0`) {_speedup_phrase(v1_enc, v2_0t_enc)} V1 ({v2_0t_enc*1e3:.1f} ms) on this {env['cpu_count']}-CPU machine "
                 "(V2 runs its sampled residual-entropy gate / adaptive selector even when routing to one tile). "
                 f"V2's zlib container baseline trades ratio for ~{v1_enc/zlib_enc:.0f}× faster encoding ({zlib_enc*1e3:.1f} ms).")
    noise_rows = {r["codec"]: r for r in rgb_gray_lossless if r["image"] == "syn_noise"}
    noise_gain = (100.0 * (1.0 - noise_rows["AGM-L V2 RefTile t512 thr=1"]["bytes"] /
                           noise_rows["AGM-L V1 (AGML)"]["bytes"])) if noise_rows else float("nan")
    lines.append(f"3. **Format & robustness gains in V2 AGM-L:** V1 `AGML` has a 9-byte header, 16-bit dimensions (≤65,535 px/side), "
                 "no checksums, and Gray/RGB only. V2 `AGM2` v2.3 has a 68-byte header + 24-byte/directory-entry tile table, "
                 "32-bit dimensions (≤256 MP), per-tile payload CRCs and reconstructed-pixel CRCs, RGBA with hidden-RGB "
                 "preservation, solid-tile and raw-storage modes, and bounded range-coder writes. On incompressible noise "
                 f"(`syn_noise`), V2's raw-storage gate avoids V1's range-coder expansion ({_fmt_pct(noise_gain)} smaller). "
                 "Conversely, on tiny/very-low-entropy images (`syn_vstep`, `syn_flat`), V2's fixed 92-byte container+directory "
                 "overhead makes a single-tile V2 stream larger than V1's minimal 9-byte-header stream.")
    edge_deltas = []
    for name in {r["image"] for r in lossy}:
        by_q_v1 = {r["quality"]: r for r in lossy if r["image"] == name and r["codec"] == "AGM-P V1 (AGMP)"}
        for r in lossy:
            if (r["image"] == name and r["codec"] == "AGM-P2 V2 candidate" and r["format_family"] == "AGP2"
                    and r["refinement_mode"] in ("8", "9") and r["quality"] in by_q_v1):
                edge_deltas.append(r["psnr_db"] - by_q_v1[r["quality"]]["psnr_db"])
    if edge_deltas:
        edge_txt = (f"improves PSNR by **{min(edge_deltas):+.2f} dB to {max(edge_deltas):+.2f} dB** "
                    f"across the {len(edge_deltas)} main-quality edge cases at ≤ V1 bytes")
    else:
        edge_txt = "improves PSNR at ≤ V1 bytes when selected"
    lines.append("4. **Lossy (AGM-P V2 / AGM-P2 vs V1 AGM-P):** on natural photographs and textures, P2's conservative selector "
                 "intentionally falls back to **byte-identical V1 `AGMP`** — so V2 lossy is not yet a general rate–distortion "
                 "improvement over V1 on photos. Where its narrow gates match (sparse, strong, axis-aligned step edges at "
                 f"60 ≤ q ≤ 91), P2's monotone isotonic edge projection {edge_txt} "
                 "(see `syn_vstep` / `syn_hstep`), and compact `AGP2` v2 stores flat RGB images exactly in 17 bytes "
                 "(vs 44–45 B lossy V1). P2 also adds lossy RGBA with a bit-exact lossless AGM-L alpha sidecar.")
    lines.append("5. **Release posture:** AGM-L V2 (implementation `2.3ex`) and AGM-P V2 (AGM-P2) publish together as **V2**. "
                 "These measurements support V2 as a robustness/RGBA/CRC release with lossless ratio parity at large tiles, "
                 "much faster zlib mode, and targeted lossy edge/flat-color gains — **not** a blanket \"V2 beats V1 on every "
                 "image and quality\" claim.")
    lines.append("")
    lines.append("---")
    lines.append("### Reproduce")
    lines.append("")
    lines.append("```sh")
    lines.append("python3 -m pip install -r requirements-dev.txt")
    lines.append("python3 benchmarks/benchmark_v2_vs_v1.py")
    lines.append("```")
    lines.append("")
    rel = "results/" if (path.parent / "results").is_dir() else ""
    lines.append(f"Raw per-run data: [`{rel}lossless.csv`]({rel}lossless.csv), "
                 f"[`{rel}lossy.csv`]({rel}lossy.csv), "
                 f"[`{rel}rate_distortion.csv`]({rel}rate_distortion.csv), "
                 f"[`{rel}summary.json`]({rel}summary.json).")
    lines.append("")
    path.write_text("\n".join(lines), encoding="utf-8")


def collect_stream_hashes(lossless: list[dict[str, Any]], lossy: list[dict[str, Any]]) -> dict[str, str]:
    hashes: dict[str, str] = {}
    for r in lossless:
        hashes[f"lossless|{r['image']}|{r['codec']}"] = r["sha256"]
    sweeps: dict[tuple[str, str], list[tuple[int, str]]] = {}
    for r in lossy:
        if r["codec"] in ("AGM-P V1 (AGMP)", "AGM-P2 V2 candidate"):
            if r["quality"] in MAIN_QUALITIES:
                hashes[f"lossy|{r['image']}|q={r['quality']}|{r['codec']}"] = r["sha256"]
            sweeps.setdefault((r["image"], r["codec"]), []).append((int(r["quality"]), r["sha256"]))
    for (image, codec), items in sweeps.items():
        items.sort(key=lambda t: t[0])
        payload = "".join(f"{q}:{h}\n" for q, h in items).encode("ascii")
        hashes[f"lossy_sweep_q1..99|{image}|{codec}|n={len(items)}"] = sha256_hex(payload)
    return hashes


def _gcc_version() -> str:
    try:
        out = subprocess.run(["cc", "--version"], capture_output=True, text=True, check=True).stdout
        return out.splitlines()[0]
    except Exception:
        return "unknown"


_INT_COLS = {"width", "height", "image_channels", "channels_coded", "raw_bytes_coded", "bytes",
             "tile_count", "quality", "payload_quality", "budget_bytes", "agm_v1_best_q", "agm_p2_best_q",
             "jpeg_q", "webp_q", "jpeg_bytes", "webp_bytes"}
_FLOAT_COLS = {"bits_per_pixel", "compression_ratio", "savings_vs_v1_pct", "encode_s", "decode_s",
               "encode_mpix_s", "decode_mpix_s", "psnr_db", "ssim", "agm_p2_same_q_psnr_db",
               "agm_p2_same_q_ssim", "agm_v1_best_psnr_db", "agm_p2_best_psnr_db", "jpeg_psnr_db",
               "webp_psnr_db", "delta_psnr_vs_jpeg_db", "delta_psnr_vs_webp_db"}
_BOOL_COLS = {"bit_exact", "alpha_exact", "jpeg_feasible", "webp_feasible"}


def _read_saved_run(out_dir: Path) -> tuple[list[dict[str, Any]], list[dict[str, Any]], list[dict[str, Any]], dict]:
    # Accept either a benchmark --out-dir (containing results/) or a flat archived results folder.
    res = out_dir if (out_dir / "summary.json").is_file() else out_dir / "results"
    summary = json.loads((res / "summary.json").read_text(encoding="utf-8"))

    def load_csv(name: str) -> list[dict[str, Any]]:
        with (res / name).open(newline="", encoding="utf-8") as f:
            out = []
            for row in csv.DictReader(f):
                rec: dict[str, Any] = {}
                for k, v in row.items():
                    if v == "" or v is None:
                        rec[k] = None
                    elif k in _INT_COLS:
                        rec[k] = int(v)
                    elif k in _FLOAT_COLS:
                        rec[k] = float(v)
                    elif k in _BOOL_COLS:
                        rec[k] = v == "True"
                    else:
                        rec[k] = v
                out.append(rec)
            return out

    return load_csv("lossless.csv"), load_csv("lossy.csv"), load_csv("rate_distortion.csv"), summary


def _hardening_parity_block(
    lossless: list[dict[str, Any]], lossy: list[dict[str, Any]], summary: dict, baseline_dir: Path
) -> list[str]:
    b_ll, b_lossy, _, b_summary = _read_saved_run(baseline_dir)
    cur_h = summary.get("stream_hashes") or collect_stream_hashes(lossless, lossy)
    ref_h = b_summary.get("stream_hashes") or collect_stream_hashes(b_ll, b_lossy)
    if cur_h != ref_h:
        diff = sorted(k for k in set(cur_h) | set(ref_h) if cur_h.get(k) != ref_h.get(k))
        raise SystemExit(f"❌ Baseline parity FAILED: {len(diff)} stream-hash keys differ (first: {diff[:5]})")

    def ratio(rows_a: list[dict[str, Any]], rows_b: list[dict[str, Any]], key_fn, field: str) -> tuple[float, float]:
        map_b = {key_fn(r): r[field] for r in rows_b
                 if str(r.get("codec", "")).startswith("AGM-") and r.get(field)}
        pairs = [(r[field], map_b[key_fn(r)]) for r in rows_a
                 if str(r.get("codec", "")).startswith("AGM-") and r.get(field) and key_fn(r) in map_b]
        rel = [a / b for a, b in pairs if b > 0]
        return statistics.median(rel), sum(a for a, _ in pairs) / sum(b for _, b in pairs)

    ll_key = lambda r: (r["image"], r["codec"])
    lo_key = lambda r: (r["image"], r["quality"], r["codec"])
    ll_e = ratio(lossless, b_ll, ll_key, "encode_s")
    ll_d = ratio(lossless, b_ll, ll_key, "decode_s")
    lo_e = ratio(lossy, b_lossy, lo_key, "encode_s")
    lo_d = ratio(lossy, b_lossy, lo_key, "decode_s")
    return [
        f"> **Hardening parity vs unmodified baseline:** all **{len(cur_h)}/{len(ref_h)}** stream & q=1..99 sweep "
        f"SHA-256 hashes match the pre-hardening `AGMCONTEXT` baseline (`{baseline_dir}`) exactly. "
        "AGM wall-clock ratios (hardened / unmodified, median [aggregate]): "
        f"lossless encode **{ll_e[0]:.3f}× [{ll_e[1]:.3f}×]**, lossless decode **{ll_d[0]:.3f}× [{ll_d[1]:.3f}×]**; "
        f"lossy encode **{lo_e[0]:.3f}× [{lo_e[1]:.3f}×]**, lossy decode **{lo_d[0]:.3f}× [{lo_d[1]:.3f}×]** "
        "(run sequentially on the same idle machine; ±5% is run-to-run noise)."
    ]


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--source-root", type=Path, default=REPO_ROOT,
                    help="Repository-style root containing versions/v1/{unified,agm-p} and versions/v2/{agm-l,agm-p}")
    ap.add_argument("--out-dir", type=Path, default=DEFAULT_OUT,
                    help="Directory for RESULTS_V2_VS_V1.md and results/*.csv|json")
    ap.add_argument("--render-from-results", type=Path, default=None, metavar="OUT_DIR",
                    help="Re-render RESULTS_V2_VS_V1.md from an existing OUT_DIR/results/*.csv|json without re-benchmarking")
    ap.add_argument("--compare-baseline", type=Path, default=None, metavar="BASELINE_OUT_DIR",
                    help="Verify stream_hashes match an unmodified baseline OUT_DIR and add timing-parity note to the report")
    ap.add_argument("--repeats", type=int, default=3, help="Timed repetitions (median reported)")
    ap.add_argument("--quick", action="store_true", help="Subset of images & q values for CI smoke testing")
    ap.add_argument("--skip-lossy", action="store_true", help="Only run lossless (fast baseline hash capture)")
    ap.add_argument("--check-hashes", type=Path, default=None,
                    help="Compare AGM stream SHA-256s against an earlier summary.json (regression check)")
    ap.add_argument("--save-hashes", type=Path, default=None,
                    help="Write only {stream_hashes: ...} JSON for later --check-hashes (supports --skip-lossy)")
    ap.add_argument("--hashes-only", action="store_true",
                    help="Fast AGM-only encode/decode + SHA-256 capture/verification (no PNG/WebP/JPEG, no timing)")
    args = ap.parse_args()

    if args.render_from_results:
        src_dir = args.render_from_results
        lossless, lossy, rd, summary = _read_saved_run(src_dir)
        if args.compare_baseline:
            summary["hardening_parity_md"] = _hardening_parity_block(lossless, lossy, summary, args.compare_baseline)
        dest = src_dir if src_dir.resolve() != args.out_dir.resolve() else args.out_dir
        dest.mkdir(parents=True, exist_ok=True)
        write_markdown_report(dest / "RESULTS_V2_VS_V1.md", lossless, lossy, rd, summary)
        print(f"Re-rendered report -> {dest / 'RESULTS_V2_VS_V1.md'}")
        return 0

    if args.compare_baseline:
        ap.error("--compare-baseline requires --render-from-results (run after both timed runs finish)")

    repeats = 1 if (args.quick or args.hashes_only) else max(1, args.repeats)
    print(f"Loading codecs from {args.source_root.resolve()} ...", flush=True)
    codecs = load_codecs(args.source_root.resolve())
    samples, corpus_kind = build_corpus(quick=args.quick)
    print(f"Corpus: {len(samples)} images ({corpus_kind}); repeats={repeats}; hashes_only={args.hashes_only}", flush=True)

    t_start = time.perf_counter()
    lossless = run_lossless(samples, codecs, repeats, hashes_only=args.hashes_only)
    lossy: list[dict[str, Any]] = []
    rd: list[dict[str, Any]] = []
    audit: dict[str, Any] = {"agp2_streams_checked": 0, "size_and_mse_guarantee_holds": True,
                             "standalone_v1_matches_unified": True, "p2_modes_seen": {}}
    lossy_evals = 0
    if not args.skip_lossy:
        lossy, rd, audit = run_lossy(samples, codecs, repeats, quick=args.quick, hashes_only=args.hashes_only)
        lossy_evals = len(samples) * (len(MAIN_QUALITIES) if args.quick else 99)
    elapsed = time.perf_counter() - t_start

    hashes = collect_stream_hashes(lossless, lossy)
    if args.save_hashes:
        args.save_hashes.parent.mkdir(parents=True, exist_ok=True)
        args.save_hashes.write_text(json.dumps({"stream_hashes": hashes}, indent=2) + "\n", encoding="utf-8")
        print(f"Saved {len(hashes)} stream hashes -> {args.save_hashes}")

    if args.check_hashes:
        ref = json.loads(args.check_hashes.read_text(encoding="utf-8"))["stream_hashes"]
        mismatches = []
        checked = 0
        for k, h in hashes.items():
            if k in ref:
                checked += 1
                if ref[k] != h:
                    mismatches.append(k)
        missing = sorted(set(ref) - set(hashes))
        if missing and not args.quick:
            print(f"❌ BITSTREAM COVERAGE MISMATCH: {len(missing)} baseline keys missing:")
            for k in missing[:10]:
                print("   ", k)
            return 1
        if missing:
            print(f"note: --quick checked {checked}/{len(ref)} baseline keys.")
        if mismatches or checked == 0:
            print(f"❌ BITSTREAM REGRESSION: {len(mismatches)}/{checked} entries differ:")
            for k in mismatches[:20]:
                print("   ", k)
            return 1
        print(f"✅ Bitstream regression check passed: {checked}/{checked} hash entries identical to baseline "
              f"(lossless + main-q streams + full q=1..99 sweep digests).")

    if args.hashes_only or (args.save_hashes and args.skip_lossy):
        if not args.skip_lossy:
            print(f"P2 audit: {audit['agp2_streams_checked']} AGP2 v1 edge streams checked; "
                  f"size+MSE contract holds={audit['size_and_mse_guarantee_holds']}; "
                  f"standalone V1 == unified V1: {audit['standalone_v1_matches_unified']}")
        print(f"Done in {elapsed:.1f}s (hash-capture/verify mode).")
        return 0

    import PIL
    summary = {
        "generated_utc": datetime.now(timezone.utc).strftime("%Y-%m-%d %H:%M:%S UTC"),
        "source_root": str(args.source_root.resolve()),
        "quick": args.quick,
        "repeats": repeats,
        "elapsed_s": round(elapsed, 2),
        "corpus_kind": corpus_kind,
        "lossy_evaluations": lossy_evals,
        "environment": {
            "platform": platform.platform(),
            "machine": platform.machine(),
            "cpu_count": os.cpu_count(),
            "compiler": _gcc_version(),
            "openmp": os.environ.get("OPENMP", "1"),
            "python": platform.python_version(),
            "numpy": np.__version__,
            "pillow": PIL.__version__,
        },
        "corpus": [{"name": s.name, "category": s.category, "width": s.width, "height": s.height,
                    "channels": s.channels, "raw_bytes": s.raw_bytes, "source": s.source} for s in samples],
        "p2_audit": audit,
        "stream_hashes": hashes,
    }

    out_dir = args.out_dir
    res_dir = out_dir / "results"
    res_dir.mkdir(parents=True, exist_ok=True)
    _write_csv(res_dir / "lossless.csv", lossless)
    _write_csv(res_dir / "lossy.csv", lossy)
    _write_csv(res_dir / "rate_distortion.csv", rd)
    (res_dir / "summary.json").write_text(json.dumps(summary, indent=2) + "\n", encoding="utf-8")
    write_markdown_report(out_dir / "RESULTS_V2_VS_V1.md", lossless, lossy, rd, summary)
    print(f"Done in {elapsed:.1f}s. Report -> {out_dir / 'RESULTS_V2_VS_V1.md'}", flush=True)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
