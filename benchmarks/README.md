# AGM Benchmarks

`benchmark_v2_vs_v1.py` compares AGM image formats **V2 vs V1** against PNG-9,
WebP-Lossless (`exact=True`), JPEG (`optimize=True`), and WebP lossy (`method=6`).
AGM-T V1 is a general file compressor and is not part of the image benchmark.

## Run

```sh
python3 -m pip install -r requirements-dev.txt
make -C agm benchmark          # full 16-image corpus, 3 timed repeats (~9 min) -> this folder
make -C agm benchmark-quick    # 7-image / main-q smoke run (~1 min) -> output/quick/
```

## Files

```text
benchmarks/
  README.md                         this file
  benchmark_v2_vs_v1.py             self-contained harness (PSNR + Wang et al. SSIM, RD search, P2 contract audit)
  RESULTS_V2_VS_V1.md               generated report for the current build
  results/
    lossless.csv                    per-image lossless sizes, timings, MPix/s, SHA-256
    lossy.csv                       full q=1..99 AGM-P V1 / standalone V1 / P2 + main-q JPEG/WebP metrics
    rate_distortion.csv             exact matched-byte Pareto RD comparisons vs JPEG & WebP
    summary.json                    environment, corpus, P2 audit, 336 stream/sweep SHA-256 hashes
    baseline_hashes.json            304 reference stream/sweep hashes for CI bitstream regression checks
  output/                           scratch outputs (gitignored)
```

## Verify bitstreams & regenerate reports

```sh
# Full 304-entry reference hash check (~4.5 min; --quick checks 119 entries in ~15 s):
make -C agm test-hashes-full
make -C agm test-hashes

# Re-render the Markdown report from saved CSV/JSON without re-running the benchmark:
python3 benchmarks/benchmark_v2_vs_v1.py --render-from-results benchmarks

# Compare against a second saved run (checks stream hashes match + reports timing ratios):
python3 benchmarks/benchmark_v2_vs_v1.py --render-from-results benchmarks \
  --compare-baseline /path/to/other_out_dir
```

To benchmark another checkout without touching this one, pass
`--source-root /path/to/checkout --out-dir /tmp/agm-bench`.
