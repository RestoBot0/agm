# AGM-L2 — V2, implementation 2.3ex

**AGM-L2** is the lossless second-generation L-series image codec. This folder contains implementation **2.3ex**, referred to as V2 in the version directory. It supports 8-bit grayscale, RGB, and RGBA images and verifies reconstructed image data with checksums.

The version folders distinguish the releases, so the main V1 and V2 entry files use the same names. Here, `agm_codec.c`, `agm_codec.h`, and `agm_codec.py` are the V2 versions; their contents are not the V1 contents. `AGM2` is retained in byte-level format identifiers and internal C symbols only; the product name in this documentation is AGM-L2.

## Files

Main V2 files:

- `agm_codec.c` — V2 image-container, tile, and codec implementation.
- `agm_codec.h` — V2 C API declarations.
- `agm_codec.py` — V2 Python API and command-line interface.

Required supporting files, included here:

- `agm_l1_core.c`, `agm_l1_core.h` — lossless predictor/range-coder core used by RefTile payloads.
- `agm_bilateral_lut.h` — lookup table required by the core.
- `Makefile` — native build and test targets.

The 23 unit and safety tests live centrally in [`tests/agm_l2/`](../../../tests/agm_l2/)
(`make test` here runs them via `unittest`; `pytest -q tests` at the repository root
runs them together with all cross-version suites). All C/Python files in this folder
are required to build the codec; the C build has no source dependencies outside this
directory. The repository-level MIT license remains at the repository root.

## Build and test

On Debian, Ubuntu, or Chromebook Linux, install the dependencies:

```sh
sudo apt update
sudo apt install -y build-essential zlib1g-dev python3 python3-numpy python3-pil
```

From this directory, build the native library and run the included tests:

```sh
make clean
make
make test
```

The default build enables OpenMP. If the compiler reports that OpenMP is unavailable, use the single-threaded build:

```sh
make clean
make OPENMP=0
make test OPENMP=0
```

Proceed with image testing only if the build succeeds and all 23 tests pass.

## Encode, inspect, decode

The default command-line codec is the zlib baseline. To use the adaptive RefTile encoder in V2 2.3ex, select `reftile` explicitly:

```sh
python3 agm_codec.py encode input.png output.agm --codec reftile --tile 512 --threads 0
```

`--tile` sets the requested square tile side in pixels. `--threads 0` lets the OpenMP runtime choose the thread count. A positive value requests a fixed count, for example `--threads 1`.

Inspect the encoded image, including its actual tile count:

```sh
python3 agm_codec.py info output.agm
```

Decode it:

```sh
python3 agm_codec.py decode output.agm reconstructed.png --threads 0
```

AGM-L2 is lossless. For a direct check, compare the decoded pixel array with the original array. The decoder also validates stream and image checksums.

## Python API

```python
from PIL import Image
import numpy as np
import agm_codec

image = np.asarray(Image.open("input.png").convert("RGB"), dtype=np.uint8)

# Adaptive RefTile path; the reconstructed pixels are exact.
stream = agm_codec.encode_reftile(image, tile=(512, 512), threads=0)
info = agm_codec.get_info(stream)
reconstructed = agm_codec.decode(stream, threads=0)
assert np.array_equal(image, reconstructed)
print(info)
```

From the repository root, prefer the collision-free namespace import
`from agm.v2 import agm_l as agm_codec` instead of adding this folder to `sys.path`.

The API also provides `encode_reftile_ex` for the explicit experimental entry point, `encode` for the zlib path, `decode`, `get_info`, `encode_file`, and `decode_file`.

## Adaptive RefTile behavior

RefTile describes how image data is divided into independently handled tiles. Wavefront coding is an eligible coding method within that organization; they are complementary mechanisms.

For eligible multi-tile RGB input, the V2 2.3ex selector samples predictive residual entropy and chooses a storage/coding path:

- **Low-entropy content:** one full-image tile avoids unnecessary tile-reset overhead.
- **Very high-entropy, near-random content:** raw storage avoids spending time on ineffective entropy coding.
- **Intermediate content:** the requested multi-tile layout is retained; eligible RGB tiles can use independent prior-10 Wavefront channel streams.

The requested tile size does not guarantee that the output contains multiple tiles. Check `info` or the returned `tile_count`. The adaptive multi-tile decision applies to eligible RGB jobs; do not assume identical selector behavior for grayscale or RGBA input.

`--codec reftile-ex` invokes the explicit experimental adaptive entry point. The regular `--codec reftile` path also routes eligible multi-tile RGB jobs through the V2 adaptive selector.

## Supported images and limitations

- Native pixel input is unsigned 8-bit grayscale, RGB, or RGBA.
- The Python file interface reads images through Pillow and chooses grayscale, RGB, or RGBA based on image mode and transparency.
- Alpha and hidden RGB beneath fully transparent pixels are preserved by the lossless stream and covered by tests.
- AGM-L2 stores image samples, not file metadata such as EXIF or ICC profiles.
- This is a lossless codec; it does not provide a lossy quality setting.
- Adaptive thresholds are encoder policy. They do not guarantee that every image will be smaller or faster than another codec. Measure results on the target device and image corpus.

## Version and format note

**V2** is the published release name; **2.3ex** is this development/implementation
revision; **AGM-L2** (AGM-L V2) is the product name. The on-disk format uses magic
`AGM2` with version major `2`, minor `3` (2.3), while C symbols retain `agm_v2_*`
names. Do not market the release as "v2.3" — call it **AGM-L V2** (implementation
2.3ex).

`AGM2` is not wire-compatible with V1 `AGML`: it adds a 68-byte header, a
24-byte-per-tile directory, Gray/RGB/RGBA support up to 256 MP (100 MP in the
Python decoder), and payload + pixel CRC-32 checks. Measured V2 vs V1 size and
speed trade-offs (including when V1 wins on tiny/flat images due to container
overhead) are in [`benchmarks/RESULTS_V2_VS_V1.md`](../../../benchmarks/RESULTS_V2_VS_V1.md).
Source provenance and hardening notes are in [`PROVENANCE.md`](../../../PROVENANCE.md).