# AGM-P V1

Standalone V1 perceptual CDF 9/7 wavelet image codec, plus PNG scanline preconditioners. It reads/writes V1 `AGMP` streams and is independent of AGM-L.

## Build

```sh
make
# Optional compiler/runtime flags:
make clean && make NATIVE=1 OPENMP=1
```

This produces `libagm_p.so`. OpenMP is optional; the current codec is also built without it. Run `make clean` to remove the library. The C API is in `agm_codec.h`:

- `agm_p_encode(...)` and `agm_p_decode(...)` operate on AGMP streams.
- `agm_p_lattice_png_scanlines(...)` creates PNG filter scanlines with bounded pixel delta.
- `agm_p_manifold_png_engine(...)` creates scanlines using the V1 manifold preconditioner.

## Python SDK and CLI

Python requires NumPy and Pillow. The SDK builds the shared library on first import if needed.

```python
import numpy as np
import agm_p

pixels = np.arange(64 * 64, dtype=np.uint8).reshape(64, 64)
encoded = agm_p.encode(pixels, quality=85)
restored = agm_p.decode(encoded)
png_bytes, png_reconstruction = agm_p.compress_png_lattice(pixels, max_delta=1)
```

```sh
python3 agm_p.py encode input.png output.agm --quality 85
python3 agm_p.py decode output.agm restored.png
python3 agm_p.py info output.agm
```

The `AGMP` V1 stream header is 11 bytes and includes quality (1..99) and
chroma-subsampling metadata (`0` = 4:4:4, `1` = guided 4:2:0 for RGB at q < 90).
For every grayscale/RGB input and q=1..99, `agm_p.encode()` produces the exact
same bytes as [`versions/v1/unified/agm_codec.py`](../unified/agm_codec.py)'s lossy mode (covered by
`tests/test_cross_version.py`). From the repository root, import it via
`from agm.v1 import agm_p`. This component only handles V1 `AGMP` native
streams; use [`../unified/`](../unified/) or [`../../v2/agm-l/`](../../v2/agm-l/)
for `AGML`/`AGM2` lossless streams, and [`../../v2/agm-p/`](../../v2/agm-p/) for
AGM-P2 (`AGP2` / RGBA).
