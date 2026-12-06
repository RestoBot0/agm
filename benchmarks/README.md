# AGM Benchmarks

`benchmark_v2_vs_v1.py` compares AGM image formats **V2 vs V1** against PNG-9,
WebP-Lossless (`exact=True`), JPEG (`optimize=True`), and WebP lossy (`method=6`).
AGM-T Lite V1 is a general file compressor and is not part of the image benchmark.

## Run

```sh
python3 -m pip install -r requirements-dev.txt
make benchmark          # full 16-image corpus, 3 timed repeats (~9 min) -> this folder
make benchmark-quick    # 7-image / main-q smoke run (~1 min) -> output/quick/
```

## Files

```text
benchmarks/
  README.md                         this file
  benchmark_v2_vs_v1.py             self-contained harness (PSNR + Wang et al. SSIM, RD search, P2 contract audit)
  RESULTS_V2_VS_V1.md               generated report for the current hardened build
  results/
    lossless.csv                    per-image lossless sizes, timings, MPix/s, SHA-256
    lossy.csv                       full q=1..99 AGM-P V1 / standalone V1 / P2 + main-q JPEG/WebP metrics
    rate_distortion.csv             exact matched-byte Pareto RD comparisons vs JPEG & WebP
    summary.json                    environment, corpus, P2 audit, 336 stream/sweep SHA-256 hashes
    baseline_hashes.json            frozen 304-entry pre-hardening hash manifest for CI
    unmodified_baseline/            archived pre-hardening AGMCONTEXT run (report + CSVs + summary.json, flat)
  output/                           scratch outputs (gitignored)
```

## Verify bitstreams & regenerate reports

```sh
# Full 304-entry golden hash check (~4.5 min; --quick checks 119 entries in ~15 s):
python3 benchmarks/benchmark_v2_vs_v1.py --hashes-only \
  --check-hashes benchmarks/results/baseline_hashes.json

# Re-render markdown from saved CSV/JSON and verify 336/336 parity + timing delta vs baseline:
python3 benchmarks/benchmark_v2_vs_v1.py --render-from-results benchmarks \
  --compare-baseline benchmarks/results/unmodified_baseline
```

To benchmark a separate unmodified checkout without touching this one, pass
`--source-root /path/to/checkout --out-dir /tmp/baseline_out`.
