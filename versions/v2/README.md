# AGM V2 Release (published as V2)

V2 is the current published image-codec release. It keeps the V1 mathematical core
(the [Four Pillars](../../README.md#the-four-mathematical-pillars-of-agm)) and wraps it
in verified, alpha-capable containers with conservative candidate selection.

| Component | Directory | Python import (from repo root) | What it does |
|---|---|---|---|
| **AGM-L V2** (product **AGM-L2**, implementation **2.3ex**) | [`agm-l/`](agm-l/) | `from agm.v2 import agm_l` | Bit-exact lossless `AGM2` (format v2.3): RefTile / RefTile-EX / zlib engines, Gray/RGB/RGBA incl. hidden RGB under `alpha=0`, ≤256 MP in C (≤100 MP in Python), per-tile payload + pixel CRC-32 |
| **AGM-P V2** (**AGM-P2**) | [`agm-p/`](agm-p/) | `from agm.v2 import agm_p` | Lossy q=1..99: V1 `AGMP` passthrough unless sparse-edge isotonic refinement (`AGP2` v1 modes 8/9) or exact flat color (`AGP2` v2, 17 B) strictly wins on size ≤ V1 and lower MSE; lossy RGBA keeps exact `AGML` alpha; q=100 emits `AGML` (Gray/RGB only) |

## Naming & compatibility

- `2.3ex` is the **implementation revision** of AGM-L V2; publish/refer to the release
  as **V2** (not "v2.3").
- `AGM2` (AGM-L V2) is **not** wire-compatible with V1 `AGML`; V1 `.agm` files must be
  decoded with `agm.v1.unified` or `agm.v2.agm_p`.
- `agm.v2.agm_p` decodes V1 `AGML` and `AGMP` streams natively in addition to `AGP2`
  v1/v2 and `AGL2`.

## Measured results & build

- Full V2 vs V1 size/speed/RD tables: [`benchmarks/RESULTS_V2_VS_V1.md`](../../benchmarks/RESULTS_V2_VS_V1.md).
- Requirements: C99 compiler, `make`, zlib headers (`zlib1g-dev`), optional OpenMP
  (`OPENMP=0` supported and tested).
- From the repository root: `make -C agm build && make -C agm test`.
