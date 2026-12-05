# AGM (Anisotropic Geodesic Manifold) Native Codecs (`.agm`)

From-first-principles image compression in portable **C99** with Python SDKs and CLIs,
plus the **AGM-T Lite V1** general-purpose file compressor. Licensed under [MIT](LICENSE).

This repository contains both published image generations side by side:

| Release | Lossless | Lossy | Directory |
|---|---|---|---|
| **V2** (current) | **AGM-L V2** (product **AGM-L2**, dev/implementation **2.3ex**, wire magic `AGM2` v2.3) | **AGM-P V2** (**AGM-P2**: `AGP2` / `AGMP` passthrough) | [`versions/v2/agm-l/`](versions/v2/agm-l/), [`versions/v2/agm-p/`](versions/v2/agm-p/) |
| **V1** | **AGM-L V1** (`AGML`) | **AGM-P V1** (`AGMP`, unified + standalone) | [`versions/v1/`](versions/v1/), [`versions/v1/agm-p/`](versions/v1/agm-p/) |
| File compression | — | — (always lossless) | [`agm-t/`](agm-t/) — **AGM-T Lite V1** (`.agmt`, general byte streams, not an image format) |

> **Versioning:** `2.3ex` is the development/implementation revision of AGM-L that
> **publishes as V2** (AGM-L V2 / AGM-L2). Its container stores format version `2.3`
> in the `AGM2` header; refer to the release as **V2**, not "v2.3".

---

## V2 vs V1 — measured benchmark summary

Full methodology, per-image tables, matched-byte rate–distortion curves, and raw CSV/JSON:
**[`benchmarks/RESULTS_V2_VS_V1.md`](benchmarks/RESULTS_V2_VS_V1.md)**
(pre-hardening unmodified `AGMCONTEXT` run preserved in
[`benchmarks/results/unmodified_baseline/`](benchmarks/results/unmodified_baseline/)).

Measured on **16 images** (10 real Gray/RGB images from scikit-image's bundled data +
RGBA logo + 5 deterministic synthetic edge/flat/noise/RGBA cases), 3 timed repetitions
after warmup, GCC 12.2 `-O3 -Werror`, 2-CPU Linux x86-64:

### Lossless (10 real Gray/RGB images, exact byte sums)

| Codec | Total bytes | vs V1 | vs PNG-9 | Enc MPix/s | Dec MPix/s |
|---|---:|---:|---:|---:|---:|
| AGM-L V1 (`AGML`) | 1,416,493 | — | **+21.05%** | 2.78 | 2.75 |
| **AGM-L V2 RefTile `--tile 512`** | **1,412,892** | **+0.25%** (wins 9/10) | **+21.25%** | **3.55–3.87** | 3.57–3.65 |
| AGM-L V2 RefTile `--tile 128` (multi-tile) | 1,439,652 | −1.63% | +19.76% | 5.88 | 5.61 |
| AGM-L V2 zlib L1 (default CLI engine) | 1,912,149 | −34.99% | −6.58% | **61.58** | **89.53** |
| PNG-9 (`optimize=True`) | 1,794,141 | −26.66% | — | 9.32 | 87.52 |
| WebP-Lossless (`method=6`, `exact=True`) | 1,487,744 | −5.03% | +17.08% | 0.08 | 77.75 |

*(Positive "vs" = smaller file. Both V1 and V2 RefTile t512 beat WebP-Lossless on 9/10
real images by ~5% in total bytes while encoding ~45× faster than Pillow's WebP `method=6`.
**Hardening parity:** all **336/336** full-run stream hashes are byte-identical to the
unmodified `AGMCONTEXT` baseline; median AGM encode/decode time delta is +1.5–2.1%,
within run-to-run noise.)*

### What V2 actually changes

- **AGM-L V2 (implementation 2.3ex)**
  - **Ratio & speed:** at `--tile 512`, RefTile matches/slightly beats V1 ratio
    (**9/10** real images, **+0.25%** total; **+0.67%** across all 14 Gray/RGB images
    including synthetics) while encoding **1.31× faster** single-threaded and
    **1.61× faster** with OpenMP (`--threads 0`). Default `--tile 128` resets predictors
    more often (−1.63% vs V1) in exchange for independent-tile parallelism/random access.
  - **Fast mode:** the zlib container engine encodes **~24× faster** than V1
    (mean 3.9 ms vs 95.8 ms/image; 61.6 MPix/s) at a ~35% size penalty — useful for
    low-latency capture/scratch.
  - **Robustness & features:** adds **RGBA** (bit-exact including hidden RGB under
    `alpha=0`; on `logo` 500², V2 stores all 4 channels in 91,978 B vs PNG-9's 170,295 B
    and WebP-LL's 103,674 B — almost the same size as V1's *RGB-only* 91,835 B),
    32-bit dimensions up to **256 MP** (V1: ≤65,535 px/side), per-tile payload + decoded-pixel
    **CRC-32** verification, and a raw-storage gate that avoids range-coder expansion on
    noise (**+3.68%** on `syn_noise`).
  - **Honest trade-off:** V2's 68-byte header + 24-byte/tile directory (92 B minimum)
    loses to V1's 9-byte header on tiny/near-constant images (`syn_flat` 95 B vs 52 B).
- **AGM-P V2 (AGM-P2)**
  - **Conservative candidate selection:** across all **1,584** corpus encodes
    (16 images × q=1..99), P2 emits byte-identical V1 `AGMP` **1,264** times. V2 lossy
    is **not** a general rate–distortion upgrade on natural photos yet.
  - **Guaranteed wins where selected:** sparse, strong axis-aligned step edges at
    60 ≤ q ≤ 91 trigger `AGP2` v1 mode 8/9 (monotone isotonic edge projection) **only**
    if complete size ≤ V1 and MSE is strictly lower — verified on **all 23** emitted
    edge streams (+0.24 to +0.67 dB PSNR at q=75/85 on `syn_vstep`/`syn_hstep`).
  - **Exact flat color:** `AGP2` v2 stores constant RGB images exactly in **17 B**
    (vs 44–45 B lossy V1; 52 B V1 lossless).
  - **Lossy RGBA:** lossy RGB + bit-exact lossless `AGML` alpha sidecar (`AGP2` mode 0;
    `AGL2` lossless RGBA bundle also decodable). `quality=100` (`AGML`) explicitly
    rejects RGBA rather than silently dropping alpha — use AGM-L V2 for lossless RGBA.
- **AGM-P vs JPEG & WebP (same in V1 and V2 passthrough):** at matched byte budgets on
  the 10 real images, AGM-P leads JPEG (`optimize=True`) by **+2.98 to +4.78 dB** mean
  PSNR across q=30..85 anchors (+3.97 dB at JPEG-q75 byte budget), and trails WebP
  (`method=6`) by 0.34–0.96 dB at mid qualities (leads by +0.37 dB at q=30 and +3.23 dB
  at q=95). See the RD tables in the report for per-image wins.

---

## Repository layout

```text
versions/
  v1/                  Unified AGM V1: agm_codec.{c,h,py} (AGML + AGMP), Makefile
    agm-p/             Standalone AGM-P V1: agm_p.py + AGMP C core (byte-identical AGMP output)
  v2/
    agm-l/             AGM-L V2 (AGM-L2, implementation 2.3ex): AGM2 container, RefTile + zlib, 23 tests
    agm-p/             AGM-P V2 (AGM-P2): AGP2 v1/v2 selector + V1 AGML/AGMP compatibility
agm-t/                 AGM-T Lite V1 general-purpose file compressor (stored/BWT+PPM/X34J/chunked/AGM-CM)
benchmarks/            V2-vs-V1 harness, RESULTS_V2_VS_V1.md, CSV/JSON, 304-hash golden baseline manifest
tests/                 Cross-version, safety/truncation/canary, RGBA, and AGM-T pytest suites
scripts/verify_all.sh  One-shot build + smoke verification across all components
PROVENANCE.md          Upstream zip hashes, directory mapping, every hardening change & verification evidence
```

---

## Quick start

### 1. Install & build

Requires Python 3.10+, a C99 compiler (`gcc`/`clang`), `make`, and zlib headers
(`zlib1g-dev` on Debian/Ubuntu) for AGM-L V2. OpenMP is used by default for V2
(`OPENMP=0` builds single-threaded).

```sh
python3 -m venv .venv && . .venv/bin/activate
pip install -r requirements-dev.txt
make build          # builds all 5 components with -Wall -Wextra -Werror (portable -O3)
sh scripts/verify_all.sh
make test           # pytest suites + AGM-L V2 unittest + AGM-T selftest + quick 304-hash check
```

### 2. Command-line usage

```sh
# AGM-L V2 — best compression ratio (RefTile, large tiles, OpenMP auto-threads)
python3 versions/v2/agm-l/agm_codec.py encode input.png out.agm --codec reftile --tile 512 --threads 0

# AGM-L V2 — fast zlib container (default engine: --codec zlib --level 1 --tile 128)
python3 versions/v2/agm-l/agm_codec.py encode input.png fast.agm
python3 versions/v2/agm-l/agm_codec.py info out.agm
python3 versions/v2/agm-l/agm_codec.py decode out.agm restored.png --threads 0

# AGM-P V2 — lossy q=1..99 (AGP2 when strictly better, else exact V1 AGMP; RGBA keeps exact alpha)
python3 versions/v2/agm-p/agm_codec.py encode input.png lossy.agm --quality 85
python3 versions/v2/agm-p/agm_codec.py decode lossy.agm restored.png

# AGM V1 — unified lossless (q=100) / lossy (q=1..99); grayscale/RGB only
python3 versions/v1/agm_codec.py encode input.png v1.agm --quality 100
python3 versions/v1/agm_codec.py decode v1.agm restored.png

# AGM-T Lite V1 — general file compression (any file type)
python3 agm-t/agmt_lite.py encode archive.tar
python3 agm-t/agmt_lite.py decode archive.tar.agmt
```

### 3. Python SDK

Three image components name their module `agm_codec.py`; import by file path (or run
inside the component directory) so they don't collide in `sys.modules`:

```python
import importlib.util
import numpy as np
from PIL import Image

spec = importlib.util.spec_from_file_location("agm_l2", "versions/v2/agm-l/agm_codec.py")
agm_l2 = importlib.util.module_from_spec(spec)
spec.loader.exec_module(agm_l2)

img = np.asarray(Image.open("input.png"), dtype=np.uint8)  # Gray (H,W), RGB (H,W,3), or RGBA (H,W,4)
stream = agm_l2.encode_reftile(img, tile=(512, 512), threads=0)
assert np.array_equal(agm_l2.decode(stream, threads=0), img)  # bit-exact, CRC-verified
```

All Python wrappers validate `uint8` dtype/shape/headers before allocating, enforce
a decode pixel cap (100 MP in Python; 256 MP in the C AGM-L V2 container), grow encode
buffers on demand, and rebuild stale `.so` files via `make` when C sources change.

### 4. Reproduce the benchmark

```sh
make benchmark          # ~9 min: 3-repeat full corpus -> benchmarks/RESULTS_V2_VS_V1.md + results/
make benchmark-quick    # ~1 min smoke run -> benchmarks/output/quick/

# Verify every hardened stream matches the frozen pre-hardening baseline (304/304 entries):
python3 benchmarks/benchmark_v2_vs_v1.py --hashes-only \
    --check-hashes benchmarks/results/baseline_hashes.json
```

---

## Format & compatibility matrix

| Stream magic | Produced by | Channels | Dimensions | Integrity | Decoded by |
|---|---|---|---|---|---|
| `AGML` | V1 (`q=100`), P2 (`q=100`) | Gray, RGB | 1..65,535 px/side | Range-coder truncation check (no CRC) | V1, P2 |
| `AGMP` | V1 (`q=1..99`), standalone `agm-p`, P2 passthrough | Gray, RGB | 1..65,535 px/side | Range-coder truncation check | V1, standalone `agm-p`, P2 |
| `AGP2` v1 | P2 (edge modes 8/9; RGBA mode 0 + `AGML` alpha sidecar) | Gray, RGB, RGBA | 1..65,535 px/side | Header + payload **CRC-32** | P2 |
| `AGP2` v2 | P2 exact flat color | Gray, RGB | 1..65,535 px/side | **CRC-16** | P2 |
| `AGL2` | P2 lossless RGBA bundle | RGBA | 1..65,535 px/side | **CRC-32** | P2 |
| `AGM2` (v2.3) | **AGM-L V2** (`2.3ex`: zlib / RefTile / RefTile-EX) | Gray, RGB, RGBA | ≤256 MP (≤100 MP in Python) | Per-tile payload + pixel **CRC-32** | **AGM-L V2 only** |
| `AGMT` (v1) | AGM-T Lite V1 (arbitrary bytes) | n/a (byte stream) | uint32 raw length per frame | **CRC-32** | `agm-t/` |

**Alpha warning:** AGM V1 has no alpha channel. Passing RGBA arrays to V1 encodes RGB
only; `encode_file` warns when dropping transparency. Use **AGM-L V2** (lossless) or
**AGM-P2** `q=1..99` (lossy RGB + lossless alpha) whenever transparency matters.

---

## How AGM works

### Shared lossless predictor & entropy core (V1 `AGML` → V2 RefTile)

1. **Continuous-angle Riemannian structure-tensor geodesic prediction.** Beyond
   horizontal/vertical differences (Paeth/MED), AGM estimates the local isophote tangent
   from the minor eigenvector of the structure tensor
   $J = \begin{pmatrix} S_{xx} & S_{xy} \\ S_{xy} & S_{yy} \end{pmatrix}$ via the exact
   double-angle eigendecomposition $\Delta = S_{xx}-S_{yy}$, $R = \sqrt{\Delta^2+4S_{xy}^2}$,
   $\kappa = R/(S_{xx}+S_{yy}+1)$, traces $(x,y)-\tau\,\mathbf{t}$ back into the causal
   neighborhood at sub-pixel precision, and blends by anisotropy $\kappa$ with an
   isotropic harmonic predictor.
2. **Target-aware bilateral cross-channel lifting.** Once plane $G$ is fully decoded,
   predicting $R$ and $B$ at $(x,y)$ can weight causal neighbors $(R-G)$ by similarity
   to the **already-known target** $G(x,y)$ — routing chrominance from the same side of
   sharp edges — using non-causal 2D Laplacians of $G$ centered at $(x,y)$:
   $$w_k = \frac{\gamma_k}{1 + \bigl(|G(x,y)-G(x_k,y_k)|/\tau\bigr)^2}.$$
3. **Multi-PDE expert ensemble + preconditioned diagonal-Kalman RLS.** Geodesic,
   biharmonic thin-plate ($\Delta^2 I = 0$), GAP, MED, causal non-local hash-template,
   and multi-scale bilateral predictors are fused online by a global + 32
   directional-activity-context RLS filter with zero transmitted weights.
4. **Boundary-truncated, heteroscedastic context-mixed range coding.** Impossible
   residuals outside $[-\hat{I}, 255-\hat{I}]$ cost zero bits; binary decisions are
   conditioned on local Laplace scale (including exact $|e_G(x,y)|$ for chroma) with
   coarse+fine dual-rate probability mixing in a 64-bit carryless range coder.

### What V2 (`AGM2`, implementation 2.3ex) adds around that core

- **Tiled container:** 68-byte header + 24-byte/tile directory, independent tiles with
  per-tile payload and reconstructed-pixel CRC-32, OpenMP tile parallelism, RGBA plane
  support, solid-color tiles, and raw tile storage.
- **Adaptive RefTile selector:** samples predictive residual entropy on eligible
  multi-tile RGB jobs — routing very-low-entropy images to a single full-image tile
  (avoiding tile-reset overhead), near-random noise to raw storage (avoiding coder
  expansion), and intermediate content to independent multi-tile coding where eligible
  RGB tiles can use prior-10 Wavefront channel streams.
- **Alternative zlib engine:** standard DEFLATE over AGM scanline filters inside the
  same CRC-verified `AGM2` container for high-throughput encode/decode.

### AGM-P lossy (V1 & V2)

Replaces JPEG's $8\times 8$ block DCT with a full-image 4-level $\ell_2$-orthonormal
CDF 9/7 lifting wavelet, Laplace conditional-expectation deadzone reconstruction
$\hat{w} = \mathrm{sgn}(q)(|q|+\delta_{\text{Laplace}})\Delta$, cross-scale parent–child
cone context range coding, and full-resolution luma-guided joint-bilateral 4:2:0 chroma
upsampling (RGB at q < 90; 4:4:4 at q ≥ 90). **AGM-P2** layers strictly verified
isotonic step-edge refinement (modes 8/9), exact flat-color coding (v2), and lossless
alpha sidecars on top, falling back to the V1 bitstream whenever no candidate strictly
wins on both size and MSE.

### PNG scanline preconditioners (experimental utilities)

`compress_universal` / `compress_png_lattice` / `compress_png_manifold` produce standard
PNGs whose Paeth/lattice residuals are preconditioned for bounded pixel error — separate
from the native `.agm` formats.

---

## Security & robustness notes

C decoders and Python wrappers were hardened during V2 integration (see
[`PROVENANCE.md`](PROVENANCE.md) for the full audit and 304/304 bitstream-equivalence
proof): bounded range-coder reads/writes with truncation rejection, header validation
before output-parameter writes, heap allocation in place of width-dependent stack VLAs,
manifold-encoder passthrough fallback on allocation failure, CRC enforcement on V2
containers, and malformed-frame `AgmtError` handling in AGM-T. Both `OPENMP=1` and
`OPENMP=0` builds pass all 55 pytest/unittest tests + 8 subtests under `-Werror`, and
an AddressSanitizer + UndefinedBehaviorSanitizer pass over ~850 valid, truncated,
bit-flipped, undersized-buffer, and NULL-argument calls across all 6 C libraries
reported zero sanitizer errors. Continuous coverage-guided fuzzing (e.g., libFuzzer /
OSS-Fuzz in CI) remains a recommended next step before exposing decoders directly to
hostile network uploads.

---

*From the creativity to the code, I truly thank the Arena.ai Agent that made this all possible. Alongside the indomitable human spirit and determination, AGM was born.*
