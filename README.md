# AGM (Anisotropic Geodesic Manifold) — image codecs and a file compressor

A from-first-principles mathematical image compression codec implemented in pure C99 with a Python SDK & CLI — plus the **AGM-T V1** general-purpose file compressor. Licensed under [MIT](LICENSE).

At the heart of AGM are **Four Mathematical Pillars** (below). They are the core engine of **both** generations in this repository: **AGM-L V1** (`AGML`) runs them directly, **AGM-L V2** (product **AGM-L2**, implementation **2.3ex**) embeds that same core inside its tiled, CRC-verified `AGM2` RefTile container, and Pillar IV's wavelet cones power **AGM-P** lossy coding in V1 and V2 alike.

- **`AGM-L` (Mathematically Lossless):** **100% bit-exact reconstruction** (`MSE = 0`, `max_abs_err = 0`). On the 10-real-image Gray/RGB benchmark corpus, V1 `AGML` is **21.05% smaller than `PNG-9 (optimize=True)`** and **4.79% smaller than `WebP-Lossless (method=6)`** in total bytes (winning 9/10 images against each); **AGM-L V2 RefTile (`--tile 512`)** is a further **+0.25% smaller than V1** (winning 9/10) while encoding **1.31–1.61× faster** — and adds lossless RGBA, checksums, and tiles.
- **`AGM-P` (`--quality 1..99`, Continuous/Perceptual Lossy):** Beats `JPEG (optimize=True)` by **+2.98 dB to +4.78 dB mean PSNR** at matched byte budgets across q=30..85 anchors (+3.97 dB at JPEG-q75 byte budget) with zero $8\times 8$ blocking artifacts. **AGM-P V2 (AGM-P2)** adds strictly size-and-MSE-verified step-edge refinement, 17-byte exact flat-color streams, and lossless alpha sidecars, falling back to the V1 bitstream whenever no candidate strictly wins.

See **[`benchmarks/RESULTS_V2_VS_V1.md`](benchmarks/RESULTS_V2_VS_V1.md)** for the full 16-image V2-vs-V1 report.

## Which format should I use?

| I want to… | Use | Python entry point |
|---|---|---|
| Store images losslessly, best ratio | **AGM-L V2** (`AGM2`, RefTile) | `from agm.v2 import agm_l` |
| Store images losslessly, maximum speed | **AGM-L V2** zlib engine | `agm_l.encode(img, level=1)` |
| Store images lossily, quality 1..99 | **AGM-P V2** (`AGP2` / `AGMP`) | `from agm.v2 import agm_p` |
| Read/write the frozen V1 image format | **AGM-L V1** (`AGML`) / **AGM-P V1** (`AGMP`) | `from agm.v1 import unified` |
| Compress arbitrary files (text, XML, archives) | **AGM-T V1** (`.agmt`) | `from agm.v1 import agm_t` |

**All releases in this repository**

| Release | Lossless | Lossy | Directories |
|---|---|---|---|
| **V2** (current) | **AGM-L V2** (AGM-L2, impl **2.3ex**, `AGM2` v2.3) | **AGM-P V2** (**AGM-P2**: `AGP2` / `AGMP` passthrough) | [`versions/v2/agm-l/`](versions/v2/agm-l/), [`versions/v2/agm-p/`](versions/v2/agm-p/) |
| **V1** | **AGM-L V1** (`AGML`) | **AGM-P V1** (`AGMP`) | [`versions/v1/unified/`](versions/v1/unified/), [`versions/v1/agm-p/`](versions/v1/agm-p/) |
| **AGM-T V1** | General-purpose **file** compressor (`.agmt`) — not an image format | — | [`versions/v1/agm-t/`](versions/v1/agm-t/) |

> **Versioning:** `2.3ex` is the development/implementation revision of AGM-L that
> **publishes as V2** (AGM-L V2 / AGM-L2). Its container stores format version `2.3`
> in the `AGM2` header; refer to the release as **V2**, not "v2.3".

## Contents

- [Which format should I use?](#which-format-should-i-use)
- [Quick start](#quick-start)
- [Integrating AGM into a project](#integrating-agm-into-a-project)
- [The Four Mathematical Pillars of AGM](#the-four-mathematical-pillars-of-agm)
- [Native binary format specifications](#native-binary-format-specifications)
- [V2 vs V1 — measured benchmark summary](#v2-vs-v1--measured-benchmark-summary)
- [API reference](#api-reference)
- [Repository layout](#repository-layout)
- [Additional notes](#additional-notes)

---

## Quick start

**Requirements:** Python 3.10+, a C99 compiler (`gcc`/`clang`), `make`, and zlib
headers (`zlib1g-dev` on Debian/Ubuntu) for AGM-L V2. OpenMP is enabled by
default for V2; `make -C agm build OPENMP=0` builds single-threaded.

```sh
git clone https://github.com/RestoBot0/agm.git
cd agm
python3 -m venv .venv && . .venv/bin/activate
pip install -r requirements-dev.txt

make -C agm build     # builds all five native libraries with -Wall -Wextra -Werror
make -C agm test      # pytest suite + AGM-T self-test + bitstream hash check
```

Then use the codecs from Python:

```python
import numpy as np
from PIL import Image

from agm.v2 import agm_l, agm_p      # AGM-L V2 (lossless), AGM-P V2 (lossy)
from agm.v1 import agm_t             # AGM-T V1 (general-purpose file codec)

img = np.asarray(Image.open("input.png"), dtype=np.uint8)   # (H,W) | (H,W,3) | (H,W,4)

# Lossless: bit-exact, CRC-verified, Gray / RGB / RGBA
data = agm_l.encode_reftile(img, tile=(512, 512), threads=0)
assert np.array_equal(agm_l.decode(data, threads=0), img)

# Lossy: quality 1..99
lossy = agm_p.encode(img, quality=85)
restored = agm_p.decode(lossy)

# Any bytes at all
frame = agm_t.encode(b"arbitrary file bytes")
assert agm_t.decode(frame) == b"arbitrary file bytes"
```

`img` is a NumPy `uint8` array: `(H, W)` for grayscale, `(H, W, 3)` for RGB, or
`(H, W, 4)` for RGBA.

Or from the command line:

```sh
python3 versions/v2/agm-l/agm_codec.py encode input.png out.agm --codec reftile --tile 512
python3 versions/v2/agm-l/agm_codec.py decode out.agm restored.png
python3 versions/v2/agm-p/agm_codec.py encode input.png lossy.agm --quality 85
python3 versions/v2/agm-p/agm_codec.py decode lossy.agm restored.png
python3 versions/v1/unified/agm_codec.py encode input.png v1.agm --quality 100
python3 versions/v1/agm-t/agmt.py encode archive.tar
```

## Integrating AGM into a project

There are three practical ways to use this repository, in increasing order of
control:

1. **As a checkout.** Clone the repository, run `make -C agm build`, and put the
   repository root on `PYTHONPATH` (or `sys.path`). Import the components through
   the `agm` namespace — `from agm.v2 import agm_l` — which loads each release's
   files by path, so identical file names in different releases never collide.
2. **Vendored.** Copy the `agm/` and `versions/` directories into your project.
   They are plain Python plus C sources with no build-time dependency on the
   rest of the repository; `make -C agm build` inside the vendored copy produces
   the same native libraries.
3. **Pure C.** Compile the C sources of the component you need directly into
   your application — `versions/v2/agm-l/agm_codec.c` + `agm_l1_core.c` for
   AGM-L V2, `versions/v1/unified/agm_codec.c` for V1. The C API is listed in
   the [API reference](#api-reference) below.

Notes that matter when integrating:

- **V2 is the current release.** `AGM2` (AGM-L V2) and `AGP2`/`AGL2` (AGM-P V2)
  carry per-tile and per-pixel CRC checks; V1 `AGML`/`AGMP` only detect a
  truncated range-coder stream.
- **Alpha needs V2.** V1 image codecs are grayscale/RGB only — RGBA input is
  encoded as RGB. Use AGM-L V2 (lossless alpha) or AGM-P V2 (lossy RGB + exact
  lossless alpha) when transparency matters.
- **Every decoder validates its input.** Headers, lengths, checksums, and
  buffer sizes are checked before any output is produced, and malformed streams
  raise a clear error instead of returning partial data.

---

## The Four Mathematical Pillars of AGM

**Where each pillar runs:**
- **Pillars I, II, III, and IV (range coding):** V1 `AGML` (`versions/v1/unified/agm_codec.c`) and V2 RefTile (`versions/v2/agm-l/agm_l1_core.c` — the V1 core embedded in V2).
- **Pillar IV (wavelet cones):** V1 `AGMP` (both `unified` and standalone `agm-p`) and V2 `AGM-P2`'s base/passthrough lossy stream.

### Pillar I: Continuous-Angle Riemannian Structure-Tensor Geodesic Ray-Tracing

Standard causal predictors (PNG's Paeth, JPEG-LS's MED) only check $0^\circ$ (horizontal) vs. $90^\circ$ (vertical) differences. In differential geometry, an image surface $I : \Omega \subset \mathbb{R}^2 \to \mathbb{R}$ has level sets (isophotes) whose local tangent $\mathbf{t}(\mathbf{x})$ is given by the minor eigenvector of the **Riemannian Structure Tensor**:

$$J(\mathbf{x}) = \sum_{k \in \mathcal{N}_c(\mathbf{x})} \omega_k \begin{pmatrix} (\partial_x I_k)^2 & (\partial_x I_k)(\partial_y I_k) \\ (\partial_x I_k)(\partial_y I_k) & (\partial_y I_k)^2 \end{pmatrix} = \begin{pmatrix} S_{xx} & S_{xy} \\ S_{xy} & S_{yy} \end{pmatrix}$$

Using the exact algebraic double-angle eigendecomposition:

$$\Delta = S_{xx} - S_{yy}, \qquad R = \sqrt{\Delta^2 + 4 S_{xy}^2}, \qquad \kappa = \frac{R}{S_{xx} + S_{yy} + 1} \in [0, 1)$$

AGM extracts the continuous isophote tangent $\mathbf{t} = (-2 S_{xy},\, \Delta + R)^T$, traces a ray $(x, y) - \tau\,\mathbf{t}$ backward into the causal boundary, interpolates at the sub-pixel intersection, and blends it by anisotropy $\kappa$ with the isotropic harmonic surface predictor.

---

### Pillar II: Non-Causal Target-Aware Bilateral Cross-Fiber Lifting (The Key Breakthrough)

Why do all standard causal predictors fail at sharp edges? Because when predicting pixel $(x, y)$ from causal neighbors $(x-1, y)$ and $(x, y-1)$, a causal predictor does not know the value at $(x, y)$ yet, so it cannot tell which neighbor lies on the same side of the edge as $(x, y)$.

**Except in channels 2 and 3 ($R$ and $B$)!**
Because AGM encodes the base manifold $G$ first in its entirety, when encoding or decoding pixel $(x, y)$ of channel $R$ (and subsequently $B$), the decoder **already knows the entire 2D plane $G(u, v)$**—including $G(x, y)$ at the target pixel itself, as well as future neighbors $G(x+1, y)$ and $G(x, y+1)$!

AGM exploits this asymmetry via **Target-Aware Bilateral Chrominance Lifting**:

$$\hat{R}_{\text{bilat}}(x, y) = G(x, y) + \frac{\sum_{k \in \mathcal{N}_c} w_k(x, y)\,\bigl(R(x_k, y_k) - G(x_k, y_k)\bigr)}{\sum_{k \in \mathcal{N}_c} w_k(x, y)}, \qquad w_k(x, y) = \frac{\gamma_k}{1 + \bigl(|G(x, y) - G(x_k, y_k)| / \tau\bigr)^2}$$

Notice that $|G(x, y) - G(x_k, y_k)|$ compares each causal neighbor's $G$ directly against the **already-known target $G(x, y)$**:
- If $(x, y)$ just crossed a sharp vertical boundary from $(x-1, y)$ so $|G(x, y) - G(x-1, y)|$ is large while $|G(x, y) - G(x, y-1)| \approx 0$, the bilateral weight on $(x-1, y)$ vanishes and chrominance is routed exclusively from the neighbor on the same physical surface sheet as $(x, y)$.
- Furthermore, when predicting $R(x, y)$ and $B(x, y)$, our online filter uses the **non-causal 2D Laplacians** $L_x(G) = 2G(x, y) - G(x-1, y) - G(x+1, y)$ and $L_y(G) = 2G(x, y) - G(x, y-1) - G(x, y+1)$ centered at $(x, y)$!

---

### Pillar III: Multi-PDE Expert Ensemble + Preconditioned Diagonal-Kalman RLS

At every pixel $(x, y)$, AGM evaluates a basis of geometric and PDE predictors:
- $P_{\text{geo}}$: Continuous-angle Structure-Tensor Geodesic Ray predictor
- $P_{\text{biharm}}$: Discrete 2D Biharmonic Thin-Plate Spline PDE ($\Delta^2 I = 0$) predictor
- $P_{\text{GAP}}$ & $P_{\text{MED}}$: Non-linear Gradient-Adjusted and Median Edge Clamping predictors
- $P_{\text{NL}}$: Causal Non-Local Context Hash template matcher
- $P_{\text{bilat-tight}}, P_{\text{bilat-wide}}$: Multi-scale Target-Aware Bilateral Fiber predictors (for $c \ge 1$)

These features $\boldsymbol{\phi}(x, y) \in \mathbb{R}^K$ are fused online at every single pixel by a **Two-Level (Global + 32 Directional-Activity Contexts) Preconditioned Diagonal-Kalman RLS Filter** that tracks per-coordinate feature variance $v_i \leftarrow \beta v_i + (1 - \beta)\phi_i^2$ with zero side-information overhead:

$$\hat{I}_c(x, y) = \mathop{\mathrm{clamp}}_{[0, 255]}\!\left(\left\lfloor P_{\text{base}} + \sum_{i=1}^{K} \bigl(w_{\text{global}, i} + w_{\text{ctx}(x, y), i}\bigr)\phi_i(x, y) + \frac{1}{2} \right\rfloor\right)$$

---

### Pillar IV: Heteroscedastic Scale-Conditioned Range Coding & Orthonormal Wavelet Cones

- **Exact Boundary Truncation & Hierarchical Context Mixing (`AGM-L`):** Since $I_c(x, y) \in [0, 255]$ and $\hat{I}_c(x, y) \in [0, 255]$, impossible residual magnitudes outside $[-\hat{I}_c,\, 255 - \hat{I}_c]$ are pruned with $0$ bits. Every binary decision is conditioned on the local heteroscedastic Laplace scale $\hat{\sigma}(x, y)$ (which for $R$ and $B$ includes the exact, already-decoded error magnitude $|e_G(x, y)|$ at the same pixel $(x, y)$) and encoded by blending **Coarse + Fine Dual-Rate Probability Models** $p_{\text{mix}} = \frac{1}{2}(p_{\text{coarse}} + p_{\text{fine}})$ in a 64-bit carryless Range Coder.
- **Block-Free $\ell_2$-Orthonormal Wavelet Cones & Guided Chroma Interpolation (`AGM-P`):** In lossy mode, AGM replaces JPEG's $8\times 8$ block DCT with a 4-level $\ell_2$-orthonormalized CDF 9/7 biorthogonal lifting wavelet across the full 2D manifold, Laplace Conditional-Expectation Centroid Reconstruction ($\mathbb{E}[w \mid q] = \mathrm{sgn}(q)(|q| + \delta_{\text{Laplace}})\Delta$
), cross-scale parent-child cone context arithmetic coding, and Full-Resolution Luma-Guided Joint-Bilateral Chroma Upsampling.

---

### How V2 builds on the Four Pillars (without replacing them)

V2 keeps the Four Pillars intact (`agm_l1_core.c` is the V1 lossless core) and adds a container and selection layer around them:

- **AGM-L V2 (`AGM2`, implementation 2.3ex)**
  - **Tiled container:** 68-byte header + 24-byte/tile directory, independent tiles with per-tile payload and reconstructed-pixel CRC-32 checks, OpenMP tile parallelism, 32-bit dimensions (≤256 MP in C; ≤100 MP in the Python decoder), and **RGBA** support (RGB through Pillars I–IV + a separate lossless alpha plane, preserving hidden RGB under `alpha=0`).
  - **Adaptive RefTile selector:** samples predictive residual entropy on eligible multi-tile RGB jobs — routing very-low-entropy images to a single full-image tile (avoiding predictor/RLS resets at tile boundaries), near-random noise to raw storage (avoiding range-coder expansion), and intermediate content to multi-tile coding where eligible RGB tiles can use independent prior-10 Wavefront channel streams. Solid-color tiles and raw-pixel tiles round out the per-tile modes.
  - **Alternative zlib engine:** DEFLATE over AGM scanline filters inside the same CRC-verified `AGM2` container for ~24× faster encoding than V1 when throughput matters more than ratio.
- **AGM-P V2 (AGM-P2)**
  - Evaluates V1's Pillar-IV wavelet stream first. Only when an image matches narrow gates (spatially constant color, or sparse, strong, axis-aligned flat-plateau step edges at 60 ≤ q ≤ 91) does it try an `AGP2` candidate — monotone isotonic edge projection (modes 8/9) or a 17-byte exact flat-color record (v2) — and **keeps it only if complete size ≤ V1 and MSE is strictly lower**. Otherwise it emits the V1 `AGMP` bytes unchanged.
  - Lossy RGBA pairs the lossy RGB stream with a bit-exact lossless `AGML` alpha sidecar (`AGP2` mode 0).

---

## Native Binary Format Specifications

### V1 `.agm`: `AGML` and `AGMP`

Every V1 `.agm` file begins with a compact big-endian binary header identifying either **`AGML` (Mathematically Bit-Exact Lossless)** or **`AGMP` (Perceptual Wavelet Lossy)**, followed by the 64-bit carryless binary range-coded bitstream. V1 supports 8-bit grayscale and RGB up to 65,535 px per side and has no alpha channel or CRC.

#### Mode A: `AGM-L` V1 (Lossless Bit-Exact, `--quality 100`)
```
Offset  Size      Type       Description
------  --------  ---------  --------------------------------------------------
0..3    4 bytes   ASCII      Magic bytes: "AGML" (0x41, 0x47, 0x4D, 0x4C)
4..5    2 bytes   uint16_be  Image width W in pixels ((buf[4] << 8) | buf[5])
6..7    2 bytes   uint16_be  Image height H in pixels ((buf[6] << 8) | buf[7])
8       1 byte    uint8      Channels C (1 = 8-bit Grayscale, 3 = 24-bit RGB)
9..N    Variable  bitstream  64-bit Carryless Range-Coded Geodesic + RLS stream
```

#### Mode B: `AGM-P` V1 (Perceptual Wavelet Lossy, `--quality 1..99`)
```
Offset  Size      Type       Description
------  --------  ---------  --------------------------------------------------
0..3    4 bytes   ASCII      Magic bytes: "AGMP" (0x41, 0x47, 0x4D, 0x50)
4..5    2 bytes   uint16_be  Image width W in pixels ((buf[4] << 8) | buf[5])
6..7    2 bytes   uint16_be  Image height H in pixels ((buf[6] << 8) | buf[7])
8       1 byte    uint8      Channels C (1 = 8-bit Grayscale, 3 = 24-bit RGB)
9       1 byte    uint8      Quality parameter Q (1..99)
10      1 byte    uint8      Chroma subsampling flag (0 = 4:4:4, 1 = 4:2:0 Guided)
11..N   Variable  bitstream  64-bit Carryless Range-Coded CDF 9/7 Wavelet stream
```

### V2 `AGM2` (AGM-L V2, format version 2.3)

`AGM2` wraps tile payloads in a **68-byte big-endian header** followed by a **24-byte-per-tile directory** and the tile payloads. All multi-byte integers are big-endian.

```
Offset  Size      Type       Description
------  --------  ---------  --------------------------------------------------
0..3    4 bytes   ASCII      Magic bytes: "AGM2"
4       1 byte    uint8      Format major version (2)
5       1 byte    uint8      Format minor version (3; decoder accepts <= 3)
6..7    2 bytes   uint16_be  Header size in bytes (68)
8       1 byte    uint8      Flags (0)
9       1 byte    uint8      Channels C (1 = Gray, 3 = RGB, 4 = RGBA)
10      1 byte    uint8      Bit depth (8)
11      1 byte    uint8      Transform (0 = none; 1 = color transform for zlib RGB/RGBA)
12..15  4 bytes   uint32_be  Image width W (W * H <= 256 Mi pixels)
16..19  4 bytes   uint32_be  Image height H
20..23  4 bytes   uint32_be  Requested tile width
24..27  4 bytes   uint32_be  Requested tile height
28..31  4 bytes   uint32_be  Tile columns
32..35  4 bytes   uint32_be  Tile rows
36..39  4 bytes   uint32_be  Tile count N
40..47  8 bytes   uint64_be  Directory offset (68)
48..55  8 bytes   uint64_be  Payload offset (68 + 24 * N)
56..59  4 bytes   uint32_be  Full-image reconstructed-pixel CRC
60..63  4 bytes   uint32_be  Header CRC (bytes 0..59, four zero bytes, bytes 64..67)
64..67  4 bytes   uint32_be  Directory CRC32C (over all 24 * N directory bytes)
```

Each **24-byte directory entry** at `68 + 24 * tile_id`:

```
Offset  Size      Type       Description
------  --------  ---------  --------------------------------------------------
0..7    8 bytes   uint64_be  Absolute offset of this tile's payload
8..11   4 bytes   uint32_be  Stored payload byte length
12..15  4 bytes   uint32_be  Reconstructed tile-pixel CRC
16..19  4 bytes   uint32_be  Payload CRC32C
20      1 byte    uint8      Tile codec (0=raw residual, 1=zlib, 2=AGML/RefTile core, 3=raw pixels, 4=solid color)
21..23  3 bytes   uint8      Reserved (0)
```

### Other V2 / AGM-T containers

- **`AGP2` v1 (24-byte big-endian header):** target quality, channels, refinement mode (`0` = RGBA bundle with lossless `AGML` alpha sidecar; `8` = vertical-edge / x-gradient isotonic projection; `9` = horizontal-edge / y-gradient; `0..7` legacy modes decodable), payload lengths, and **CRC-32** checksums.
- **`AGP2` v2 (17 bytes for RGB):** exact flat-color stream with dimensions, channel sample(s), quality metadata, and **CRC-16**; emitted only when strictly smaller than V1.
- **`AGL2` (32-byte header):** lossless RGBA bundle of separate `AGML` RGB + `AGML` alpha streams with **CRC-32** checks (decodable by `agm.v2.agm_p`).
- **`AGMT` v1 (14-byte `>4sBBII` header):** AGM-T V1 general file frame (`magic`, `version=1`, `codec` ∈ {0 `stored`, 1 `BWT+PPM`, 2 `XML`, 3 `chunked`, 4 `AGM-CM`}, `raw_len`, IEEE **CRC-32**).

### Compatibility & alpha matrix

| Stream magic | Produced by | Channels | Integrity | Decoded by |
|---|---|---|---|---|
| `AGML` | V1 unified (`q=100`), P2 (`q=100`) | Gray, RGB | Range-coder truncation check | `agm.v1.unified`, `agm.v2.agm_p` |
| `AGMP` | V1 unified (`q=1..99`), standalone `agm-p`, P2 passthrough | Gray, RGB | Range-coder truncation check | `agm.v1.unified`, `agm.v1.agm_p`, `agm.v2.agm_p` |
| `AGP2` v1 / v2 | P2 (edge / RGBA / exact flat color) | Gray, RGB, RGBA | **CRC-32** (v1) / **CRC-16** (v2) | `agm.v2.agm_p` |
| `AGL2` | P2 lossless RGBA bundle | RGBA | **CRC-32** | `agm.v2.agm_p` |
| `AGM2` (v2.3) | **AGM-L V2** (`2.3ex`) | Gray, RGB, RGBA | Payload + pixel **CRC-32 / CRC32C** | **`agm.v2.agm_l` only** |
| `AGMT` (v1) | AGM-T V1 (arbitrary bytes) | n/a | **CRC-32** | `agm.v1.agm_t` |

**Alpha warning:** V1 image codecs have no alpha channel. Passing RGBA arrays to V1 encodes RGB only (`encode_file` warns when dropping transparency). Use **AGM-L V2** (lossless) or **AGM-P2** `q=1..99` (lossy RGB + lossless alpha) whenever transparency matters.

---

## V2 vs V1 — Measured Benchmark Summary

Full methodology, per-image tables, matched-byte RD curves, and raw CSV/JSON:
**[`benchmarks/RESULTS_V2_VS_V1.md`](benchmarks/RESULTS_V2_VS_V1.md)**.

16-image corpus (10 real Gray/RGB scikit-image images + RGBA logo + 5 synthetic edge/flat/noise/RGBA cases), 3 timed repetitions after warmup, GCC 12.2 `-O3 -Werror`, 2-CPU Linux x86-64. Positive savings = smaller file.

| Lossless codec (10 real Gray/RGB images) | Total bytes | vs V1 | vs PNG-9 | Enc MPix/s | Dec MPix/s |
|---|---:|---:|---:|---:|---:|
| AGM-L V1 (`AGML`) | 1,416,493 | — | **+21.05%** | 2.78 | 2.75 |
| **AGM-L V2 RefTile `--tile 512`** | **1,412,892** | **+0.25%** (wins 9/10) | **+21.25%** | **3.55–3.87** | 3.57–3.65 |
| AGM-L V2 RefTile `--tile 128` | 1,439,652 | −1.63% | +19.76% | 5.88 | 5.61 |
| AGM-L V2 zlib L1 (default CLI engine) | 1,912,149 | −34.99% | −6.58% | **61.58** | **89.53** |
| PNG-9 (`optimize=True`) | 1,794,141 | −26.66% | — | 9.32 | 87.52 |
| WebP-Lossless (`method=6`, `exact=True`) | 1,487,744 | −5.03% | +17.08% | 0.08 | 77.75 |

**Honest takeaways:**
- **AGM-L V2:** use `--codec reftile --tile 512` for best ratio (wins 9/10 real images vs V1, 1.31× faster single-threaded / 1.61× with OpenMP; **+0.67%** across all 14 Gray/RGB images including synthetics). Default `--tile 128` trades ~1.6% ratio for independent-tile parallelism/random access; `zlib` trades ~35% ratio for ~24× faster encoding. V2's raw-storage gate wins on noise (**+3.68%**); its 92-byte minimum container loses to V1's 9-byte header on tiny/near-constant images (`syn_flat` 95 B vs 52 B). On RGBA `logo` (500²), V2 stores all 4 channels in **91,978 B** vs PNG-9's 170,295 B and WebP-LL's 103,674 B.
- **AGM-P V2:** across all **1,584** corpus encodes (16 images × q=1..99), P2 passes through byte-identical V1 `AGMP` **1,264** times — not a blanket photo RD upgrade. All **23** emitted `AGP2` v1 edge streams held size ≤ V1 and strictly lower MSE (+0.24 to +0.67 dB at q=75/85); flat RGB uses exact 17-byte `AGP2` v2 (vs 44–45 B lossy V1).
- **Bitstream regression checks:** [`benchmarks/results/baseline_hashes.json`](benchmarks/results/baseline_hashes.json) pins 304 reference stream and q=1..99 sweep hashes so CI fails on any unintended change to encoded bytes.

---

## API reference

### Python SDK (via the `agm` namespace)

Import components from the repository root — no `sys.path` edits or `importlib`
boilerplate, and no collisions between same-named `agm_codec.py` files:

```python
import numpy as np
from PIL import Image
from agm.v2 import agm_l, agm_p          # AGM-L V2 (impl 2.3ex), AGM-P V2 (AGM-P2)
from agm.v1 import unified as agm_v1, agm_t

img = np.asarray(Image.open("input.png"), dtype=np.uint8)  # Gray (H,W), RGB (H,W,3), or RGBA (H,W,4)

# 1. AGM-L V2 lossless (RefTile; bit-exact + CRC-verified, supports RGBA)
v2_bytes = agm_l.encode_reftile(img, tile=(512, 512), threads=0)
assert np.array_equal(agm_l.decode(v2_bytes, threads=0), img)

# 2. AGM-L V2 fast zlib container
fast_bytes = agm_l.encode(img, tile=(128, 128), level=1, threads=0)

# 3. AGM-P V2 lossy (q=1..99; exact alpha sidecar for RGBA; q=100 -> AGML Gray/RGB only)
lossy_bytes = agm_p.encode(img, quality=85)
lossy_img = agm_p.decode(lossy_bytes)
print(agm_p.get_info(lossy_bytes))

# 4. AGM V1 unified (Gray/RGB; q=100 -> AGML lossless, 1..99 -> AGMP lossy)
v1_bytes = agm_v1.encode(img[..., :3] if img.ndim == 3 else img, quality=100)

# 5. AGM-T V1 general file compression (any bytes)
frame = agm_t.encode(b"arbitrary file bytes")
assert agm_t.decode(frame) == b"arbitrary file bytes"
```

Each component module can also still be run/imported standalone from inside its own
directory (e.g. `cd versions/v2/agm-l && python3 -c "import agm_codec"`).

### Command-line interfaces

```sh
# AGM-L V2 — best ratio (RefTile, 512-px tiles) or fast default (zlib)
python3 versions/v2/agm-l/agm_codec.py encode input.png out.agm --codec reftile --tile 512 --threads 0
python3 versions/v2/agm-l/agm_codec.py encode input.png fast.agm
python3 versions/v2/agm-l/agm_codec.py info out.agm
python3 versions/v2/agm-l/agm_codec.py decode out.agm restored.png --threads 0

# AGM-P V2 — lossy q=1..99 (or q=100 for AGML Gray/RGB)
python3 versions/v2/agm-p/agm_codec.py encode input.png lossy.agm --quality 85
python3 versions/v2/agm-p/agm_codec.py decode lossy.agm restored.png

# AGM V1 — unified lossless (q=100) / lossy (q=1..99)
python3 versions/v1/unified/agm_codec.py encode input.png v1.agm --quality 100
python3 versions/v1/unified/agm_codec.py decode v1.agm restored.png

# AGM-T V1 — general file compression
python3 versions/v1/agm-t/agmt.py encode archive.tar
python3 versions/v1/agm-t/agmt.py info archive.tar.agmt
python3 versions/v1/agm-t/agmt.py decode archive.tar.agmt
```

### Pure C99 APIs

V1 unified (`versions/v1/unified/agm_codec.h`, link `agm_codec.c -lm`):

```c
#include "agm_codec.h"

size_t cap = width * height * channels * 2 + 65536;
uint8_t *agm_buf = malloc(cap);
size_t agm_bytes = agm_encode(rgb_pixels, width, height, channels, 100, agm_buf, cap);

/* Probe dimensions first, allocate w*h*ch, then decode. */
int w, h, ch;
if (agm_decode(agm_buf, agm_bytes, NULL, &w, &h, &ch) == 0) {
    uint8_t *decoded_pixels = malloc((size_t)w * h * ch);
    int status = agm_decode(agm_buf, agm_bytes, decoded_pixels, &w, &h, &ch);
    free(decoded_pixels);
}
free(agm_buf);
```

AGM-L V2 (`versions/v2/agm-l/agm_codec.h`, compile `agm_codec.c agm_l1_core.c -lz -lm`, plus `-fopenmp` when OpenMP is enabled):

```c
#include "agm_codec.h"

size_t cap = agm_v2_bound(width, height, channels, 512, 512);
uint8_t *buf = malloc(cap), *pixels_out = malloc((size_t)width * height * channels);
size_t written = 0;
agm_v2_status_t s = agm_v2_encode_reftile(pixels, (size_t)width * height * channels,
                                          width, height, channels, 512, 512, 0,
                                          buf, cap, &written);
if (s == AGM_V2_OK)
    s = agm_v2_decode(buf, written, pixels_out, (size_t)width * height * channels, 0);
free(buf);
free(pixels_out);
```

### Reproduce benchmarks & verify bitstreams

```sh
make -C agm benchmark          # ~9 min: full 3-repeat corpus -> benchmarks/RESULTS_V2_VS_V1.md + results/
make -C agm benchmark-quick    # ~1 min smoke run -> benchmarks/output/quick/

python3 benchmarks/benchmark_v2_vs_v1.py --hashes-only \
    --check-hashes benchmarks/results/baseline_hashes.json
```

---

## Repository Layout

Every release folder contains only component subdirectories and a release README.
All tests live under `tests/`; the `agm/` package provides a single Python namespace.

```text
agm/                             Python namespace: agm.v1.{unified,agm_p,agm_t}, agm.v2.{agm_l,agm_p} (lazy)
  Makefile                       Multi-component build / test / benchmark / clean (make -C agm ...)
versions/
  README.md                      Release index
  v1/
    README.md                    V1 release overview
    unified/                     Original V1 codec: agm_codec.{c,h,py} (AGML + AGMP), Makefile
    agm-p/                       Standalone AGM-P V1: agm_p.py + AGMP C core + PNG preconditioners
    agm-t/                       AGM-T V1 general file compressor (.agmt): agmt.py, agmt_codec.py, PPM/CM backends, Makefile, RESULTS_V1.md
  v2/
    README.md                    V2 release overview (publishes as V2; AGM-L impl 2.3ex)
    agm-l/                       AGM-L V2 (AGM-L2): AGM2 container, RefTile + zlib, agm_l1_core.{c,h}
    agm-p/                       AGM-P V2 (AGM-P2): AGP2 v1/v2 selector + V1 AGML/AGMP compatibility
benchmarks/
  README.md                      Benchmark guide
  benchmark_v2_vs_v1.py          V2-vs-V1 + PNG/WebP/JPEG harness
  RESULTS_V2_VS_V1.md            Full generated report
  results/                       CSV/JSON results + baseline_hashes.json (CI bitstream regression manifest)
tests/                           Entire pytest/unittest suite (cross-version, safety, AGM-T, package, docs, agm_l2/)
requirements-dev.txt             Python dependencies for tests and benchmarks
```

---

## Additional Notes

- **PNG scanline preconditioners (experimental):** `compress_universal` (V1 unified, P2) and `compress_png_lattice` / `compress_png_manifold` (standalone `agm-p`) produce standard PNGs with bounded pixel error — separate from native `.agm` streams.
- **Security & robustness:** C decoders validate headers before writing output parameters, bound range-coder reads/writes and reject truncated streams, allocate width-dependent buffers on the heap rather than as stack VLAs, and enforce payload/pixel CRC checks on V2 containers; AGM-T validates frame fields and raises `AgmtError` on malformed input. All six C libraries build under `-Wall -Wextra -Werror` with both `OPENMP=1` and `OPENMP=0`, and `tests/` covers valid, truncated, bit-flipped, short-buffer, and NULL-argument inputs. Continuous coverage-guided fuzzing (libFuzzer / OSS-Fuzz) is still recommended before accepting untrusted uploads.

---

*From the creativity to the code, I truly thank the Arena.ai Agent that made this all possible. Alongside the indomitable human spirit and determination, AGM was born.*
