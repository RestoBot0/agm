# AGM-T Lite V1 — native general-purpose file compressor (`.agmt`)

AGM-T Lite V1 is a **general-purpose byte-stream compressor**, not an image format.
It is bundled in `AGMCONTEXT.zip` alongside the AGM image codecs and is therefore
excluded from the V2-vs-V1 image benchmark in `benchmarks/`.

Every frame is produced by AGM's own C99/Python code: **no `lzma`, `zlib`, `bz2`,
or `brotli`**. No Python packages beyond the standard library are required; you
only need a C99 compiler (`cc`/`gcc`) to build the two native backends.

## Files

```text
agm-t/
  agmt_lite.py            frame selector, CLI, and built-in self-test — start here
  x34.py                  MTF/RLE, inverse BWT, XML tokenizer + front-coded dict (X34J/X34K)
  backend.py              ctypes binding for Method-D PPM + radix-doubling BWT
  native_method_d_full.c  C99 Method-D PPM range coder + radix-doubling BWT
  cm_backend.py           ctypes binding for AGM-CM
  agm_cm.c                C99 bitwise context-mixing coder (logistic mixer + APM/SSE)
  Makefile                -Wall -Wextra -Werror build + selftest
  09_V1_FINAL_RESULTS.md  recorded upstream Silesia results and design notes
```

## Build and test

```sh
make -C agm-t                 # builds libagmt_md.so and libagm_cm.so with -Werror
make -C agm-t test            # built-in round-trip selftest
python3 -m pytest tests/test_agmt.py   # from repo root: all codecs, malformed frames, CLI safety
```

The two `.so` libraries are also compiled automatically on first use (and rebuilt
when their `.c` source is newer).

## Usage

```sh
python3 agm-t/agmt_lite.py encode myfile.bin          # -> myfile.bin.agmt
python3 agm-t/agmt_lite.py info myfile.bin.agmt       # version, codec, sizes, CRC-32
python3 agm-t/agmt_lite.py decode myfile.bin.agmt     # -> myfile.bin (refuses to overwrite input)
```

Python API (`agm-t/` must be on `sys.path` because `x34.py` imports `backend`):

```python
import sys
sys.path.insert(0, "agm-t")
import agmt_lite

frame = agmt_lite.encode(b"any bytes at all")
assert agmt_lite.decode(frame) == b"any bytes at all"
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

See [`PROVENANCE.md`](../PROVENANCE.md) §4 for full details:

- Fixed `encode_generic` writing `lim[1]` (256) instead of `lim[2]` (16,384) for
  limit tag 0; `tag` is now authoritative on decode and draft frames still decode.
- Validated lengths, BWT primary index, PPM order/limits, and CM parameters before
  invoking native decoders; malformed frames raise `AgmtError`.
- Refused in-place file overwrite in `encode_file`/`decode_file`; added `info` CLI.
- Both C backends compile cleanly under `-Wall -Wextra -Werror`.
