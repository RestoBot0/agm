# AGM-T V1 — general-purpose file compressor (`.agmt`)

AGM-T V1 compresses **arbitrary bytes** (text, XML, archives, binaries) with
AGM's own codecs. It is not an image format: it lives under
[`versions/v1/`](../README.md) only because its frame format is version 1.

* **No external compression library.** Every byte of every frame comes from the
  C99/Python code in this directory — no `lzma`, `zlib`, `bz2`, or `brotli`.
* **No Python packages** beyond the standard library (Python 3.10+). You only need
  a C99 compiler (`cc`/`gcc`) for the two native backends, which are built
  automatically on first use.

## Quick start

```python
from agm.v1 import agm_t

frame = agm_t.encode(b"any bytes at all")
assert agm_t.decode(frame) == b"any bytes at all"
```

```sh
# From the repository root:
make -C agm build                       # builds every component, including this one

python3 versions/v1/agm-t/agmt.py encode myfile.bin         # -> myfile.bin.agmt
python3 versions/v1/agm-t/agmt.py info myfile.bin.agmt      # version, codec, sizes, CRC-32
python3 versions/v1/agm-t/agmt.py decode myfile.bin.agmt    # -> myfile.bin
python3 versions/v1/agm-t/agmt.py test                      # built-in round-trip self-test
```

`encode_file` / `decode_file` refuse to overwrite their input file, and decoding
verifies both the stored length and the CRC-32 before returning data.

## Files

```text
versions/v1/agm-t/
  agmt.py                 frame selector, CLI, and built-in self-test — start here
  agmt_codec.py           MTF/RLE, inverse BWT, XML tokenizer + front-coded dictionary
  ppm_backend.py          ctypes binding for Method-D PPM + radix-doubling BWT
  native_method_d_full.c  C99 Method-D PPM range coder + radix-doubling BWT
  cm_backend.py           ctypes binding for AGM-CM
  agm_cm.c                C99 bitwise context-mixing coder (logistic mixer + APM/SSE)
  Makefile                -Wall -Wextra -Werror build + selftest
  README.md               this file (usage + format)
  RESULTS_V1.md           Silesia corpus measurements and codec notes
```

Helpers load under private module names (`_agm_t_agmt_codec`, `_agm_t_ppm_backend`,
`_agm_t_cm_backend`) with no `sys.path` mutation, so they never shadow an
application's own modules.

## Frame format

Every frame starts with a **14-byte big-endian header** `>4sBBII`:
`magic="AGMT"`, `version=1`, `codec`, `raw_len` (uint32), `crc32` (IEEE CRC-32 of
the uncompressed bytes). Decoding always verifies both `raw_len` and `crc32`.

| Codec ID | Name | Engine | When chosen |
|---|---|---|---|
| 0 | `stored` | Raw passthrough | Nothing compresses smaller than the input |
| 1 | `BWT+PPM` | C99 radix-doubling BWT → MTF/zero-run RLE → C99 Method-D PPM (order 1–3, limits chosen by a 64 KiB sampled probe) | Repetitive text and long-range structure (256 B – 10 MiB) |
| 2 | `XML` | XML lexical tokenizer + front-coded dictionary → BWT → MTF/RLE → Method-D | Dense XML (100 KiB – 8 MiB; ≥300 `<` and `>` in the first 64 KiB) when smaller than codec 1 |
| 3 | `chunked` | Evenly balanced ≤4 MiB blocks, each coded as 1 or 4 | Inputs > 8 MiB when smaller than the whole-file candidates (always the compressed path above 12 MiB) |
| 4 | `AGM-CM` | C99 bitwise arithmetic coder, 11 byte-order/strided contexts, logistic mixer + APM/SSE | Locally correlated binary records/imagery (4 KiB – 12 MiB) when smaller than 1/2 |

The encoder builds the applicable candidates and keeps the **smallest** frame, so
the codec ID in the header tells you which engine produced it.

## Decoder validation & file safety

- Frame lengths, BWT primary index, PPM order/limits, and CM parameters are
  checked before calling native decoders; malformed or CRC-mismatched frames
  raise `AgmtError`. In `BWT1` parts the limit `tag` byte selects the order-2
  limit (`16384` for tag 0, `256` for tag 1) — the tag is authoritative.
- `encode_file` / `decode_file` refuse to overwrite their input file in place;
  `agmt.py info INPUT` prints the frame version, codec, sizes, and CRC-32.
- Both C backends build under `-Wall -Wextra -Werror`.
