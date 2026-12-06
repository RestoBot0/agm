# AGM-P2 — AGM-P V2

AGM-P2 is the **AGM-P V2** lossy path in this repository, published alongside
**AGM-L V2** (`versions/v2/agm-l`, implementation 2.3ex). It lives in its own
version directory (`versions/v2/agm-p/`), keeps the V1 `AGML`/`AGMP` decoder paths
intact, and uses V1 `AGML` for quality-100 lossless grayscale/RGB encoding.
Measured V2 vs V1 results are in [`benchmarks/RESULTS_V2_VS_V1.md`](../../../benchmarks/RESULTS_V2_VS_V1.md).

Build with `make` (`OPENMP=0` for compilers without OpenMP). On import,
`agm_codec.py` rebuilds `libagm_p2.so` via `make` if missing or older than the C
sources. Inputs must be `uint8`; headers are validated before allocation and
decoding enforces a 100 MP Python pixel cap (`MAX_DECODE_PIXELS`).

From the repository root, import it alongside AGM-L V2 without module-name collisions:

```python
from agm.v2 import agm_l, agm_p

lossy_rgba = agm_p.encode(rgba_uint8, quality=85)   # lossy RGB + exact AGML alpha sidecar
exact_rgba = agm_l.encode_reftile(rgba_uint8, tile=(512, 512))  # bit-exact RGBA
```

## Current size/quality policy

For grayscale and RGB, inputs that do not pass the narrow edge-refinement selector normally return their original AGM-P V1 stream byte-for-byte. One exception is a spatially constant image: P2 can store its exact flat color in a compact version-2 stream when that is smaller than the V1 stream. When edge refinement is selected, the encoder decodes both candidates and keeps the AGP2 stream only if its complete size is no larger than same-quality V1 and its reconstructed RGB/grayscale MSE is strictly lower; otherwise it falls back to V1. Exact V1 reconstructions have infinite PSNR and cannot have strictly higher PSNR; they can only be matched while reducing bytes. RGBA uses AGP2 because its alpha plane is carried losslessly in a separate AGM-L payload; V1 has no matching RGBA stream for this comparison.

The current refinement targets **sparse, strong, nearly axis-aligned edges with flat regions on both sides**. The encoder lowers the inner AGM-P payload quality and records mode 8 or 9. The decoder then applies a tightly gated monotone C isotonic projection to the reconstructed edge, intended to reduce wavelet ringing without smoothing ordinary texture. Other images—including natural photographs, noisy edges, diagonal edges, dense texture, and chroma-only noise—are expected to use the unchanged AGM-P path unless they meet every gate.

The refinement selector is deliberately conservative: lossy quality 60–91, active-pixel density at most 10%, enough transitions over 80 levels in grayscale or any RGB component, source-side luma plateau range no more than 12 levels, and strong aggregate directional energy. Grayscale edges need compact-window structure-tensor coherence of at least 0.50. RGB edges instead use per-component strength, sparse-density, plateau, and directional gates; all emitted grayscale/RGB candidates must still pass the strict size/MSE check. Mode 8 denotes an x-gradient / vertical edge; mode 9 denotes a y-gradient / horizontal edge. The search starts from a conservative inner-quality floor (target q60→44, q75→68, q85→82), then evaluates a small set of nearby higher qualities. It records the chosen quality in the AGM-P payload and only keeps a candidate that is both smaller-or-equal and strictly lower in measured MSE than V1. This is empirical and is not a general claim that every image improves.

### Stream behavior

- `AGMP`: raw AGM-P V1 stream, preserved byte-for-byte when no refinement is selected or no candidate passes the size and strict-MSE checks.
- `AGP2` version 1: 24-byte big-endian header with target quality, channel count, refinement mode, payload lengths, and CRC-32 checksums. Modes 8/9 identify the gated edge projection; earlier modes 0–7 remain decodable for compatibility.
- `AGP2` version 2: compact exact flat-color representation for spatially constant grayscale/RGB images. It records dimensions, channel sample, quality metadata, and a CRC-16; it is emitted only when strictly smaller than the V1 stream. This format avoids the 24-byte v1 wrapper overhead.
- `AGML`: original lossless AGM-L stream for grayscale/RGB. The P2 quality-100 encoder still rejects RGBA rather than silently dropping alpha.
- `AGL2`: lossless RGBA bundle containing separate RGB and alpha streams with CRC-32 checks. The C and Python decoders can read it.
- RGBA lossy encoding uses a v1 AGP2 wrapper, lossy RGB payload, and exact lossless AGM-L alpha sidecar.

The Python `encode()`/`encode_lossy()` APIs invoke the P2 selector; callers may receive raw `AGMP` when refinement is not warranted. `get_info()` reports `AGM-P v1` for passthrough streams and `AGM-P2` for either AGP2 format version.
