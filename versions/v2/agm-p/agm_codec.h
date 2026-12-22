#ifndef AGM_CODEC_H
#define AGM_CODEC_H

#include <stdint.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

/* =========================================================================
 * Unified Native .AGM Encoder & Decoder API
 *   - quality == 100 : AGM-L (Bit-Exact Lossless, "AGML" 9-byte header)
 *   - quality 1..99  : P2 selection; may return V1 "AGMP" bytes, compact AGP2
 *                      version 2 for flat colors, or an AGP2 refinement wrapper.
 *   - agm_decode() additionally reads the experimental lossless RGBA "AGL2" bundle.
 * ========================================================================= */
size_t agm_encode(
    const uint8_t *img, int w, int h, int channels,
    int quality, uint8_t *out_buf, size_t out_cap
);

int agm_decode(
    const uint8_t *in_buf, size_t in_len,
    uint8_t *out_img, int *out_w, int *out_h, int *out_ch
);

/* Direct Mode-Specific Native .AGM Functions */
size_t agm_encode_lossless(
    const uint8_t *img, int w, int h, int channels,
    uint8_t *out_buf, size_t out_cap
);

int agm_decode_lossless(
    const uint8_t *in_buf, size_t in_len,
    uint8_t *out_img
);

size_t agm_encode_lossy(
    const uint8_t *img, int w, int h, int channels,
    int quality, uint8_t *out_buf, size_t out_cap
);

/* AGM-P2 normally returns raw AGM-P bytes when no refinement is selected.
 * Spatially constant grayscale/RGB images may instead use compact AGP2 v2;
 * sparse-edge modes and RGBA use the version-1 AGP2 wrapper. Modes 0..7
 * remain decodable for compatibility; RGBA alpha is AGM-L. agm_decode_p2
 * also accepts both raw AGM-P and compact-flat/versioned AGP2 streams. */
size_t agm_encode_p2(
    const uint8_t *img, int w, int h, int channels,
    int quality, uint8_t *out_buf, size_t out_cap
);

int agm_decode_p2(
    const uint8_t *in_buf, size_t in_len,
    uint8_t *out_img
);

int agm_decode_lossy(
    const uint8_t *in_buf, size_t in_len,
    uint8_t *out_img
);

/* Universal Standard-Format Scanline Pre-Conditioners (.PNG / .WEBP / .JPG) */
void agm_manifold_png_engine(
    const uint8_t *img, int w, int h, int channels,
    int quality, uint8_t *out_rec_img, uint8_t *out_png_scanlines
);

void agm_lattice_png_scanlines(
    const uint8_t *img, int w, int h, int channels,
    int delta_max, uint8_t *out_scanlines, uint8_t *out_rec_img
);

#ifdef __cplusplus
}
#endif

#endif /* AGM_CODEC_H */
