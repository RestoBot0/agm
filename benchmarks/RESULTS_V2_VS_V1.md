# AGM Image Formats — V2 vs V1 Benchmark Report

*Generated 2026-12-05 16:36:36 UTC by `benchmarks/benchmark_v2_vs_v1.py`.*

> **Hardening parity vs unmodified baseline:** all **336/336** stream & q=1..99 sweep SHA-256 hashes match the pre-hardening `AGMCONTEXT` baseline (`benchmarks/results/unmodified_baseline`) exactly. AGM wall-clock ratios (hardened / unmodified, median [aggregate]): lossless encode **1.016× [1.022×]**, lossless decode **1.021× [1.021×]**; lossy encode **1.015× [1.007×]**, lossy decode **1.019× [1.014×]** (run sequentially on the same idle machine; ±5% is run-to-run noise).

> **Versioning note:** implementation **2.3ex** (`AGM-L2-2.3ex`) is the development revision of AGM-L that publishes as **V2** (`AGM-L V2`, on-disk magic `AGM2`, format version `2.3`). `AGM-P2` (AGM-P V2) uses conservative candidate selection: unless its sparse-edge selector or compact flat-color path wins strictly, it emits the V1 `AGMP` bitstream unchanged.

## Environment & Methodology

- **Machine / OS:** Linux-6.1.158+-x86_64-with-glibc2.36, 2 logical CPUs
- **Compiler:** `cc (Debian 12.2.0-14+deb12u1) 12.2.0`; OpenMP=1
- **Python / NumPy / Pillow:** 3.11.2 / 2.4.6 / 13.0.0
- **Corpus:** scikit-image 0.26.0 bundled data/ + deterministic synthetic (16 images). Timings are medians of 3 measured runs after 1 warmup, executed sequentially in one process.
- **Correctness:** every lossless stream is asserted bit-exact (`np.array_equal`); every emitted `AGP2` v1 edge-refined stream is asserted to satisfy P2's contract (complete size ≤ same-quality V1 **and** strictly lower MSE).
- **Alpha honesty:** V1 has no RGBA support (its wrapper drops alpha). For RGBA images, V1 is timed on the RGB channels only (`channels_coded=3`); V2 AGM-L codes all 4 channels losslessly, including hidden RGB under `alpha=0`. Aggregate totals below separate RGB/gray from RGBA.

## 1. Lossless Summary (Gray + RGB images)

Aggregated over the **10 real Gray/RGB standard images** (exact byte sums; positive savings = smaller file):

| Codec | Total bytes | Savings vs V1 | Savings vs PNG-9 | Mean enc MPix/s | Mean dec MPix/s | Bit-exact |
|---|---:|---:|---:|---:|---:|:---:|
| AGM-L V1 (AGML) | 1,416,493 | +0.00% | +21.05% | 2.78 | 2.75 | ✅ |
| AGM-L V2 zlib L1 t128 | 1,912,149 | -34.99% | -6.58% | 61.58 | 89.53 | ✅ |
| AGM-L V2 zlib L9 t512 | 1,839,798 | -29.88% | -2.54% | 11.76 | 60.41 | ✅ |
| AGM-L V2 RefTile t128 thr=0 | 1,439,652 | -1.63% | +19.76% | 5.88 | 5.61 | ✅ |
| AGM-L V2 RefTile t512 thr=1 | 1,412,892 | +0.25% | +21.25% | 3.55 | 3.64 | ✅ |
| AGM-L V2 RefTile t512 thr=0 | 1,412,892 | +0.25% | +21.25% | 3.87 | 3.65 | ✅ |
| AGM-L V2 RefTile-EX t512 thr=0 | 1,412,892 | +0.25% | +21.25% | 3.83 | 3.57 | ✅ |
| PNG-9 (optimize) | 1,794,141 | -26.66% | +0.00% | 9.32 | 87.52 | ✅ |
| WebP-Lossless (m=6) | 1,487,744 | -5.03% | +17.08% | 0.08 | 77.75 | ✅ |

Aggregated over **all Gray + RGB images (real + synthetic edge/flat/noise)**:

| Codec | Total bytes | Savings vs V1 | Wins vs V1 (images) |
|---|---:|---:|---:|
| AGM-L V1 (AGML) | 1,621,008 | +0.00% | — (baseline) |
| AGM-L V2 zlib L1 t128 | 2,111,519 | -30.26% | 1/14 |
| AGM-L V2 zlib L9 t512 | 2,037,298 | -25.68% | 2/14 |
| AGM-L V2 RefTile t128 thr=0 | 1,636,943 | -0.98% | 2/14 |
| AGM-L V2 RefTile t512 thr=1 | 1,610,183 | +0.67% | 10/14 |
| AGM-L V2 RefTile t512 thr=0 | 1,610,183 | +0.67% | 10/14 |
| AGM-L V2 RefTile-EX t512 thr=0 | 1,610,183 | +0.67% | 10/14 |
| PNG-9 (optimize) | 1,992,725 | -22.93% | 2/14 |
| WebP-Lossless (m=6) | 1,684,568 | -3.92% | 5/14 |

### Per-image lossless sizes (bytes) — real images

| Image | Dims | V1 AGML | V2 RefTile t128 | V2 RefTile t512 (1T) | V2 zlib L1 | PNG-9 | WebP-LL | Best V2 vs V1 |
|---|---|---:|---:|---:|---:|---:|---:|---:|
| astronaut | 512×512×3 | 306,835 | 311,969 | 306,629 | 472,941 | 422,355 | 326,438 | +0.07% |
| coffee | 600×400×3 | 316,525 | 319,475 | 315,046 | 460,246 | 441,801 | 336,030 | +0.47% |
| chelsea | 451×300×3 | 144,595 | 148,275 | 145,093 | 220,235 | 218,916 | 153,422 | -0.34% |
| camera | 512×512×1 | 117,182 | 119,485 | 116,943 | 152,306 | 139,507 | 123,720 | +0.20% |
| page | 384×191×1 | 36,828 | 37,612 | 36,493 | 45,503 | 42,436 | 38,944 | +0.91% |
| text | 448×172×1 | 38,863 | 40,197 | 38,719 | 48,057 | 42,639 | 41,306 | +0.37% |
| coins | 384×303×1 | 65,230 | 66,922 | 64,926 | 82,080 | 74,906 | 67,406 | +0.47% |
| grass | 512×512×1 | 206,923 | 209,797 | 206,262 | 220,887 | 214,867 | 211,134 | +0.32% |
| gravel | 512×512×1 | 177,929 | 180,662 | 177,523 | 202,875 | 193,341 | 187,758 | +0.23% |
| phantom | 400×400×3 | 5,583 | 5,258 | 5,258 | 7,019 | 3,373 | 1,586 | +5.82% |

### Per-image lossless sizes (bytes) — synthetic selector cases

| Image | V1 AGML | V2 RefTile t128 | V2 RefTile t512 (1T) | V2 zlib L1 | V2 RefTile t512 tiles | V2 t512 vs V1 |
|---|---:|---:|---:|---:|---:|---:|
| syn_vstep | 120 | 243 | 243 | 1,132 | 1 | -102.50% |
| syn_hstep | 128 | 253 | 253 | 1,132 | 1 | -97.66% |
| syn_flat | 52 | 95 | 95 | 334 | 1 | -82.69% |
| syn_noise | 204,215 | 196,700 | 196,700 | 196,772 | 1 | +3.68% |

### RGBA lossless (full 4 channels, hidden RGB under alpha=0 preserved)

| Image | Dims | V1 (RGB only, alpha dropped) | V2 RefTile t512 thr=0 (RGBA) | V2 zlib L1 (RGBA) | PNG-9 (RGBA) | WebP-LL (RGBA) |
|---|---|---:|---:|---:|---:|---:|
| logo | 500×500×4 | 91,835 *(RGB only)* | 91,978 | 229,450 | 170,295 | 103,674 |
| syn_rgba_hidden | 128×128×4 | 52,434 *(RGB only)* | 51,583 | 56,795 | 57,279 | 49,350 |

## 2. Lossy Summary — V1 AGM-P vs V2 AGM-P2 Candidate

- **P2 selector activity across all 1584 lossy encodes:** `AGMP` passthrough (=V1) × 1264, `AGP2` v1 mode 0 (RGBA + lossless alpha) × 198, `AGP2` v1 mode 8 (vertical edge) × 11, `AGP2` v1 mode 9 (horizontal edge) × 12, `AGP2` v2 exact flat color × 99
- **P2 size-and-MSE contract:** ✅ held on all 23 emitted AGP2 v1 edge streams
- **Standalone `versions/v1/agm-p` vs unified V1 `AGMP`:** ✅ byte-identical on every Gray/RGB encode

### Same-quality comparison at q = 75 and q = 85 (RGB/Gray images)

**Quality q = 75**

| Image | V1 bytes | V1 PSNR | V1 SSIM | P2 stream | P2 bytes | P2 PSNR | P2 SSIM | ΔPSNR (P2−V1) | JPEG PSNR | WebP PSNR |
|---|---:|---:|---:|---|---:|---:|---:|---:|---:|---:|
| astronaut | 23,072 | 34.78 | 0.9338 | `AGMP (=V1)` | 23,072 | 34.78 | 0.9338 | +0.00 dB | 34.00 | 34.56 |
| coffee | 26,264 | 33.69 | 0.9120 | `AGMP (=V1)` | 26,264 | 33.69 | 0.9120 | +0.00 dB | 32.43 | 33.28 |
| chelsea | 10,054 | 35.74 | 0.9370 | `AGMP (=V1)` | 10,054 | 35.74 | 0.9370 | +0.00 dB | 35.97 | 35.27 |
| camera | 23,483 | 36.70 | 0.9513 | `AGMP (=V1)` | 23,483 | 36.70 | 0.9513 | +0.00 dB | 35.08 | 36.38 |
| page | 11,491 | 35.48 | 0.9540 | `AGMP (=V1)` | 11,491 | 35.48 | 0.9540 | +0.00 dB | 38.33 | 36.12 |
| text | 5,793 | 36.20 | 0.9157 | `AGMP (=V1)` | 5,793 | 36.20 | 0.9157 | +0.00 dB | 37.22 | 36.18 |
| coins | 14,778 | 35.34 | 0.9264 | `AGMP (=V1)` | 14,778 | 35.34 | 0.9264 | +0.00 dB | 35.17 | 35.67 |
| grass | 68,302 | 32.97 | 0.9703 | `AGMP (=V1)` | 68,302 | 32.97 | 0.9703 | +0.00 dB | 29.87 | 34.35 |
| gravel | 47,938 | 33.80 | 0.9639 | `AGMP (=V1)` | 47,938 | 33.80 | 0.9639 | +0.00 dB | 33.06 | 34.56 |
| phantom | 7,946 | 43.23 | 0.9774 | `AGMP (=V1)` | 7,946 | 43.23 | 0.9774 | +0.00 dB | 40.01 | 45.49 |
| syn_vstep | 419 | 48.76 | 0.9977 | `AGP2 8` | 399 | 49.43 | 0.9986 | +0.67 dB | 55.78 | 45.69 |
| syn_hstep | 397 | 48.76 | 0.9977 | `AGP2 9` | 391 | 49.43 | 0.9986 | +0.67 dB | 56.65 | 46.04 |
| syn_flat | 44 | 52.90 | 1.0000 | `AGP2 constant` | 17 | ∞ (exact) | 1.0000 | +∞ (exact) | 52.90 | 52.16 |
| syn_noise | 37,245 | 13.04 | 0.5590 | `AGMP (=V1)` | 37,245 | 13.04 | 0.5590 | +0.00 dB | 12.48 | 12.67 |

**Quality q = 85**

| Image | V1 bytes | V1 PSNR | V1 SSIM | P2 stream | P2 bytes | P2 PSNR | P2 SSIM | ΔPSNR (P2−V1) | JPEG PSNR | WebP PSNR |
|---|---:|---:|---:|---|---:|---:|---:|---:|---:|---:|
| astronaut | 39,288 | 37.57 | 0.9574 | `AGMP (=V1)` | 39,288 | 37.57 | 0.9574 | +0.00 dB | 35.51 | 36.40 |
| coffee | 45,943 | 36.83 | 0.9514 | `AGMP (=V1)` | 45,943 | 36.83 | 0.9514 | +0.00 dB | 34.14 | 35.48 |
| chelsea | 18,857 | 39.35 | 0.9696 | `AGMP (=V1)` | 18,857 | 39.35 | 0.9696 | +0.00 dB | 37.68 | 37.83 |
| camera | 38,764 | 41.63 | 0.9796 | `AGMP (=V1)` | 38,764 | 41.63 | 0.9796 | +0.00 dB | 37.76 | 40.35 |
| page | 17,474 | 40.68 | 0.9821 | `AGMP (=V1)` | 17,474 | 40.68 | 0.9821 | +0.00 dB | 42.76 | 40.08 |
| text | 11,687 | 40.47 | 0.9634 | `AGMP (=V1)` | 11,687 | 40.47 | 0.9634 | +0.00 dB | 39.05 | 39.08 |
| coins | 24,877 | 40.20 | 0.9693 | `AGMP (=V1)` | 24,877 | 40.20 | 0.9693 | +0.00 dB | 57.23 | 39.49 |
| grass | 101,405 | 38.73 | 0.9919 | `AGMP (=V1)` | 101,405 | 38.73 | 0.9919 | +0.00 dB | 35.24 | 38.77 |
| gravel | 78,114 | 39.02 | 0.9883 | `AGMP (=V1)` | 78,114 | 39.02 | 0.9883 | +0.00 dB | 35.46 | 38.65 |
| phantom | 10,941 | 48.32 | 0.9920 | `AGMP (=V1)` | 10,941 | 48.32 | 0.9920 | +0.00 dB | 43.70 | 49.86 |
| syn_vstep | 556 | 53.80 | 0.9990 | `AGP2 8` | 504 | 54.04 | 0.9992 | +0.24 dB | 55.78 | 48.24 |
| syn_hstep | 530 | 53.80 | 0.9990 | `AGP2 9` | 501 | 54.04 | 0.9992 | +0.24 dB | 56.65 | 48.35 |
| syn_flat | 45 | ∞ (exact) | 1.0000 | `AGP2 constant` | 17 | ∞ (exact) | 1.0000 | both exact | 52.90 | 52.90 |
| syn_noise | 50,143 | 13.10 | 0.5673 | `AGMP (=V1)` | 50,143 | 13.10 | 0.5673 | +0.00 dB | 12.63 | 12.70 |

## 3. Matched-Byte Rate–Distortion vs JPEG & WebP

For each P2 stream at quality `q`, JPEG (`optimize=True`, q∈1..100) and WebP (`method=6`, q∈0..100) are searched for the highest quality that fits in **≤ the same byte budget**. Conversely, for JPEG/WebP reference budgets (q=75, 90), AGM-P2 picks the **exact Pareto-best** quality across the full q=1..99 sweep that fits in ≤ that budget.

### Real images at matched AGM-P2 byte budgets (mean ΔPSNR = AGM-P2 − reference)

| Budget anchor | Images | vs JPEG mean ΔPSNR | AGM wins vs JPEG | vs WebP mean ΔPSNR | AGM wins vs WebP |
|---|---:|---:|---:|---:|---:|
| AGM-P2 q=30 bytes | 10 | +3.18 dB | 10/10 | +0.37 dB | 7/10 |
| AGM-P2 q=50 bytes | 10 | +2.98 dB | 10/10 | -0.34 dB | 7/10 |
| AGM-P2 q=75 bytes | 10 | +4.02 dB | 10/10 | -0.96 dB | 8/10 |
| AGM-P2 q=85 bytes | 10 | +4.78 dB | 9/10 | -0.72 dB | 8/10 |
| AGM-P2 q=95 bytes | 10 | +3.26 dB | 7/10 | +3.23 dB | 9/10 |

### Real images at matched reference budgets (best AGM-P2 q∈1..99 ≤ budget)

| Reference budget | Images | Mean ref PSNR | Mean best AGM-P2 PSNR | Mean ΔPSNR | AGM wins |
|---|---:|---:|---:|---:|---:|
| JPEG q75 | 10 | 35.11 dB | 39.08 dB | +3.97 dB | 10/10 |
| JPEG q90 | 10 | 41.67 dB | 43.88 dB | +2.22 dB | 8/10 |
| WebP q75 | 10 | 36.19 dB | 35.66 dB | -0.53 dB | 7/10 |
| WebP q90 | 10 | 42.13 dB | 41.18 dB | -0.95 dB | 6/10 |

## 4. Key Findings: V2 vs V1

1. **Lossless size (AGM-L V2 `2.3ex` vs V1):** with large tiles (`--tile 512`), V2 RefTile is smaller on **9/10** real images, totaling 1,412,892 B vs V1's 1,416,493 B (**+0.25%**). With the default 128-px tiles, predictor/RLS resets at tile boundaries cost compression on smooth/high-frequency images: V2 t128 wins 1/10 (total **-1.63%** vs V1). Use `--tile 512` (or larger) when ratio matters most; use smaller tiles when independent-tile random access / parallelism matters.
2. **Lossless speed:** V1 is single-threaded C99 (mean 95.8 ms/image encode on real Gray/RGB images). V2 RefTile t512 single-threaded is 1.31× faster than V1 (73.0 ms), and with OpenMP (`--threads 0`) 1.61× faster than V1 (59.7 ms) on this 2-CPU machine (V2 runs its sampled residual-entropy gate / adaptive selector even when routing to one tile). V2's zlib container baseline trades ratio for ~24× faster encoding (3.9 ms).
3. **Format & robustness gains in V2 AGM-L:** V1 `AGML` has a 9-byte header, 16-bit dimensions (≤65,535 px/side), no checksums, and Gray/RGB only. V2 `AGM2` v2.3 has a 68-byte header + 24-byte/directory-entry tile table, 32-bit dimensions (≤256 MP), per-tile payload CRCs and reconstructed-pixel CRCs, RGBA with hidden-RGB preservation, solid-tile and raw-storage modes, and bounded range-coder writes. On incompressible noise (`syn_noise`), V2's raw-storage gate avoids V1's range-coder expansion (+3.68% smaller). Conversely, on tiny/very-low-entropy images (`syn_vstep`, `syn_flat`), V2's fixed 92-byte container+directory overhead makes a single-tile V2 stream larger than V1's minimal 9-byte-header stream.
4. **Lossy (AGM-P V2 / AGM-P2 vs V1 AGM-P):** on natural photographs and textures, P2's conservative selector intentionally falls back to **byte-identical V1 `AGMP`** — so V2 lossy is not yet a general rate–distortion improvement over V1 on photos. Where its narrow gates match (sparse, strong, axis-aligned step edges at 60 ≤ q ≤ 91), P2's monotone isotonic edge projection improves PSNR by **+0.24 dB to +0.67 dB** across the 4 main-quality edge cases at ≤ V1 bytes (see `syn_vstep` / `syn_hstep`), and compact `AGP2` v2 stores flat RGB images exactly in 17 bytes (vs 44–45 B lossy V1). P2 also adds lossy RGBA with a bit-exact lossless AGM-L alpha sidecar.
5. **Release posture:** AGM-L V2 (implementation `2.3ex`) and AGM-P V2 (AGM-P2) publish together as **V2**. These measurements support V2 as a robustness/RGBA/CRC release with lossless ratio parity at large tiles, much faster zlib mode, and targeted lossy edge/flat-color gains — **not** a blanket "V2 beats V1 on every image and quality" claim.

---
### Reproduce

```sh
python3 -m pip install -r requirements-dev.txt
python3 benchmarks/benchmark_v2_vs_v1.py
```

Raw per-run data: [`results/lossless.csv`](results/lossless.csv), [`results/lossy.csv`](results/lossy.csv), [`results/rate_distortion.csv`](results/rate_distortion.csv), [`results/summary.json`](results/summary.json).
