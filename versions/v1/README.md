# AGM V1 Release

V1 consists of three self-contained components. Every component has its own directory,
`Makefile`, and `README.md`.

| Component | Directory | Python import (from repo root) | What it does |
|---|---|---|---|
| **Unified AGM V1** | [`unified/`](unified/) | `from agm.v1 import unified` (or `from agm import v1`) | Original V1 C99 codec: bit-exact **AGM-L** (`AGML`, `quality=100`) and perceptual wavelet **AGM-P** (`AGMP`, `quality=1..99`) for 8-bit Gray/RGB |
| **Standalone AGM-P V1** | [`agm-p/`](agm-p/) | `from agm.v1 import agm_p` | Lossy-only `AGMP` codec (byte-identical output to `unified` at q=1..99) plus lattice/manifold PNG scanline preconditioners |
| **AGM-T Lite V1** | [`agm-t/`](agm-t/) | `from agm.v1 import agm_t` | General-purpose lossless **file** compressor (`.agmt`; stored / BWT+PPM / X34J XML / chunked / AGM-CM) — not an image format |

## V1 limits

- Image codecs accept 8-bit `uint8` grayscale and RGB only; **alpha is not stored** by V1
  image streams (use [`../v2/agm-l/`](../v2/agm-l/) for lossless RGBA or
  [`../v2/agm-p/`](../v2/agm-p/) q=1..99 for lossy RGB + exact alpha).
- V1 image dimensions are stored as big-endian `uint16` (1..65,535 px per side).
- `AGML`/`AGMP` have compact 9/11-byte headers with range-coder truncation checks but no
  CRC; V2 `AGM2` adds payload + pixel CRC-32.

## Build & test

From the repository root: `make build`, `make test`, or `sh scripts/verify_all.sh`.
To build just V1 components:

```sh
make -C versions/v1/unified
make -C versions/v1/agm-p
make -C versions/v1/agm-t test
```
