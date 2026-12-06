# AGM-T Lite V1 — native general-purpose file compressor (`.agmt`)

AGM-T Lite V1 is a **general-purpose byte-stream compressor**, not an image format.
It shipped in `AGMCONTEXT.zip` alongside the AGM image codecs and lives under
[`versions/v1/`](../README.md) because its frame format is version 1.

Every frame is produced by AGM's own C99/Python code: **no `lzma`, `zlib`, `bz2`,
or `brotli`**. No Python packages beyond the standard library (Python 3.10+) are
required; you only need a C99 compiler (`cc`/`gcc`) for the two native backends.

## Files (7 source files + build/docs)

```text
versions/v1/agm-t/
  agmt_lite.py            frame selector, CLI, and built-in self-test — start here
  x34.py                  MTF/RLE, inverse BWT, XML tokenizer + front-coded dict (X34J/X34K)
  backend.py              ctypes binding for Method-D PPM + radix-doubling BWT
  native_method_d_full.c  C99 Method-D PPM range coder + radix-doubling BWT
  cm_backend.py           ctypes binding for AGM-CM
  agm_cm.c                C99 bitwise context-mixing coder (logistic mixer + APM/SSE)
  Makefile                -Wall -Wextra -Werror build + selftest
  README.md               this file (usage + format + setup)
  RESULTS_V1.md           recorded upstream Silesia results and design notes
```

## Build, test, and use

```sh
# From the repository root:
make -C versions/v1/agm-t test    # builds both .so libraries with -Werror + runs selftest
python3 -m pytest tests/test_agmt.py

# CLI (from the repository root):
python3 versions/v1/agm-t/agmt_lite.py encode myfile.bin          # -> myfile.bin.agmt
python3 versions/v1/agm-t/agmt_lite.py info myfile.bin.agmt       # version, codec, sizes, CRC-32
python3 versions/v1/agm-t/agmt_lite.py decode myfile.bin.agmt     # -> myfile.bin (refuses to overwrite input)
```

The two `.so` libraries are compiled automatically on first use (and rebuilt when
their `.c` source is newer).

Python API — import via the `agm` namespace; no `sys.path` manipulation is needed and
AGM-T's helpers load under private `_agm_t_*` names so they never shadow an
application's own `backend` module:

```python
from agm.v1 import agm_t

frame = agm_t.encode(b"any bytes at all")
assert agm_t.decode(frame) == b"any bytes at all"
```

## Wire format and codec IDs

Every frame starts with a **14-byte big-endian header** `>4sBBII`:
`magic="AGMT"`, `version=1`, `codec`, `raw_len` (uint32), `crc32` (IEEE CRC-32 of
the uncompressed bytes). Decoding always verifies both `raw_len` and `crc32`.

| ID | Name | Engine | When chosen |
|---|---|---|---|
| 0 | `stored` | Raw passthrough | Nothing compresses smaller than the input |
| 33 | `BWT+PPM` | C99 radix-doubling BWT → MTF/zero-run RLE → C99 Method-D PPM (order 1–3, limits chosen by a 64 KiB sampled probe) | Repetitive text and long-range structure (256 B – 10 MiB) |
| 34 | `X34J` | XML lexical tokenizer + front-coded dictionary → BWT → MTF/RLE → Method-D | Dense XML (100 KiB – 8 MiB; ≥300 `<` and `>` in first 64 KiB) when smaller than 33 |
| 35 | `chunked` | Evenly balanced ≤4 MiB blocks, each coded as 33 or 37 | Inputs > 8 MiB when smaller than whole-file candidates (always the compressed path above 12 MiB) |
| 37 | `AGM-CM` | C99 bitwise arithmetic coder, 11 byte-order/strided contexts, logistic mixer + APM/SSE | Locally correlated binary records/imagery (4 KiB – 12 MiB) when smaller than 33/34 |

AGM-T V1 has no pre-v1 compatibility layer (AGM-T never shipped before V1).

## Hardening in this repository

See [`PROVENANCE.md`](../../../PROVENANCE.md) §4 for full details:

- Fixed `encode_generic` writing `lim[1]` (256) instead of `lim[2]` (16,384) for
  limit tag 0; `tag` is now authoritative on decode and draft frames still decode.
- Validated lengths, BWT primary index, PPM order/limits, and CM parameters before
  invoking native decoders; malformed frames raise `AgmtError`.
- Refused in-place file overwrite in `encode_file`/`decode_file`; added `info` CLI.
- Both C backends compile cleanly under `-Wall -Wextra -Werror`.
- Helpers load via private module names (`_agm_t_backend`, `_agm_t_cm_backend`,
  `_agm_t_x34`) with no `sys.path` mutation.
