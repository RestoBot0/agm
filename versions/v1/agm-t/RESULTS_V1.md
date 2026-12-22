# AGM-T V1 — measured results (Silesia corpus)

> Reproducing the rows below requires the
> [Silesia compression corpus](https://sun.aei.polsl.pl//~sdeor/index.php?page=silesia)
> placed under `versions/v1/agm-t/benchmark/` (not committed to Git). Without the
> corpus, `make -C versions/v1/agm-t test` runs the built-in synthetic cases; from
> the repository root, `python3 -m pytest tests/test_agmt.py` covers AGM-CM, the
> >12 MiB chunked frames, limit-tag decoding, and malformed frames.

Every byte of every frame is produced by AGM's own code: BWT (C99), MTF/RLE
(Python), Method-D PPM (C99), XML tokenizer + front-coded dictionary (Python),
and the AGM-CM context-mixing coder (C99). No `lzma`, `zlib`, `bz2`, or
`brotli` is used anywhere in this component.

## Silesia results

| file | raw | AGM-T V1 | ratio | codec | encode s |
|---|---|---|---|---|---|
| silesia_xml | 5,345,280 | 430,612 | 8.1% | 2 (`XML`) | 34 |
| ooffice | 6,152,192 | 2,706,206 | 44.0% | 4 (`AGM-CM`) | 37 |
| reymont | 6,627,202 | 1,169,065 | 17.6% | 1 (`BWT+PPM`) | 33 |
| sao | 7,251,944 | 4,503,536 | 62.1% | 4 (`AGM-CM`) | 37 |
| x-ray | 8,474,240 | 3,832,602 | 45.2% | 4 (`AGM-CM`) | 37 |
| mr | 9,970,564 | 2,291,356 | 23.0% | 4 (`AGM-CM`) | 37 |
| osdb | 10,085,684 | 2,522,072 | 25.0% | 4 (`AGM-CM`) | 37 |
| **TOTAL** | | **17,455,449** | | | |

All seven files encode in **81.6 s** total (~7.7 MB per file).

## Speed

Three engineering decisions dominate the encode time:

**1. A sampling probe for parameter choice.** The encoder does not try every
order × limits combination on the whole block. It compresses a 64 KiB stride
sample, picks the winner, then does one full encode. Same output, a fraction
of the work.

**2. An early exit in the C BWT.** Once every rotation is in its own class the
order is final, so further doubling rounds are skipped:

```c
if (class_count >= (uint32_t)n) break;
```

On a 4 MiB block this took the transform from **5.89 s to 1.62 s** (3.6×),
still bit-exact against the Python reference.

**3. Balanced chunking.** Blocks are sized evenly (`ceil(n / blocks)`) instead of
`chunk bytes + short tail`, which was wasting BWT rounds on a tiny final block.

## AGM-CM (codec 4) — the native context-mixing coder

A bitwise context-mixing coder written from scratch in `agm_cm.c`:
binary arithmetic coder, 11 byte-order and strided contexts, a logistic mixer
with clamped adaptive weights, and an APM/SSE refinement stage. No external
library, no third-party source.

It targets data the BWT+PPM path handles poorly: local structure rather than
long-range repetition. On `sao` and `ooffice` it is the best candidate by a wide
margin.

| file | BWT+PPM (1) | AGM-CM (4) | winner |
|---|---|---|---|
| sao | 5,092,257 | **4,503,536** | CM by 588,721 |
| ooffice | 2,925,991 | **2,706,206** | CM by 219,785 |
| x-ray | 4,035,532 | **3,832,602** | CM by 202,930 |
| osdb | 2,571,762 | **2,522,072** | CM by 49,690 |
| mr | 2,393,937 | **2,291,356** | CM by 102,581 |
| reymont | **1,169,065** | — | BWT+PPM wins |

## Robustness notes

Two failure modes were found by round-trip testing and are now guarded against
in the code:

- The APM table must be reset per stream. A shared global table lets one encode
  call poison the next decode: sizes look plausible, but the round-trip fails.
- The APM index mask must be stored with the model. Growing the table without
  updating the mask indexes past the end of the table and crashes.

## Known limits

- `mr` is 16-bit image data. Its high byte plane compresses to 16,476 B out of a
  2 MiB block and the low plane carries nearly all the entropy, so AGM-T stays
  slightly behind a dedicated 2D neighbourhood model on this file class.
- Whole-file candidates are capped (10 MiB for BWT+PPM, 12 MiB for AGM-CM);
  larger inputs automatically fall back to the chunked container.
- `AGM-T` is a general-purpose file codec. For images use `AGM-L` / `AGM-P`
  instead — see the [repository README](../../../README.md).

## Self-test

`agmt.py test` prints one line per case (name, raw size, frame size, codec ID,
and whether the round-trip was exact), followed by `ALL PASS`. The corpus-backed
cases are skipped automatically when the Silesia files are not present; the
built-in cases (empty input, a single byte, a small XML document, and a binary
blob) always run.

## Codec ID map

| id | name | engine |
|---|---|---|
| 0 | stored | passthrough |
| 1 | BWT+PPM | C99 BWT + Python MTF/RLE + C99 Method-D |
| 2 | XML | XML tokenizer + front-coded dict + BWT + MTF/RLE + Method-D |
| 3 | chunked | balanced ≤4 MiB blocks of codec 1 or 4 (inputs over 8 MiB) |
| 4 | AGM-CM | C99 bitwise context-mixing coder |
