# Provenance & Change Log (`AGMCONTEXT` → repository)

This document records where the V2 / AGM-T sources came from, how they map into
this repository, and every change made during integration and hardening.

## 1. Upstream artifacts

| Artifact | Location / ID | SHA-256 | Verification |
|---|---|---|---|
| `AGMCONTEXT.zip` (259,135 B) | Google Drive file `12e3mTaM8ImiCAj5qw7ncO49B0T8FCPoK` (parent folder `0AF7JEFLIXzGIUk9PVA`) | `f44a2c103a52b2cc9b9bb0116ee2fcb7ad03e44748b036288679d2014a519258` | Unpacked to `AGM-Combined-2.3ex/` |
| `PROVENANCE_AGM-L2_V2_2.3ex_Source.zip` (inside `AGM-L2-2.3ex/`) | Nested inside `AGMCONTEXT.zip` | `f204763456ed6516e9d117f92f290e4109664173ff4da69948cbae7fe9bee9c9` | Contents under `VERSIONS/V2/AGM-L2/` verified **byte-identical** to `AGM-Combined-2.3ex/AGM-L2-2.3ex/` (`agm_codec.c/.h/.py`, `agm_l1_core.c/.h`, `agm_bilateral_lut.h`, `Makefile`, `README.md`, `tests/`) prior to hardening |

The nested `.sha256` file shipped inside the bundle references an absolute path
(`/home/user/AGM-L2_V2_2.3ex_Source.zip`); verify against the hash above using
relative paths instead of `sha256sum -c` on that file verbatim.

Pre-built `.so` binaries and `__pycache__/` from the zip were **not** committed;
all shared libraries are rebuilt from C source with `-Wall -Wextra -Werror`.

## 2. Directory mapping

| Bundle path | Repository path | Role |
|---|---|---|
| *(pre-existing repo `versions/v1/`)* | `versions/v1/unified/` | Unified AGM V1 (`AGML` lossless + `AGMP` lossy) |
| `AGM-P/v1/` | `versions/v1/agm-p/` | Standalone AGM-P V1 (`AGMP` lossy + PNG preconditioners) |
| `AGM-L2-2.3ex/` | `versions/v2/agm-l/` | **AGM-L V2** (product **AGM-L2**, implementation **2.3ex**, wire magic `AGM2` v2.3) |
| `AGM-P/P2/` | `versions/v2/agm-p/` | **AGM-P V2** (**AGM-P2**: `AGMP` passthrough / `AGP2` v1+v2 / `AGML` / `AGL2`) |
| `AGM-T-Lite-V1/` *(upstream transfer name)* | `versions/v1/agm-t/` | **AGM-T V1** general-purpose file compressor (not an image format; "Lite" was packaging-only for transfer) |
| `VERIFY_ALL.sh` | `scripts/verify_all.sh` | Adapted to repository paths |

`AGM3` was not part of `AGMCONTEXT.zip` (excluded upstream per prior instruction).
Stale AGM-T V35 recovery notes referencing nonexistent `src/`, `docs/`, `recovered/`,
and AGM3 cutpoints were replaced with accurate `versions/v1/agm-t/README.md` documentation.

## 3. C hardening (bitstream-preserving for all image codecs)

Applied to `versions/v1/unified/agm_codec.c`, `versions/v1/agm-p/agm_codec.c`,
`versions/v2/agm-p/agm_codec.c`, and `versions/v2/agm-l/agm_l1_core.c`:

1. **Range-coder bounds & truncation detection**
   - `RangeEnc` tracks `overflow` when output reaches `out_cap`; encoders return `0`
     instead of writing past the caller's buffer.
   - `RangeDec` tracks `truncated` when reads pass `in_len`; decoders return `-1`
     instead of silently zero-filling truncated streams.
   - Minimum payload sizes enforced: lossless `out_cap >= 13` / `in_len >= 13`,
     lossy `out_cap >= 15` / `in_len >= 15`.
2. **Entry-point validation & allocation checks**
   - Null pointers, `1 <= w,h <= 65535`, `channels in {1,3}`, `quality in 1..99`,
     `sub_chroma in {0,1}`, `SIZE_MAX` overflow checks, and `malloc`/`calloc`
     failure cleanup.
   - `agm_decode` validates magic, dimensions, channels, quality, and minimum length
     **before** writing `*out_w`, `*out_h`, `*out_channels`.
3. **PNG preconditioner helpers**
   - `agm_manifold_png_engine` validates inputs and falls back to exact raw-Paeth
     passthrough scanlines if an internal allocation or encode/decode step fails.
   - Eliminated the only four variable-length stack arrays in the C codebase
     (`uint8_t cand[5][stride]` in `agm_lattice_png_scanlines`, up to ~983 KB on the
     stack for 65,535-wide RGB rows) in favor of a checked heap allocation.
   - Added the missing entry guard in `versions/v2/agm-l/agm_l1_core.c`'s
     `agm_lattice_png_scanlines`.
4. **Compiler warnings → `-Werror` clean**
   - `versions/v1/unified/Makefile` and `versions/v1/agm-p/Makefile` now use `-Werror`
     (matching `versions/v2/agm-l` and `versions/v2/agm-p`).
   - Fixed `fabs(int)` → `abs(int)`, uninitialized `double d[3]`, `predict_ll`
     return-path / unused warnings, and `PAETH_PRECONDITIONER_FIX`.
   - Guarded `container_has_prior10` in `versions/v2/agm-l/agm_codec.c` with
     `#ifdef _OPENMP` so `make build OPENMP=0` also compiles `-Werror`-clean
     (verified with full pytest suite under `OPENMP=0`).
   - Root `Makefile` build/clean loops use `set -e` so any subcomponent failure
     fails the build immediately.
   - `versions/v1/agm-t/agm_cm.c`: removed unused `apm_init`/`apm_ready`.
   - `versions/v1/agm-t/native_method_d_full.c`: fixed `-Wmisleading-indentation`, added NULL
     guards, and freed partially initialized model tables on `calloc` failure.

### Bitstream equivalence evidence

- **304/304** golden stream/sweep SHA-256 entries captured from the **unmodified**
  bundle match the hardened build byte-for-byte across the 16-image corpus:
  - all lossless streams (`AGM-L V1`, `AGM-L V2 zlib L1/L9`, `AGM-L V2 RefTile`),
  - all main-quality lossy streams (`AGM-P V1`, `AGM-P V1 standalone`, `AGM-P2`),
  - full **q=1..99** per-image sweep digests for `AGM-P V1` and `AGM-P2`.
  - Manifest: `benchmarks/results/baseline_hashes.json`; re-verify with
    `python3 benchmarks/benchmark_v2_vs_v1.py --hashes-only --check-hashes benchmarks/results/baseline_hashes.json`.
- **Full 3-repeat timed runs (unmodified baseline first, then hardened repo):**
  **336/336** `summary.json` stream hashes match exactly; median AGM wall-clock ratios
  (hardened / unmodified) are 1.016× lossless encode, 1.021× lossless decode, 1.015×
  lossy encode, 1.019× lossy decode (total wall time 533.4 s vs 525.1 s — within noise).
  - Unmodified baseline archived at `benchmarks/results/unmodified_baseline/`.
  - Final hardened report at `benchmarks/RESULTS_V2_VS_V1.md`; regenerate & re-check with
    `python3 benchmarks/benchmark_v2_vs_v1.py --render-from-results benchmarks --compare-baseline benchmarks/results/unmodified_baseline`.
- Instrumented decoder check: 0/48 valid streams read past `in_len`; 87/87
  truncated streams are now rejected.
- `agm_lattice_png_scanlines` output verified byte-identical to baseline on all
  4 libraries across grayscale/RGB/20,000-px-wide rows and `delta_max` 0/1/3.
- Portable `-O3` build (no `-march=native`) verified byte-identical to the native build.
- **ASan + UBSan** (`-fsanitize=address,undefined`, OpenMP on): all 6 C libraries
  (`libagm`, `libagm_p`, `libagm_p2`, `libagm_l2` zlib + RefTile-EX, `libagm_cm`,
  `libagmt_md`) exercised on valid round-trips plus ~850 truncated, bit-flipped
  (headers + payloads), undersized-output, and NULL-argument calls using
  header-declared C signatures and probe-then-allocate caller sizing —
  **0 sanitizer errors**.

## 4. AGM-T V1 functional & safety fixes

`versions/v1/agm-t/agmt.py` is a general file compressor; fixes here do not affect image streams:

1. **Wire bug fix (`BWT1` order-2 limit tag):** `encode_generic` wrote `lim[1]`
   (always `256`) instead of `lim[2]` (`16384` for tag 0, `256` for tag 1), while
   the decoder reconstructed limits from that field. Tag-0 streams with >256
   order-2 contexts therefore failed to decode. The encoder now writes `lim[2]`;
   the decoder treats `tag` as authoritative and still accepts draft `cap2=256`
   frames so existing draft streams remain decodable.
2. **Malformed-frame hardening:** validates frame/BWT/chunked/CM lengths, orders,
   limit tags, primary index (`< raw_len`), CM `tbits` (16..24) and `stride`
   (0 or 6) before calling native decoders; cross-checks BWT `raw_len` against the
   outer frame `raw_len`; normalizes backend `RuntimeError`/`struct.error`/
   `IndexError` into `AgmtError`.
3. **Dead/buggy API removed:** `decode_cm` referenced an undefined `_CM_RAWLEN`
   and wrong `cm_backend.decode` arity; `cm_decode_raw` now validates its header.
4. **File-safety:** `decode_file` no longer overwrites the input file when given a
   path without `.agmt` or an output path equal to the input; `encode_file`
   likewise refuses in-place overwrite; `_selftest()` finds `benchmark/` in either
   `versions/v1/agm-t/benchmark` or the repository root.
5. **CLI:** added `agmt.py info INPUT`.

## 5. Python SDK / CLI hardening

- **Portable, mtime-aware builds:** removed hardcoded `gcc -march=native` fallback
  auto-builds; wrappers rebuild via `make` when `.c`/`.h` sources are newer than
  the `.so` (`CC`, `OPENMP` environment overrides respected; AGM-L V2 still requires
  an explicit `make` if `libagm_l2.so` is absent, matching its 23-test contract).
- **Strict input/header validation:** non-`uint8` arrays rejected instead of
  silently truncated; dimensions checked against format limits; `AGML`/`AGMP`
  headers validate channels, quality, chroma flag, and minimum payload length.
- **Decode memory cap:** `MAX_DECODE_PIXELS = 100_000_000` (V1, P-v1) / 256 MP (L2)
  checked before allocating output arrays; decoded dimensions cross-checked
  against the header.
- **Encode buffer growth:** wrappers retry with a larger output buffer (up to
  16× raw + margin) if the initial 2× estimate is insufficient.
- **Explicit alpha policy:** V1 file encode warns when dropping transparency and
  points to AGM-L V2; P2 quality=100 raises `ValueError` on RGBA with guidance;
  CLIs reject out-of-range `--quality` values instead of silently clamping.

## 6. Benchmark harness fixes

- **WebP-Lossless RGBA:** Pillow's default `exact=False` alters RGB values under
  `alpha=0`; the reference encoder now passes `exact=True` so lossless comparisons
  on `syn_rgba_hidden` and `logo` are genuinely bit-exact.
- **Grayscale reference decoding:** Pillow decodes 1-channel WebP as `RGB`;
  reference decoders now convert explicitly to `L`/`RGB`/`RGBA` and assert shape.
- **Rate-distortion & reporting:** finite-only RD means, RGBA excluded from
  JPEG/lossy-RGB RD tables (where JPEG/V1 cannot represent alpha), exact per-image
  V1-byte win counts, and explicit P2 stream-selection audit.

## 7. Repository layout normalization & Python namespace

To keep every level of the tree uniform (no source files mixed with component
subdirectories, no components floating outside the release tree):

- `versions/v1/{agm_codec.c,agm_codec.h,agm_codec.py,Makefile,README.md}` →
  `versions/v1/unified/`, matching `versions/v1/agm-p/` and `versions/v2/{agm-l,agm-p}/`.
- Root `agm-t/` → `versions/v1/agm-t/` (AGM-T V1, frame version 1);
  `09_V1_FINAL_RESULTS.md` → `RESULTS_V1.md`; `SETUP.md` folded into `README.md`.
- `versions/v2/agm-l/tests/` → `tests/agm_l2/`, so a single `pytest -q tests` at the
  repository root discovers the entire test suite.
- `benchmarks/results/unmodified_baseline/results/*` flattened to
  `benchmarks/results/unmodified_baseline/*` (no `results/results` nesting).
- Added release index docs: `versions/README.md`, `versions/v1/README.md`,
  `versions/v2/README.md`, and `benchmarks/README.md`.
- Added top-level `agm/` Python package (`agm.v1.{unified,agm_p,agm_t}`,
  `agm.v2.{agm_l,agm_p}`) with lazy, collision-free component loading.
  AGM-T helpers (`x34`, `backend`, `cm_backend`) load under private `_agm_t_*`
  module names without mutating `sys.path` or shadowing user modules.
- All C `Makefile`s honor standard `$(CPPFLAGS)` in addition to `$(CFLAGS)`/`$(LDFLAGS)`.
- Dropped the transfer-only **"Lite"** nametag: the product is **AGM-T V1** throughout
  code, CLI, tests, CI, and docs, and `versions/v1/agm-t/agmt_lite.py` → `agmt.py`.
  The upstream zip folder name `AGM-T-Lite-V1/` is retained in §2 solely as a
  historical archive identifier.

No C encoder/decoder logic or wire bytes changed during the layout move; the
304/304 golden manifest and 336/336 full-run parity checks still apply unchanged.
