#ifndef AGM_L2_CODEC_H
#define AGM_L2_CODEC_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define AGM_V2_VERSION_MAJOR 2u
#define AGM_V2_VERSION_MINOR 3u
#define AGM_V2_HEADER_BYTES 68u
#define AGM_V2_DIRECTORY_ENTRY_BYTES 24u
#define AGM_V2_DEFAULT_TILE 128u
#define AGM_V2_MAX_PIXELS ((uint64_t)256u * 1024u * 1024u)

typedef enum {
    AGM_V2_OK = 0,
    AGM_V2_ERR_INVALID_ARG = -1,
    AGM_V2_ERR_BAD_MAGIC = -2,
    AGM_V2_ERR_UNSUPPORTED = -3,
    AGM_V2_ERR_BAD_HEADER = -4,
    AGM_V2_ERR_TOO_LARGE = -5,
    AGM_V2_ERR_BUFFER_TOO_SMALL = -6,
    AGM_V2_ERR_TRUNCATED = -7,
    AGM_V2_ERR_CHECKSUM = -8,
    AGM_V2_ERR_OOM = -9,
    AGM_V2_ERR_CODEC = -10
} agm_v2_status_t;

/* Returns an upper bound: fixed header + directory + raw residual bytes. */
size_t agm_v2_bound(uint32_t width, uint32_t height, uint8_t channels,
                    uint32_t tile_width, uint32_t tile_height);

/*
 * Encode one interleaved 8-bit grayscale/RGB/RGBA image.
 * threads <= 0 means use the OpenMP runtime default (or one thread without OpenMP).
 * zlib_level is 0..9; 1 is the recommended speed preset.
 * out_size is set to the required/produced byte count when non-NULL.
 */
agm_v2_status_t agm_v2_encode(
    const uint8_t *pixels, size_t pixel_bytes,
    uint32_t width, uint32_t height, uint8_t channels,
    uint32_t tile_width, uint32_t tile_height,
    int zlib_level, int threads,
    uint8_t *out, size_t out_capacity, size_t *out_size
);

/* AGM-L2 2.3ex RefTile mode: use independent v1.1-core AGMS tiles where smaller,
 * with single-tile RGB wavefronts and an adaptive multi-tile RGB component
 * selected by sampled residual entropy. Constant tiles use a repeated-sample
 * mode; RGBA uses separate RGB and alpha streams, preserving hidden RGB under
 * alpha zero. Legacy AGML streams remain readable and unchanged. */
agm_v2_status_t agm_v2_encode_reftile(
    const uint8_t *pixels, size_t pixel_bytes,
    uint32_t width, uint32_t height, uint8_t channels,
    uint32_t tile_width, uint32_t tile_height,
    int threads, uint8_t *out, size_t out_capacity, size_t *out_size
);
/* Experimental AGM-L2 2.3exex adaptive mode: a sampled RGB residual-entropy gate
 * avoids expensive coding on near-random tiles (raw fallback) and avoids tile
 * resets for low-entropy images (one full-frame tile). The middle band may use
 * independent prior-10 channel wavefronts and bounded hybrid OpenMP scheduling.
 */
agm_v2_status_t agm_v2_encode_reftile_ex(
    const uint8_t *pixels, size_t pixel_bytes,
    uint32_t width, uint32_t height, uint8_t channels,
    uint32_t tile_width, uint32_t tile_height,
    int threads, uint8_t *out, size_t out_capacity, size_t *out_size
);

/* Validate header and directory; optionally return basic metadata. */
agm_v2_status_t agm_v2_read_info(
    const uint8_t *data, size_t data_len,
    uint32_t *width, uint32_t *height, uint8_t *channels,
    uint32_t *tile_width, uint32_t *tile_height, uint32_t *tile_count,
    uint64_t *file_size
);

/* Decode and validate per-tile payload CRCs and reconstructed pixel CRCs. */
agm_v2_status_t agm_v2_decode(
    const uint8_t *data, size_t data_len,
    uint8_t *pixels, size_t pixel_capacity,
    int threads
);

const char *agm_v2_status_string(agm_v2_status_t status);

#ifdef __cplusplus
}
#endif
#endif
