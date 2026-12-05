#ifndef AGM_P_CODEC_H
#define AGM_P_CODEC_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* AGM-P V1 perceptual wavelet codec (AGMP stream), quality 1..99. */
size_t agm_p_encode(const uint8_t *pixels, int width, int height, int channels,
                    int quality, uint8_t *out, size_t out_capacity);
int agm_p_decode(const uint8_t *data, size_t data_len, uint8_t *pixels);

/* Standard-format preconditioners supplied by the AGM-P component. */
void agm_p_manifold_png_engine(const uint8_t *pixels, int width, int height,
                               int channels, int quality,
                               uint8_t *reconstructed_pixels,
                               uint8_t *png_scanlines);
void agm_p_lattice_png_scanlines(const uint8_t *pixels, int width, int height,
                                 int channels, int max_delta,
                                 uint8_t *png_scanlines,
                                 uint8_t *reconstructed_pixels);

#ifdef __cplusplus
}
#endif
#endif
