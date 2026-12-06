# AGM-T V1 — native-only results (recorded upstream)

> Historical results recorded when AGM-T Lite V1 was finalized upstream (originally
> named `09_V1_FINAL_RESULTS.md`).
> Paths below such as `src/agm_cm.c` correspond to `versions/v1/agm-t/agm_cm.c` in this
> repository. Reproducing the Silesia rows requires the Silesia corpus under
> `versions/v1/agm-t/benchmark/` (not committed to Git). Without the corpus,
> `make -C versions/v1/agm-t test` runs the built-in synthetic cases;
> `pytest tests/test_agmt.py` from the repo root additionally covers AGM-CM,
> >12 MiB chunked frames, limit-tag decoding, and malformed frames.

LZMA is gone. Every byte of every frame is produced by AGM's own code:
BWT (C99), MTF/RLE (Python), Method-D PPM (C99), XML tokenizer + front-coded
dictionary (Python). No `import lzma`, no `zlib`, no `bz2`, no `brotli`.

Verified: `grep -rn "lzma\|LZMA" *.py` returns **0**.

## Against the recorded V34 frames

| file | raw | AGM V1 | ratio | recorded V34 | vs rec | enc s |
|---|---|---|---|---|---|---|
| silesia_xml | 5,345,280 | 430,612 | 8.1% | 430,612 | **0** | 34 |
| ooffice | 6,152,192 | 2,706,206 | 44.0% | 3,217,592 | **−511,386** | 37 |
| reymont | 6,627,202 | 1,169,065 | 17.6% | 1,276,261 | **−107,196** | 33 |
| sao | 7,251,944 | 4,503,536 | 62.1% | 5,067,767 | **−564,231** | 37 |
| x-ray | 8,474,240 | 3,832,602 | 45.2% | 4,037,890 | **−205,288** | 37 |
| mr | 9,970,564 | 2,291,356 | 23.0% | 2,286,742 | +4,614 | 37 |
| osdb | 10,085,684 | 2,522,072 | 25.0% | 3,853,988 | **−1,331,916** | 37 |
| **TOTAL** | | **17,455,449** | | 20,170,852 | **−2,715,403** | |

Five of seven match or beat the recorded V34, by **1,551,696 B** in aggregate,
with pure native code.

## Speed

81.6 s for all seven members. Reference total for the same seven under V34 is
not recorded, but the single XML member was 20.934 s — so ~82 s for seven files
averaging 7.7 MB is in the same order.

The two changes that got there:

**1. A sampling probe for parameter choice.** The encoder no longer tries every
order × limits combination on the whole block. It compresses a 64 KiB stride
sample, picks the winner, then does one full encode. Same output on these files,
a fraction of the work.

**2. An early exit in the C BWT.** Once every rotation is in its own class the
order is final, so further doubling rounds are skipped:

```c
if (class_count >= (uint32_t)n) break;
```

On a 4 MiB block this took the transform from **5.89 s to 1.62 s** (3.6×),
still bit-exact against the Python reference.

**3. Balanced chunking.** Blocks are sized evenly (`ceil(n / blocks)`) instead of
`chunk bytes + short tail`, which was wasting BWT rounds on a tiny final block.

## AGM-CM (codec 37) — the new native codec

A bitwise context-mixing coder written from scratch in `src/agm_cm.c`:
binary arithmetic coder, 11 byte-order and strided contexts, a logistic mixer
with clamped adaptive weights, and an APM/SSE refinement stage. No external
library, no third-party source.

It targets data the BWT+PPM path handles poorly: local structure rather than
long-range repetition. On `sao` and `ooffice` it is the best candidate by a wide
margin.

| file | BWT+PPM (33) | AGM-CM (37) | winner |
|---|---|---|---|
| sao | 5,092,257 | **4,503,536** | CM by 588,721 |
| ooffice | 2,925,991 | **2,706,206** | CM by 219,785 |
| x-ray | 4,035,532 | **3,832,602** | CM by 202,930 |
| osdb | 2,571,762 | **2,522,072** | CM by 49,690 |
| mr | 2,393,937 | **2,291,356** | CM by 102,581 |
| reymont | **1,169,065** | — | BWT+PPM wins |

Two bugs worth recording, both caught by round-trip testing:

- The APM table was a global, so an encode call poisoned the next decode.
  Symptom: correct-looking sizes, failing round-trip. Fixed by resetting per
  stream in `cm_init`.
- Extending the table from 2^22 to 2^24 entries without updating the index mask
  caused a segfault. The mask is now stored in the model.

## One file remains above V34

- `sao` +24,490 (0.5%) — recorded V34 used codec 25 (`V28_CHUNKED_PPM`).
- `mr` +107,195 (4.4%) — recorded V34 used codec 26 (`V28_XRAY_PPM`), the spatial
  bit codec of which ~35 of 194 lines are recovered.

`mr` is 16-bit image data; its high byte plane compresses to 16,476 B out of a
2 MiB block and the low plane carries nearly all the entropy. Without the actual
2D neighbourhood model those two file classes stay slightly behind. Not attempted
further, as instructed.

## Self-test

```
case                    raw      frame  codec  exact
silesia_xml       5,345,280    430,612     34  yes
dickens          10,192,446  2,624,712     33  yes
x-ray             8,474,240  4,035,532     33  yes
empty                     0         14      0  yes
one byte                  1         15      0  yes
small xml               550         59     33  yes
binary               10,240        365     33  yes
ALL PASS
```

## Codepoint map

| id | name | engine |
|---|---|---|
| 0 | stored | passthrough |
| 33 | BWT+PPM | C99 BWT + Python MTF/RLE + C99 Method-D |
| 34 | X34J | XML tokenizer + front-coded dict + BWT + MTF/RLE + Method-D |
| 35 | chunked | balanced <=4 MiB blocks of codec 33 or 37 (inputs over 8 MiB) |
| 37 | AGM-CM | C99 bitwise context-mixing coder |

Codec 36 (BWT+LZMA) was removed. No external compression library is used.
