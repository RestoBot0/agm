#include "agm_codec.h"
#include "agm_l1_core.h"

#include <limits.h>
#include <math.h>
#include <stdlib.h>
#include <string.h>
#include <zlib.h>
#if (defined(__GNUC__) || defined(__clang__)) && (defined(__x86_64__) || defined(__i386__))
#include <nmmintrin.h>
#define AGM_HAVE_CRC32C_SSE42 1
#endif
#ifdef _OPENMP
#include <omp.h>
#endif

#define V2_MAGIC "AGM2"
#define V2_DIR_RAW 0u
#define V2_DIR_ZLIB 1u
#define V2_DIR_AGML 2u
#define V2_DIR_RAW_PIXELS 3u
#define V2_DIR_SOLID 4u
#define V2_MAX_TILES 1048576u
#define V2_MAX_PIXELS ((uint64_t)AGM_V2_MAX_PIXELS)

static const uint32_t crc32c_table[256] = {
    0x00000000u,0xf26b8303u,0xe13b70f7u,0x1350f3f4u,0xc79a971fu,0x35f1141cu,0x26a1e7e8u,0xd4ca64ebu,
    0x8ad958cfu,0x78b2dbccu,0x6be22838u,0x9989ab3bu,0x4d43cfd0u,0xbf284cd3u,0xac78bf27u,0x5e133c24u,
    0x105ec76fu,0xe235446cu,0xf165b798u,0x030e349bu,0xd7c45070u,0x25afd373u,0x36ff2087u,0xc494a384u,
    0x9a879fa0u,0x68ec1ca3u,0x7bbcef57u,0x89d76c54u,0x5d1d08bfu,0xaf768bbcu,0xbc267848u,0x4e4dfb4bu,
    0x20bd8edeu,0xd2d60dddu,0xc186fe29u,0x33ed7d2au,0xe72719c1u,0x154c9ac2u,0x061c6936u,0xf477ea35u,
    0xaa64d611u,0x580f5512u,0x4b5fa6e6u,0xb93425e5u,0x6dfe410eu,0x9f95c20du,0x8cc531f9u,0x7eaeb2fau,
    0x30e349b1u,0xc288cab2u,0xd1d83946u,0x23b3ba45u,0xf779deaeu,0x05125dadu,0x1642ae59u,0xe4292d5au,
    0xba3a117eu,0x4851927du,0x5b016189u,0xa96ae28au,0x7da08661u,0x8fcb0562u,0x9c9bf696u,0x6ef07595u,
    0x417b1dbcu,0xb3109ebfu,0xa0406d4bu,0x522bee48u,0x86e18aa3u,0x748a09a0u,0x67dafa54u,0x95b17957u,
    0xcba24573u,0x39c9c670u,0x2a993584u,0xd8f2b687u,0x0c38d26cu,0xfe53516fu,0xed03a29bu,0x1f682198u,
    0x5125dad3u,0xa34e59d0u,0xb01eaa24u,0x42752927u,0x96bf4dccu,0x64d4cecfu,0x77843d3bu,0x85efbe38u,
    0xdbfc821cu,0x2997011fu,0x3ac7f2ebu,0xc8ac71e8u,0x1c661503u,0xee0d9600u,0xfd5d65f4u,0x0f36e6f7u,
    0x61c69362u,0x93ad1061u,0x80fde395u,0x72966096u,0xa65c047du,0x5437877eu,0x4767748au,0xb50cf789u,
    0xeb1fcbadu,0x197448aeu,0x0a24bb5au,0xf84f3859u,0x2c855cb2u,0xdeeedfb1u,0xcdbe2c45u,0x3fd5af46u,
    0x7198540du,0x83f3d70eu,0x90a324fau,0x62c8a7f9u,0xb602c312u,0x44694011u,0x5739b3e5u,0xa55230e6u,
    0xfb410cc2u,0x092a8fc1u,0x1a7a7c35u,0xe811ff36u,0x3cdb9bddu,0xceb018deu,0xdde0eb2au,0x2f8b6829u,
    0x82f63b78u,0x709db87bu,0x63cd4b8fu,0x91a6c88cu,0x456cac67u,0xb7072f64u,0xa457dc90u,0x563c5f93u,
    0x082f63b7u,0xfa44e0b4u,0xe9141340u,0x1b7f9043u,0xcfb5f4a8u,0x3dde77abu,0x2e8e845fu,0xdce5075cu,
    0x92a8fc17u,0x60c37f14u,0x73938ce0u,0x81f80fe3u,0x55326b08u,0xa759e80bu,0xb4091bffu,0x466298fcu,
    0x1871a4d8u,0xea1a27dbu,0xf94ad42fu,0x0b21572cu,0xdfeb33c7u,0x2d80b0c4u,0x3ed04330u,0xccbbc033u,
    0xa24bb5a6u,0x502036a5u,0x4370c551u,0xb11b4652u,0x65d122b9u,0x97baa1bau,0x84ea524eu,0x7681d14du,
    0x2892ed69u,0xdaf96e6au,0xc9a99d9eu,0x3bc21e9du,0xef087a76u,0x1d63f975u,0x0e330a81u,0xfc588982u,
    0xb21572c9u,0x407ef1cau,0x532e023eu,0xa145813du,0x758fe5d6u,0x87e466d5u,0x94b49521u,0x66df1622u,
    0x38cc2a06u,0xcaa7a905u,0xd9f75af1u,0x2b9cd9f2u,0xff56bd19u,0x0d3d3e1au,0x1e6dcdeeu,0xec064eedu,
    0xc38d26c4u,0x31e6a5c7u,0x22b65633u,0xd0ddd530u,0x0417b1dbu,0xf67c32d8u,0xe52cc12cu,0x1747422fu,
    0x49547e0bu,0xbb3ffd08u,0xa86f0efcu,0x5a048dffu,0x8ecee914u,0x7ca56a17u,0x6ff599e3u,0x9d9e1ae0u,
    0xd3d3e1abu,0x21b862a8u,0x32e8915cu,0xc083125fu,0x144976b4u,0xe622f5b7u,0xf5720643u,0x07198540u,
    0x590ab964u,0xab613a67u,0xb831c993u,0x4a5a4a90u,0x9e902e7bu,0x6cfbad78u,0x7fab5e8cu,0x8dc0dd8fu,
    0xe330a81au,0x115b2b19u,0x020bd8edu,0xf0605beeu,0x24aa3f05u,0xd6c1bc06u,0xc5914ff2u,0x37faccf1u,
    0x69e9f0d5u,0x9b8273d6u,0x88d28022u,0x7ab90321u,0xae7367cau,0x5c18e4c9u,0x4f48173du,0xbd23943eu,
    0xf36e6f75u,0x0105ec76u,0x12551f82u,0xe03e9c81u,0x34f4f86au,0xc69f7b69u,0xd5cf889du,0x27a40b9eu,
    0x79b737bau,0x8bdcb4b9u,0x988c474du,0x6ae7c44eu,0xbe2da0a5u,0x4c4623a6u,0x5f16d052u,0xad7d5351u
};

typedef struct {
    uint8_t *bytes;
    uint32_t stored_len;
    uint32_t pixel_crc;
    uint32_t payload_crc;
    uint8_t codec;
    agm_v2_status_t status;
} tile_result_t;

typedef struct {
    uint32_t width, height, tile_width, tile_height;
    uint32_t cols, rows, tile_count;
    uint8_t channels, transform;
    uint64_t payload_offset, file_size;
    uint32_t image_crc;
} parsed_header_t;

static uint32_t read_be32(const uint8_t *p) {
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) |
           ((uint32_t)p[2] << 8) | (uint32_t)p[3];
}
static uint64_t read_be64(const uint8_t *p) {
    return ((uint64_t)read_be32(p) << 32) | read_be32(p + 4);
}
static void write_be32(uint8_t *p, uint32_t v) {
    p[0]=(uint8_t)(v>>24); p[1]=(uint8_t)(v>>16); p[2]=(uint8_t)(v>>8); p[3]=(uint8_t)v;
}
static void write_be64(uint8_t *p, uint64_t v) {
    write_be32(p, (uint32_t)(v >> 32)); write_be32(p + 4, (uint32_t)v);
}
#ifdef AGM_HAVE_CRC32C_SSE42
__attribute__((target("sse4.2")))
static uint32_t crc_update_sse42(uint32_t crc,const uint8_t *p,size_t n) {
#if defined(__x86_64__)
    while (n>=8) {
        uint64_t word;
        memcpy(&word,p,sizeof(word));
        crc=(uint32_t)_mm_crc32_u64(crc,word);
        p+=8; n-=8;
    }
#endif
    while (n--) crc=_mm_crc32_u8(crc,*p++);
    return crc;
}
#endif
static uint32_t crc_update(uint32_t crc, const uint8_t *p, size_t n) {
#ifdef AGM_HAVE_CRC32C_SSE42
    if (__builtin_cpu_supports("sse4.2")) return crc_update_sse42(crc,p,n);
#endif
    for (size_t i=0; i<n; ++i) crc = crc32c_table[(crc ^ p[i]) & 255u] ^ (crc >> 8);
    return crc;
}
static uint32_t crc32c(const uint8_t *p, size_t n) {
    return crc_update(0xffffffffu, p, n) ^ 0xffffffffu;
}
static int valid_dims(uint32_t w, uint32_t h, uint8_t ch, size_t *bytes_out) {
    if (!w || !h || (ch != 1 && ch != 3 && ch != 4)) return 0;
    uint64_t pixels=(uint64_t)w*(uint64_t)h;
    if (pixels > V2_MAX_PIXELS || pixels > (uint64_t)SIZE_MAX / ch) return 0;
    if (bytes_out) *bytes_out=(size_t)pixels*ch;
    return 1;
}
static int valid_tiling(uint32_t w, uint32_t h, uint32_t tw, uint32_t th,
                        uint32_t *cols, uint32_t *rows, uint32_t *count) {
    if (!tw || !th) return 0;
    uint64_t c=((uint64_t)w+tw-1u)/tw, r=((uint64_t)h+th-1u)/th;
    uint64_t n=c*r;
    if (!c || !r || c>UINT32_MAX || r>UINT32_MAX || n>V2_MAX_TILES) return 0;
    *cols=(uint32_t)c; *rows=(uint32_t)r; *count=(uint32_t)n;
    return 1;
}
static uint32_t tile_raw_len(uint32_t tw, uint32_t th, uint8_t ch) {
    uint64_t n=(uint64_t)tw*th*ch;
    return n<=UINT32_MAX ? (uint32_t)n : 0;
}
static uint32_t paeth(uint8_t a, uint8_t b, uint8_t c) {
    int p=(int)a+(int)b-(int)c;
    int da=p-(int)a, db=p-(int)b, dc=p-(int)c;
    if (da<0) da=-da;
    if (db<0) db=-db;
    if (dc<0) dc=-dc;
    if (da<=db && da<=dc) return a;
    if (db<=dc) return b;
    return c;
}
static void transform_rgb(const uint8_t *src, uint8_t *dst, uint8_t ch) {
    if (ch==1) { dst[0]=src[0]; return; }
    uint8_t r=src[0], g=src[1], b=src[2];
    uint8_t co=(uint8_t)(r-b);
    uint8_t t=(uint8_t)(b+(co>>1));
    uint8_t cg=(uint8_t)(g-t);
    uint8_t y=(uint8_t)(t+(cg>>1));
    dst[0]=y; dst[1]=co; dst[2]=cg;
    if (ch==4) dst[3]=src[3];
}
static void inverse_rgb(uint8_t *px, uint8_t ch) {
    if (ch==1) return;
    uint8_t y=px[0], co=px[1], cg=px[2];
    uint8_t t=(uint8_t)(y-(cg>>1));
    uint8_t g=(uint8_t)(cg+t);
    uint8_t b=(uint8_t)(t-(co>>1));
    uint8_t r=(uint8_t)(co+b);
    px[0]=r; px[1]=g; px[2]=b;
}
static uint32_t tile_pixel_crc(const uint8_t *pixels, uint32_t image_w,
                               uint32_t x0, uint32_t y0, uint32_t tw,
                               uint32_t th, uint8_t ch) {
    uint32_t crc=0xffffffffu;
    size_t row=(size_t)tw*ch;
    for (uint32_t y=0; y<th; ++y) {
        const uint8_t *p=pixels+((size_t)(y0+y)*image_w+x0)*ch;
        crc=crc_update(crc,p,row);
    }
    return crc^0xffffffffu;
}
static uint32_t header_crc(const uint8_t *h) {
    uint32_t c=0xffffffffu;
    c=crc_update(c,h,60);
    const uint8_t zero[4]={0,0,0,0};
    c=crc_update(c,zero,4);
    c=crc_update(c,h+64,4);
    return c^0xffffffffu;
}
static uint64_t directory_offset_for(uint32_t count) { (void)count; return AGM_V2_HEADER_BYTES; }
static uint64_t payload_offset_for(uint32_t count) {
    return (uint64_t)AGM_V2_HEADER_BYTES+(uint64_t)count*AGM_V2_DIRECTORY_ENTRY_BYTES;
}
static void tile_geometry(const parsed_header_t *h, uint32_t id,
                          uint32_t *x0, uint32_t *y0, uint32_t *tw, uint32_t *th) {
    uint32_t col=id%h->cols, row=id/h->cols;
    *x0=col*h->tile_width; *y0=row*h->tile_height;
    *tw=h->width-*x0; if (*tw>h->tile_width) *tw=h->tile_width;
    *th=h->height-*y0; if (*th>h->tile_height) *th=h->tile_height;
}
static agm_v2_status_t make_tile(const uint8_t *pixels, const parsed_header_t *h,
                                 uint32_t id, int level, tile_result_t *result) {
    uint32_t x0,y0,tw,th; tile_geometry(h,id,&x0,&y0,&tw,&th);
    uint32_t raw_len=tile_raw_len(tw,th,h->channels);
    if (!raw_len) return AGM_V2_ERR_TOO_LARGE;
    uint8_t *trans=(uint8_t*)malloc(raw_len);
    uint8_t *resid=(uint8_t*)malloc(raw_len);
    if (!trans || !resid) { free(trans); free(resid); return AGM_V2_ERR_OOM; }
    size_t idx=0;
    for (uint32_t y=0; y<th; ++y) {
        const uint8_t *row=pixels+((size_t)(y0+y)*h->width+x0)*h->channels;
        for (uint32_t x=0; x<tw; ++x) {
            transform_rgb(row+(size_t)x*h->channels, trans+idx, h->channels);
            idx+=h->channels;
        }
    }
    for (uint32_t y=0; y<th; ++y) for (uint32_t x=0; x<tw; ++x) {
        size_t base=((size_t)y*tw+x)*h->channels;
        for (uint8_t c=0; c<h->channels; ++c) {
            uint8_t a=x?trans[base-h->channels+c]:0;
            uint8_t b=y?trans[base-(size_t)tw*h->channels+c]:0;
            uint8_t ul=(x&&y)?trans[base-(size_t)tw*h->channels-h->channels+c]:0;
            uint8_t p=(uint8_t)paeth(a,b,ul);
            resid[base+c]=(uint8_t)(trans[base+c]-p);
        }
    }
    result->pixel_crc=tile_pixel_crc(pixels,h->width,x0,y0,tw,th,h->channels);
    result->codec=V2_DIR_RAW; result->bytes=resid; result->stored_len=raw_len;
    uLongf bound=compressBound((uLong)raw_len);
    if (level>0 && bound<=UINT32_MAX) {
        uint8_t *comp=(uint8_t*)malloc((size_t)bound);
        if (comp) {
            uLongf comp_len=bound;
            int zr=compress2(comp,&comp_len,resid,(uLong)raw_len,level);
            if (zr==Z_OK && comp_len<raw_len) {
                free(result->bytes); result->bytes=comp;
                result->stored_len=(uint32_t)comp_len; result->codec=V2_DIR_ZLIB;
            } else free(comp);
        }
    }
    result->payload_crc=crc32c(result->bytes,result->stored_len);
    free(trans);
    return AGM_V2_OK;
}
static void copy_raw_tile(const uint8_t *pixels, const parsed_header_t *h,
                          uint32_t x0, uint32_t y0, uint32_t tw, uint32_t th,
                          uint8_t *dst) {
    size_t row_bytes=(size_t)tw*h->channels;
    for (uint32_t y=0; y<th; ++y) {
        const uint8_t *src=pixels+((size_t)(y0+y)*h->width+x0)*h->channels;
        memcpy(dst+(size_t)y*row_bytes,src,row_bytes);
    }
}
static int agml_header_matches(const uint8_t *p, size_t n, uint32_t w,
                               uint32_t h, uint8_t channels) {
    if (!p || n<13 || p[0]!='A' || p[1]!='G' || p[2]!='M' ||
        (((uint32_t)p[4]<<8)|p[5])!=w || (((uint32_t)p[6]<<8)|p[7])!=h ||
        p[8]!=channels) return 0;
    if (p[3]=='L') return 1;
    if (p[3]!='S' || n<14) return 0;
    if (p[9]<10) return 1;
    return p[9]==10 && channels==3 && n>=30;
}
static int tile_solid_sample(const uint8_t *pixels, const parsed_header_t *h,
                              uint32_t x0, uint32_t y0, uint32_t tw, uint32_t th,
                              uint8_t sample[4]) {
    const uint8_t *first=pixels+((size_t)y0*h->width+x0)*h->channels;
    memcpy(sample,first,h->channels);
    for (uint32_t y=0; y<th; ++y) {
        const uint8_t *row=pixels+((size_t)(y0+y)*h->width+x0)*h->channels;
        for (uint32_t x=0; x<tw; ++x)
            if (memcmp(row+(size_t)x*h->channels,sample,h->channels)!=0) return 0;
    }
    return 1;
}
static int tile_prefers_fast_flat(const uint8_t *pixels,const parsed_header_t *h,
                                  uint32_t x0,uint32_t y0,uint32_t tw,uint32_t th) {
    if (tw<3 || th<2) return 0;
    uint64_t total=(uint64_t)(tw-2u)*(th-1u),flat=0;
    for (uint32_t y=1;y<th;y++) for (uint32_t x=1;x+1<tw;x++) {
        const uint8_t *C=pixels+((size_t)(y0+y)*h->width+x0+x)*h->channels;
        const uint8_t *W=pixels+((size_t)(y0+y)*h->width+x0+x-1u)*h->channels;
        const uint8_t *N=pixels+((size_t)(y0+y-1u)*h->width+x0+x)*h->channels;
        const uint8_t *NW=N-h->channels;
        const uint8_t *NE=N+h->channels;
        if (memcmp(C,W,h->channels)==0 && memcmp(W,N,h->channels)==0 &&
            memcmp(N,NW,h->channels)==0 && memcmp(N,NE,h->channels)==0) flat++;
    }
    return flat*100u>=total*4u;
}
#define AGM_WAVEFRONT_MIN_PIXELS 65536u
/* Cheap 2.3ex gate: sample left-neighbor residuals. If every RGB channel is
 * near-uniform at this sample size, AGMS is very unlikely to beat raw bytes;
 * use the lossless raw tile directly rather than paying the full predictor and
 * range-coder cost. The conservative threshold avoids classifying textured but
 * compressible tiles as noise. */
static double tile_predictive_entropy_bits(const uint8_t *pixels,const parsed_header_t *h,
        uint32_t x0,uint32_t y0,uint32_t tw,uint32_t th) {
    if (tw<2 || th<1) return -1.0;
    size_t total=(size_t)tw*th;
    size_t samples=total<2048u?total:2048u;
    if (samples<512u) return -1.0;
    uint32_t hist[3][256]={{0}};
    uint32_t counts[3]={0,0,0};
    for (size_t k=0;k<samples;k++) {
        size_t idx=(size_t)(((uint64_t)(k+1u)*(uint64_t)total)/(uint64_t)(samples+1u));
        uint32_t y=(uint32_t)(idx/tw),x=(uint32_t)(idx%tw);
        if (x==0) continue;
        const uint8_t *cur=pixels+((size_t)(y0+y)*h->width+x0+x)*3u;
        const uint8_t *left=cur-3;
        for (int c=0;c<3;c++) {
            uint8_t residual=(uint8_t)(cur[c]-left[c]);
            hist[c][residual]++;
            counts[c]++;
        }
    }
    double entropy_sum=0.0;
    for (int c=0;c<3;c++) {
        if (counts[c]<512u) return -1.0;
        double entropy=log2((double)counts[c]);
        for (int b=0;b<256;b++) if (hist[c][b])
            entropy-=(double)hist[c][b]*log2((double)hist[c][b])/(double)counts[c];
        entropy_sum+=entropy;
    }
    return entropy_sum/3.0;
}
static agm_v2_status_t make_reftile(const uint8_t *pixels, const parsed_header_t *h,
                                    uint32_t id, int threads, int wavefront_ex,
                                    tile_result_t *result) {
    uint32_t x0,y0,tw,th; tile_geometry(h,id,&x0,&y0,&tw,&th);
    uint8_t legacy_prior=(h->tile_count>1 && tile_prefers_fast_flat(pixels,h,x0,y0,tw,th))?9:8;
    /* Single-tile behavior remains the regular prior-10 wavefront path.
     * In 2.3ex, eligible multi-tile RGB tiles also use prior 10, unless the
     * established flat-run prior 9 was selected for that tile. */
    uint8_t prior_id=(h->tile_count==1 && h->channels>=3 &&
        (uint64_t)tw*th>=AGM_WAVEFRONT_MIN_PIXELS)?10:
        ((wavefront_ex && h->tile_count>1 && h->channels==3 && legacy_prior==8 &&
          (uint64_t)tw*th>=AGM_WAVEFRONT_MIN_PIXELS)?10:legacy_prior);
    uint32_t raw_len=tile_raw_len(tw,th,h->channels);
    if (!raw_len) return AGM_V2_ERR_TOO_LARGE;
    int full_image_tile=(x0==0 && y0==0 && tw==h->width && th==h->height);
    result->pixel_crc=full_image_tile?0:tile_pixel_crc(pixels,h->width,x0,y0,tw,th,h->channels);
    uint8_t sample[4];
    if (raw_len>h->channels && tile_solid_sample(pixels,h,x0,y0,tw,th,sample)) {
        result->bytes=(uint8_t*)malloc(h->channels);
        if (!result->bytes) return AGM_V2_ERR_OOM;
        memcpy(result->bytes,sample,h->channels);
        result->codec=V2_DIR_SOLID;
        result->stored_len=h->channels;
        result->payload_crc=crc32c(result->bytes,result->stored_len);
        return AGM_V2_OK;
    }
    if (tw>65535u || th>65535u) return AGM_V2_ERR_TOO_LARGE;
    result->codec=V2_DIR_RAW_PIXELS;
    result->stored_len=raw_len;
    result->bytes=NULL;
    if (wavefront_ex && h->channels==3 &&
        (uint64_t)tw*th>=AGM_WAVEFRONT_MIN_PIXELS &&
        tile_predictive_entropy_bits(pixels,h,x0,y0,tw,th)>=7.75) {
        result->bytes=(uint8_t*)malloc(raw_len);
        if (!result->bytes) return AGM_V2_ERR_OOM;
        copy_raw_tile(pixels,h,x0,y0,tw,th,result->bytes);
        result->payload_crc=crc32c(result->bytes,raw_len);
        return AGM_V2_OK;
    }

    if (h->channels==1 || h->channels==3) {
        if (raw_len>13u) {
            int full_tile=(x0==0 && y0==0 && tw==h->width && th==h->height);
            uint8_t *tile_alloc=full_tile?NULL:(uint8_t*)malloc(raw_len);
            const uint8_t *tile=full_tile?pixels:tile_alloc;
            uint8_t *coded=(uint8_t*)malloc(raw_len);
            if ((!full_tile && !tile_alloc) || !coded) {
                free(tile_alloc); free(coded); free(result->bytes); result->bytes=NULL;
                return AGM_V2_ERR_OOM;
            }
            if (!full_tile) copy_raw_tile(pixels,h,x0,y0,tw,th,tile_alloc);
            size_t n=0;
            if (wavefront_ex && h->tile_count>1 && h->channels==3 &&
                prior_id==10 && legacy_prior!=10) {
                n=agm_encode_lossless_prior_threads(tile,(int)tw,(int)th,3,
                    coded,raw_len,10,threads);
                /* Keep a valid established stream if experimental allocation
                 * fails; normal raw fallback remains the final safety net. */
                if (!n) n=agm_encode_lossless_prior_threads(tile,(int)tw,(int)th,3,
                    coded,raw_len,legacy_prior,threads);
            } else {
                n=agm_encode_lossless_prior_threads(tile,(int)tw,(int)th,h->channels,
                    coded,raw_len,prior_id,threads);
            }
            if (n>0 && n<raw_len) {
                free(result->bytes); result->bytes=coded; coded=NULL;
                result->codec=V2_DIR_AGML; result->stored_len=(uint32_t)n;
            } else {
                result->bytes=(uint8_t*)malloc(raw_len);
                if (!result->bytes) { free(tile_alloc); free(coded); return AGM_V2_ERR_OOM; }
                copy_raw_tile(pixels,h,x0,y0,tw,th,result->bytes);
            }
            free(tile_alloc); free(coded);
        } else {
            result->bytes=(uint8_t*)malloc(raw_len);
            if (!result->bytes) return AGM_V2_ERR_OOM;
            copy_raw_tile(pixels,h,x0,y0,tw,th,result->bytes);
        }
    } else {
        result->bytes=(uint8_t*)malloc(raw_len);
        if (!result->bytes) return AGM_V2_ERR_OOM;
        size_t npix=(size_t)tw*th;
        if (raw_len>30u) {
            uint8_t *rgb=(uint8_t*)calloc(npix*3u,1);
            uint8_t *alpha=(uint8_t*)calloc(npix,1);
            uint8_t *rgb_coded=(uint8_t*)malloc(raw_len);
            uint8_t *alpha_coded=(uint8_t*)malloc(raw_len);
            if (!rgb || !alpha || !rgb_coded || !alpha_coded) {
                free(rgb); free(alpha); free(rgb_coded); free(alpha_coded);
                free(result->bytes); result->bytes=NULL; return AGM_V2_ERR_OOM;
            }
            for (uint32_t y=0; y<th; ++y) {
                const uint8_t *src=pixels+((size_t)(y0+y)*h->width+x0)*4u;
                for (uint32_t x=0; x<tw; ++x) {
                    size_t i=(size_t)y*tw+x;
                    memcpy(rgb+i*3u,src+(size_t)x*4u,3);
                    alpha[i]=src[(size_t)x*4u+3];
                }
            }
            size_t nrgb=agm_encode_lossless_prior_threads(rgb,(int)tw,(int)th,3,
                rgb_coded,raw_len,prior_id,threads);
            uint8_t alpha_prior=(prior_id==10)?8:prior_id;
            size_t na=agm_encode_lossless_prior_threads(alpha,(int)tw,(int)th,1,
                alpha_coded,raw_len,alpha_prior,threads);
            uint64_t combined=4u+(uint64_t)nrgb+(uint64_t)na;
            if (nrgb>0 && na>0 && nrgb<=UINT32_MAX && combined<raw_len) {
                uint8_t *payload=(uint8_t*)malloc((size_t)combined);
                if (!payload) {
                    free(rgb); free(alpha); free(rgb_coded); free(alpha_coded);
                    free(result->bytes); result->bytes=NULL; return AGM_V2_ERR_OOM;
                }
                write_be32(payload,(uint32_t)nrgb);
                memcpy(payload+4,rgb_coded,nrgb);
                memcpy(payload+4+nrgb,alpha_coded,na);
                free(result->bytes); result->bytes=payload;
                result->stored_len=(uint32_t)combined; result->codec=V2_DIR_AGML;
            } else {
                for (uint32_t y=0; y<th; ++y) {
                    const uint8_t *src=pixels+((size_t)(y0+y)*h->width+x0)*4u;
                    memcpy(result->bytes+(size_t)y*tw*4u,src,(size_t)tw*4u);
                }
            }
            free(rgb); free(alpha); free(rgb_coded); free(alpha_coded);
        } else {
            for (uint32_t y=0; y<th; ++y) {
                const uint8_t *src=pixels+((size_t)(y0+y)*h->width+x0)*4u;
                memcpy(result->bytes+(size_t)y*tw*4u,src,(size_t)tw*4u);
            }
        }
    }
    result->payload_crc=crc32c(result->bytes,result->stored_len);
    return AGM_V2_OK;
}
static agm_v2_status_t parse_header(const uint8_t *data, size_t len, parsed_header_t *out) {
    if (!data || !out) return AGM_V2_ERR_INVALID_ARG;
    if (len<4) return AGM_V2_ERR_TRUNCATED;
    if (memcmp(data,V2_MAGIC,4)!=0) return AGM_V2_ERR_BAD_MAGIC;
    if (len<AGM_V2_HEADER_BYTES) return AGM_V2_ERR_TRUNCATED;
    if (data[4]!=AGM_V2_VERSION_MAJOR || data[5]>AGM_V2_VERSION_MINOR) return AGM_V2_ERR_UNSUPPORTED;
    if (((uint32_t)data[6]<<8|data[7])!=AGM_V2_HEADER_BYTES) return AGM_V2_ERR_UNSUPPORTED;
    if (data[8]!=0 || data[10]!=8) return AGM_V2_ERR_UNSUPPORTED;
    uint8_t ch=data[9], transform=data[11];
    if ((ch!=1 && ch!=3 && ch!=4) || transform>1 || (ch==1 && transform!=0)) return AGM_V2_ERR_UNSUPPORTED;
    uint32_t w=read_be32(data+12), h=read_be32(data+16);
    uint32_t tw=read_be32(data+20), th=read_be32(data+24);
    size_t image_bytes;
    if (!valid_dims(w,h,ch,&image_bytes)) return AGM_V2_ERR_TOO_LARGE;
    (void)image_bytes;
    uint32_t cols,rows,count;
    if (!valid_tiling(w,h,tw,th,&cols,&rows,&count)) return AGM_V2_ERR_BAD_HEADER;
    if (read_be32(data+28)!=cols || read_be32(data+32)!=rows || read_be32(data+36)!=count) return AGM_V2_ERR_BAD_HEADER;
    if (read_be64(data+40)!=directory_offset_for(count) || read_be64(data+48)!=payload_offset_for(count)) return AGM_V2_ERR_BAD_HEADER;
    if (read_be32(data+60)!=header_crc(data)) return AGM_V2_ERR_CHECKSUM;
    uint64_t dir_off=read_be64(data+40), payload_off=read_be64(data+48);
    uint64_t dir_len=(uint64_t)count*AGM_V2_DIRECTORY_ENTRY_BYTES;
    if (dir_off>len || dir_len>len-dir_off || payload_off!=dir_off+dir_len || payload_off>len) return AGM_V2_ERR_TRUNCATED;
    if (read_be32(data+64)!=crc32c(data+(size_t)dir_off,(size_t)dir_len)) return AGM_V2_ERR_CHECKSUM;
    uint64_t prev=payload_off;
    for (uint32_t id=0; id<count; ++id) {
        const uint8_t *e=data+(size_t)dir_off+(size_t)id*AGM_V2_DIRECTORY_ENTRY_BYTES;
        uint64_t off=read_be64(e); uint32_t stored=read_be32(e+8);
        uint8_t codec=e[20];
        uint32_t x0,y0,ew,eh; parsed_header_t tmp={w,h,tw,th,cols,rows,count,ch,transform,payload_off,len,read_be32(data+56)};
        tile_geometry(&tmp,id,&x0,&y0,&ew,&eh);
        uint32_t raw=tile_raw_len(ew,eh,ch);
        if (!raw || e[21] || e[22] || e[23] || codec>V2_DIR_SOLID) return AGM_V2_ERR_BAD_HEADER;
        if (!stored) return AGM_V2_ERR_BAD_HEADER;
        if ((codec==V2_DIR_RAW || codec==V2_DIR_RAW_PIXELS) && stored!=raw) return AGM_V2_ERR_BAD_HEADER;
        if (codec<=V2_DIR_ZLIB && transform!=(ch==1?0:1)) return AGM_V2_ERR_BAD_HEADER;
        if ((codec==V2_DIR_AGML || codec==V2_DIR_RAW_PIXELS || codec==V2_DIR_SOLID) && transform!=0) return AGM_V2_ERR_BAD_HEADER;
        if (codec==V2_DIR_AGML && (stored>=raw || stored<(ch==4?30u:13u))) return AGM_V2_ERR_BAD_HEADER;
        if (codec==V2_DIR_SOLID && (raw<=ch || stored!=ch)) return AGM_V2_ERR_BAD_HEADER;
        if (off!=prev || off>len || stored>len-off) return AGM_V2_ERR_TRUNCATED;
        prev=off+stored;
    }
    if (prev!=len) return AGM_V2_ERR_BAD_HEADER;
    if (count==1 && read_be32(data+(size_t)dir_off+12)!=read_be32(data+56))
        return AGM_V2_ERR_CHECKSUM;
    out->width=w; out->height=h; out->tile_width=tw; out->tile_height=th;
    out->cols=cols; out->rows=rows; out->tile_count=count; out->channels=ch;
    out->transform=transform; out->payload_offset=payload_off; out->file_size=len;
    out->image_crc=read_be32(data+56);
    return AGM_V2_OK;
}
size_t agm_v2_bound(uint32_t w,uint32_t h,uint8_t ch,uint32_t tw,uint32_t th) {
    size_t image_bytes; uint32_t cols,rows,count;
    if (!valid_dims(w,h,ch,&image_bytes) || !valid_tiling(w,h,tw,th,&cols,&rows,&count)) return 0;
    uint64_t n=(uint64_t)AGM_V2_HEADER_BYTES+(uint64_t)count*AGM_V2_DIRECTORY_ENTRY_BYTES+image_bytes;
    if (n>SIZE_MAX) return 0;
    return (size_t)n;
}
#ifdef _OPENMP
static void ex_tile_thread_plan(uint32_t count,int requested,int *outer,int *inner) {
    int total=requested>0?requested:omp_get_max_threads();
    if (total<1) total=1;
    if (count<=1) { *outer=1; *inner=total<3?total:3; return; }
    if (total>=4) {
        *inner=2;
        *outer=(int)count < total/2 ? (int)count : total/2;
        if (*outer<1) *outer=1;
    } else {
        *inner=1;
        *outer=(int)count < total ? (int)count : total;
        if (*outer<1) *outer=1;
    }
}
#endif
static agm_v2_status_t encode_core(const uint8_t *pixels,size_t pixel_bytes,
    uint32_t w,uint32_t h,uint8_t ch,uint32_t tw,uint32_t th,
    int level,int threads,int reftile,int wavefront_ex,uint8_t *out,size_t out_cap,size_t *out_size) {
    if (out_size) *out_size=0;
    size_t image_bytes; uint32_t cols,rows,count;
    if (!pixels || !valid_dims(w,h,ch,&image_bytes) || pixel_bytes!=image_bytes ||
        !valid_tiling(w,h,tw,th,&cols,&rows,&count) ||
        (!reftile && (level<0 || level>9))) return AGM_V2_ERR_INVALID_ARG;
    if (reftile && (tw>65535u || th>65535u)) return AGM_V2_ERR_TOO_LARGE;
    uint64_t work_bytes=(uint64_t)count*sizeof(tile_result_t);
    if (work_bytes>SIZE_MAX) return AGM_V2_ERR_TOO_LARGE;
    tile_result_t *tiles=(tile_result_t*)calloc(count,sizeof(tile_result_t));
    if (!tiles) return AGM_V2_ERR_OOM;
    parsed_header_t hdr={w,h,tw,th,cols,rows,count,ch,(uint8_t)(reftile?0:(ch==1?0:1)),0,0,0};
#ifdef _OPENMP
    if (count>1) {
        int nt=threads>0?threads:omp_get_max_threads(); if (nt<1) nt=1;
        int inner_threads=threads, saved_levels=omp_get_max_active_levels();
        if (wavefront_ex && reftile) {
            ex_tile_thread_plan(count,threads,&nt,&inner_threads);
            omp_set_max_active_levels(2);
        }
#pragma omp parallel for schedule(static) num_threads(nt)
        for (uint32_t id=0; id<count; ++id)
            tiles[id].status=reftile ? make_reftile(pixels,&hdr,id,
                (wavefront_ex && reftile)?inner_threads:threads,wavefront_ex,&tiles[id]) : make_tile(pixels,&hdr,id,level,&tiles[id]);
        if (wavefront_ex && reftile) omp_set_max_active_levels(saved_levels);
    } else {
        tiles[0].status=reftile ? make_reftile(pixels,&hdr,0,threads,wavefront_ex,&tiles[0]) : make_tile(pixels,&hdr,0,level,&tiles[0]);
    }
#else
    (void)threads;
    for (uint32_t id=0; id<count; ++id)
        tiles[id].status=reftile ? make_reftile(pixels,&hdr,id,1,wavefront_ex,&tiles[id]) : make_tile(pixels,&hdr,id,level,&tiles[id]);
#endif
    agm_v2_status_t status=AGM_V2_OK;
    uint64_t payload_off=payload_offset_for(count), total=payload_off;
    for (uint32_t id=0; id<count; ++id) {
        if (tiles[id].status!=AGM_V2_OK) { status=tiles[id].status; break; }
        total+=tiles[id].stored_len;
        if (total>SIZE_MAX) { status=AGM_V2_ERR_TOO_LARGE; break; }
    }
    if (out_size && total<=SIZE_MAX) *out_size=(size_t)total;
    if (status==AGM_V2_OK && (!out || out_cap<(size_t)total)) status=AGM_V2_ERR_BUFFER_TOO_SMALL;
    if (status==AGM_V2_OK) {
        uint32_t image_crc=crc32c(pixels,image_bytes);
        if (count==1 && reftile) tiles[0].pixel_crc=image_crc;
        memset(out,0,AGM_V2_HEADER_BYTES);
        memcpy(out,V2_MAGIC,4); out[4]=AGM_V2_VERSION_MAJOR; out[5]=AGM_V2_VERSION_MINOR;
        out[6]=0; out[7]=AGM_V2_HEADER_BYTES; out[8]=0; out[9]=ch; out[10]=8; out[11]=hdr.transform;
        write_be32(out+12,w); write_be32(out+16,h); write_be32(out+20,tw); write_be32(out+24,th);
        write_be32(out+28,cols); write_be32(out+32,rows); write_be32(out+36,count);
        write_be64(out+40,directory_offset_for(count)); write_be64(out+48,payload_off);
        write_be32(out+56,image_crc);
        uint64_t next=payload_off;
        for (uint32_t id=0; id<count; ++id) {
            uint8_t *e=out+AGM_V2_HEADER_BYTES+(size_t)id*AGM_V2_DIRECTORY_ENTRY_BYTES;
            write_be64(e,next); write_be32(e+8,tiles[id].stored_len);
            write_be32(e+12,tiles[id].pixel_crc); write_be32(e+16,tiles[id].payload_crc);
            e[20]=tiles[id].codec; e[21]=e[22]=e[23]=0;
            memcpy(out+(size_t)next,tiles[id].bytes,tiles[id].stored_len);
            next+=tiles[id].stored_len;
        }
        write_be32(out+64,crc32c(out+AGM_V2_HEADER_BYTES,(size_t)count*AGM_V2_DIRECTORY_ENTRY_BYTES));
        write_be32(out+60,header_crc(out));
        if (out_size) *out_size=(size_t)total;
    }
    for (uint32_t i=0; i<count; ++i) free(tiles[i].bytes);
    free(tiles);
    return status;
}
agm_v2_status_t agm_v2_encode(const uint8_t *pixels,size_t pixel_bytes,
    uint32_t w,uint32_t h,uint8_t ch,uint32_t tw,uint32_t th,
    int level,int threads,uint8_t *out,size_t out_cap,size_t *out_size) {
    return encode_core(pixels,pixel_bytes,w,h,ch,tw,th,level,threads,0,0,out,out_cap,out_size);
}
static agm_v2_status_t encode_single_reftile(const uint8_t *pixels,uint32_t w,uint32_t h,
    uint8_t ch,uint32_t tw,uint32_t th,int threads,uint8_t *out,size_t out_cap,size_t *out_size) {
    uint32_t raw_len=tile_raw_len(w,h,ch);
    size_t required=(size_t)AGM_V2_HEADER_BYTES+AGM_V2_DIRECTORY_ENTRY_BYTES+raw_len;
    if (out_size) *out_size=0;
    if (!raw_len || !out || out_cap<required) return AGM_V2_ERR_BUFFER_TOO_SMALL;
    uint8_t *payload=out+AGM_V2_HEADER_BYTES+AGM_V2_DIRECTORY_ENTRY_BYTES;
    uint8_t codec=V2_DIR_RAW_PIXELS;
    uint32_t stored=raw_len;
    uint8_t sample[4];
    parsed_header_t hdr={w,h,tw,th,1,1,1,ch,0,0,0,0};
    if (raw_len>ch && tile_solid_sample(pixels,&hdr,0,0,w,h,sample)) {
        memcpy(payload,sample,ch); codec=V2_DIR_SOLID; stored=ch;
    } else {
        uint8_t prior=(ch==3 && (uint64_t)w*h>=AGM_WAVEFRONT_MIN_PIXELS)?10:8;
        size_t n=agm_encode_lossless_prior_threads(pixels,(int)w,(int)h,ch,
            payload,raw_len,prior,threads);
        if (n>0 && n<raw_len) { codec=V2_DIR_AGML; stored=(uint32_t)n; }
        else memcpy(payload,pixels,raw_len);
    }
    uint32_t image_crc=crc32c(pixels,raw_len);
    memset(out,0,AGM_V2_HEADER_BYTES);
    memcpy(out,V2_MAGIC,4); out[4]=AGM_V2_VERSION_MAJOR; out[5]=AGM_V2_VERSION_MINOR;
    out[6]=0; out[7]=AGM_V2_HEADER_BYTES; out[8]=0; out[9]=ch; out[10]=8; out[11]=0;
    write_be32(out+12,w); write_be32(out+16,h); write_be32(out+20,tw); write_be32(out+24,th);
    write_be32(out+28,1); write_be32(out+32,1); write_be32(out+36,1);
    write_be64(out+40,AGM_V2_HEADER_BYTES);
    write_be64(out+48,AGM_V2_HEADER_BYTES+AGM_V2_DIRECTORY_ENTRY_BYTES);
    write_be32(out+56,image_crc);
    uint8_t *entry=out+AGM_V2_HEADER_BYTES;
    write_be64(entry,AGM_V2_HEADER_BYTES+AGM_V2_DIRECTORY_ENTRY_BYTES);
    write_be32(entry+8,stored); write_be32(entry+12,image_crc);
    write_be32(entry+16,crc32c(payload,stored));
    entry[20]=codec; entry[21]=entry[22]=entry[23]=0;
    write_be32(out+64,crc32c(entry,AGM_V2_DIRECTORY_ENTRY_BYTES));
    write_be32(out+60,header_crc(out));
    if (out_size) *out_size=(size_t)AGM_V2_HEADER_BYTES+AGM_V2_DIRECTORY_ENTRY_BYTES+stored;
    return AGM_V2_OK;
}
agm_v2_status_t agm_v2_encode_reftile(const uint8_t *pixels,size_t pixel_bytes,
    uint32_t w,uint32_t h,uint8_t ch,uint32_t tw,uint32_t th,
    int threads,uint8_t *out,size_t out_cap,size_t *out_size) {
    size_t image_bytes=0; uint32_t cols=0,rows=0,count=0;
    int valid=pixels && valid_dims(w,h,ch,&image_bytes) && pixel_bytes==image_bytes &&
        valid_tiling(w,h,tw,th,&cols,&rows,&count);
    if (valid && count==1 && ch!=4 && w<=65535u && h<=65535u &&
        tw<=65535u && th<=65535u && out &&
        (uint64_t)AGM_V2_HEADER_BYTES+AGM_V2_DIRECTORY_ENTRY_BYTES+
            (uint64_t)image_bytes<=out_cap)
        return encode_single_reftile(pixels,w,h,ch,tw,th,threads,out,out_cap,out_size);
#if AGM_V2_VERSION_MINOR >= 3
    /* In AGM2.3, the adaptive experimental component is invoked only for
     * multi-tile RGB RefTile jobs; 2.2 keeps its established encoder path. */
    if (valid && count>1 && ch==3)
        return agm_v2_encode_reftile_ex(pixels,pixel_bytes,w,h,ch,tw,th,
                                        threads,out,out_cap,out_size);
#endif
    return encode_core(pixels,pixel_bytes,w,h,ch,tw,th,0,threads,1,0,out,out_cap,out_size);
}
agm_v2_status_t agm_v2_encode_reftile_ex(const uint8_t *pixels,size_t pixel_bytes,
    uint32_t w,uint32_t h,uint8_t ch,uint32_t tw,uint32_t th,
    int threads,uint8_t *out,size_t out_cap,size_t *out_size) {
    size_t image_bytes; uint32_t cols,rows,count;
    if (!pixels || !valid_dims(w,h,ch,&image_bytes) || pixel_bytes!=image_bytes ||
        !valid_tiling(w,h,tw,th,&cols,&rows,&count)) return AGM_V2_ERR_INVALID_ARG;
    if (tw>65535u || th>65535u) return AGM_V2_ERR_TOO_LARGE;
    if (count>1 && ch==3 && w<=65535u && h<=65535u) {
        parsed_header_t full={w,h,w,h,1,1,1,ch,0,0,0,0};
        double entropy=tile_predictive_entropy_bits(pixels,&full,0,0,w,h);
        /* Adaptive mode: low local residual entropy is hurt by tile resets, so
         * keep one full-frame prior-10 tile. Near-uniform residual noise is
         * better served by the raw fallback, also as one tile. The middle band
         * is where independent wavefront tiles have shown useful trade-offs. */
        if (entropy>=0.0 && entropy<4.5)
            return encode_single_reftile(pixels,w,h,ch,w,h,threads,out,out_cap,out_size);
        if (entropy>=7.75)
            return encode_core(pixels,pixel_bytes,w,h,ch,w,h,0,threads,1,1,out,out_cap,out_size);
    }
    return encode_core(pixels,pixel_bytes,w,h,ch,tw,th,0,threads,1,1,out,out_cap,out_size);
}
agm_v2_status_t agm_v2_read_info(const uint8_t *data,size_t len,
    uint32_t *w,uint32_t *h,uint8_t *ch,uint32_t *tw,uint32_t *th,
    uint32_t *count,uint64_t *file_size) {
    parsed_header_t p; agm_v2_status_t s=parse_header(data,len,&p); if (s!=AGM_V2_OK) return s;
    if (w) *w=p.width;
    if (h) *h=p.height;
    if (ch) *ch=p.channels;
    if (tw) *tw=p.tile_width;
    if (th) *th=p.tile_height;
    if (count) *count=p.tile_count;
    if (file_size) *file_size=p.file_size;
    return AGM_V2_OK;
}
static agm_v2_status_t decode_tile(const uint8_t *data,const parsed_header_t *h,
                                   uint32_t id,uint8_t *pixels,int threads) {
    const uint8_t *e=data+AGM_V2_HEADER_BYTES+(size_t)id*AGM_V2_DIRECTORY_ENTRY_BYTES;
    uint64_t off=read_be64(e); uint32_t stored=read_be32(e+8);
    uint32_t expected_crc=read_be32(e+12), expected_payload_crc=read_be32(e+16);
    uint8_t codec=e[20];
    if (crc32c(data+(size_t)off,stored)!=expected_payload_crc) return AGM_V2_ERR_CHECKSUM;
    uint32_t x0,y0,tw,th; tile_geometry(h,id,&x0,&y0,&tw,&th);
    uint32_t raw_len=tile_raw_len(tw,th,h->channels);
    if (!raw_len) return AGM_V2_ERR_TOO_LARGE;
    if (codec==V2_DIR_SOLID) {
        for (uint32_t y=0; y<th; ++y) {
            uint8_t *row=pixels+((size_t)(y0+y)*h->width+x0)*h->channels;
            for (uint32_t x=0; x<tw; ++x)
                memcpy(row+(size_t)x*h->channels,data+(size_t)off,h->channels);
        }
        if (h->tile_count==1) return AGM_V2_OK;
        uint32_t actual=tile_pixel_crc(pixels,h->width,x0,y0,tw,th,h->channels);
        return actual==expected_crc ? AGM_V2_OK : AGM_V2_ERR_CHECKSUM;
    }
    if (codec==V2_DIR_RAW_PIXELS) {
        size_t row_bytes=(size_t)tw*h->channels;
        for (uint32_t y=0; y<th; ++y)
            memcpy(pixels+((size_t)(y0+y)*h->width+x0)*h->channels,
                   data+(size_t)off+(size_t)y*row_bytes,row_bytes);
        if (h->tile_count==1) return AGM_V2_OK;
        uint32_t actual=tile_pixel_crc(pixels,h->width,x0,y0,tw,th,h->channels);
        return actual==expected_crc ? AGM_V2_OK : AGM_V2_ERR_CHECKSUM;
    }
    if (codec==V2_DIR_AGML) {
        if (h->channels==4) {
            if (stored<30u) return AGM_V2_ERR_BAD_HEADER;
            uint32_t rgb_len=read_be32(data+(size_t)off);
            if (rgb_len<13u || rgb_len>(uint32_t)(stored-4u) ||
                !agml_header_matches(data+(size_t)off+4,rgb_len,tw,th,3) ||
                !agml_header_matches(data+(size_t)off+4+rgb_len,stored-4u-rgb_len,tw,th,1))
                return AGM_V2_ERR_BAD_HEADER;
            if (data[5]<3 &&
                ((data[(size_t)off+7]=='S' && data[(size_t)off+13]>=10) ||
                 (data[(size_t)off+4+rgb_len+3]=='S' && data[(size_t)off+4+rgb_len+9]>=10)))
                return AGM_V2_ERR_UNSUPPORTED;
            size_t npix=(size_t)tw*th;
            uint8_t *rgb=(uint8_t*)malloc(npix*3u), *alpha=(uint8_t*)malloc(npix);
            if (!rgb || !alpha) { free(rgb); free(alpha); return AGM_V2_ERR_OOM; }
            int dr=agm_decode_lossless_threads(data+(size_t)off+4,rgb_len,rgb,threads);
            int da=agm_decode_lossless_threads(data+(size_t)off+4+rgb_len,stored-4u-rgb_len,alpha,threads);
            if (dr!=0 || da!=0) { free(rgb); free(alpha); return AGM_V2_ERR_CODEC; }
            for (uint32_t y=0; y<th; ++y) {
                uint8_t *dst=pixels+((size_t)(y0+y)*h->width+x0)*4u;
                for (uint32_t x=0; x<tw; ++x) {
                    size_t i=(size_t)y*tw+x;
                    memcpy(dst+(size_t)x*4u,rgb+i*3u,3); dst[(size_t)x*4u+3]=alpha[i];
                }
            }
            free(rgb); free(alpha);
        } else {
            if (!agml_header_matches(data+(size_t)off,stored,tw,th,h->channels)) return AGM_V2_ERR_BAD_HEADER;
            if (data[5]<3 && data[(size_t)off+3]=='S' && data[(size_t)off+9]>=10)
                return AGM_V2_ERR_UNSUPPORTED;
            if (x0==0 && y0==0 && tw==h->width && th==h->height) {
                if (agm_decode_lossless_threads(data+(size_t)off,stored,pixels,threads)!=0)
                    return AGM_V2_ERR_CODEC;
            } else {
                uint8_t *tile=(uint8_t*)malloc(raw_len);
                if (!tile) return AGM_V2_ERR_OOM;
                if (agm_decode_lossless_threads(data+(size_t)off,stored,tile,threads)!=0) { free(tile); return AGM_V2_ERR_CODEC; }
                size_t row_bytes=(size_t)tw*h->channels;
                for (uint32_t y=0; y<th; ++y)
                    memcpy(pixels+((size_t)(y0+y)*h->width+x0)*h->channels,
                           tile+(size_t)y*row_bytes,row_bytes);
                free(tile);
            }
        }
        if (h->tile_count==1) return AGM_V2_OK;
        uint32_t actual=tile_pixel_crc(pixels,h->width,x0,y0,tw,th,h->channels);
        return actual==expected_crc ? AGM_V2_OK : AGM_V2_ERR_CHECKSUM;
    }
    uint8_t *resid=(uint8_t*)malloc(raw_len), *trans=(uint8_t*)malloc(raw_len);
    if (!resid || !trans) { free(resid); free(trans); return AGM_V2_ERR_OOM; }
    if (codec==V2_DIR_RAW) memcpy(resid,data+(size_t)off,raw_len);
    else {
        uLongf out_len=raw_len;
        int zr=uncompress(resid,&out_len,data+(size_t)off,stored);
        if (zr!=Z_OK || out_len!=raw_len) { free(resid); free(trans); return AGM_V2_ERR_TRUNCATED; }
    }
    for (uint32_t y=0; y<th; ++y) for (uint32_t x=0; x<tw; ++x) {
        size_t base=((size_t)y*tw+x)*h->channels;
        for (uint8_t c=0; c<h->channels; ++c) {
            uint8_t a=x?trans[base-h->channels+c]:0;
            uint8_t b=y?trans[base-(size_t)tw*h->channels+c]:0;
            uint8_t ul=(x&&y)?trans[base-(size_t)tw*h->channels-h->channels+c]:0;
            trans[base+c]=(uint8_t)(resid[base+c]+(uint8_t)paeth(a,b,ul));
        }
    }
    for (uint32_t y=0; y<th; ++y) {
        uint8_t *dst=pixels+((size_t)(y0+y)*h->width+x0)*h->channels;
        for (uint32_t x=0; x<tw; ++x) {
            uint8_t px[4]; memcpy(px,trans+((size_t)y*tw+x)*h->channels,h->channels);
            inverse_rgb(px,h->channels);
            memcpy(dst+(size_t)x*h->channels,px,h->channels);
        }
    }
    free(resid); free(trans);
    if (h->tile_count==1) return AGM_V2_OK;
    uint32_t actual=tile_pixel_crc(pixels,h->width,x0,y0,tw,th,h->channels);
    return actual==expected_crc ? AGM_V2_OK : AGM_V2_ERR_CHECKSUM;
}
#ifdef _OPENMP
static int container_has_prior10(const uint8_t *data,const parsed_header_t *h) {
    if (data[5]<3 || h->tile_count<2) return 0;
    for (uint32_t id=0;id<h->tile_count;id++) {
        const uint8_t *e=data+AGM_V2_HEADER_BYTES+(size_t)id*AGM_V2_DIRECTORY_ENTRY_BYTES;
        if (e[20]!=V2_DIR_AGML) continue;
        uint64_t off=read_be64(e); uint32_t stored=read_be32(e+8);
        if (h->channels==3 && stored>=14u) {
            const uint8_t *p=data+(size_t)off;
            if (p[0]=='A' && p[1]=='G' && p[2]=='M' && p[3]=='S' && p[9]==10) return 1;
        } else if (h->channels==4 && stored>=34u) {
            const uint8_t *p=data+(size_t)off; uint32_t rgb_len=read_be32(p);
            if (rgb_len>=30u && rgb_len<=stored-4u &&
                p[4]=='A' && p[5]=='G' && p[6]=='M' && p[7]=='S' && p[13]==10) return 1;
        }
    }
    return 0;
}
#endif
agm_v2_status_t agm_v2_decode(const uint8_t *data,size_t len,uint8_t *pixels,
                              size_t pixel_capacity,int threads) {
    parsed_header_t h; agm_v2_status_t s=parse_header(data,len,&h); if (s!=AGM_V2_OK) return s;
    size_t image_bytes;
    if (!valid_dims(h.width,h.height,h.channels,&image_bytes)) return AGM_V2_ERR_TOO_LARGE;
    if (!pixels || pixel_capacity<image_bytes) return AGM_V2_ERR_BUFFER_TOO_SMALL;
    agm_v2_status_t *statuses=(agm_v2_status_t*)calloc(h.tile_count,sizeof(*statuses));
    if (!statuses) return AGM_V2_ERR_OOM;
#ifdef _OPENMP
    if (h.tile_count>1) {
        int nt=threads>0?threads:omp_get_max_threads(); if (nt<1) nt=1;
        int inner_threads=threads, saved_levels=omp_get_max_active_levels();
        int hybrid=container_has_prior10(data,&h);
        if (hybrid) {
            ex_tile_thread_plan(h.tile_count,threads,&nt,&inner_threads);
            omp_set_max_active_levels(2);
        }
#pragma omp parallel for schedule(static) num_threads(nt)
        for (uint32_t id=0; id<h.tile_count; ++id)
            statuses[id]=decode_tile(data,&h,id,pixels,hybrid?inner_threads:threads);
        if (hybrid) omp_set_max_active_levels(saved_levels);
    } else {
        statuses[0]=decode_tile(data,&h,0,pixels,threads);
    }
#else
    (void)threads;
    for (uint32_t id=0; id<h.tile_count; ++id) statuses[id]=decode_tile(data,&h,id,pixels,threads);
#endif
    s=AGM_V2_OK;
    for (uint32_t id=0; id<h.tile_count; ++id) if (statuses[id]!=AGM_V2_OK) { s=statuses[id]; break; }
    free(statuses);
    if (s!=AGM_V2_OK) return s;
    return crc32c(pixels,image_bytes)==h.image_crc ? AGM_V2_OK : AGM_V2_ERR_CHECKSUM;
}
const char *agm_v2_status_string(agm_v2_status_t s) {
    switch (s) {
        case AGM_V2_OK: return "success";
        case AGM_V2_ERR_INVALID_ARG: return "invalid argument";
        case AGM_V2_ERR_BAD_MAGIC: return "bad AGM v2 magic";
        case AGM_V2_ERR_UNSUPPORTED: return "unsupported AGM v2 version or feature";
        case AGM_V2_ERR_BAD_HEADER: return "corrupt AGM v2 header or directory";
        case AGM_V2_ERR_TOO_LARGE: return "image or tile exceeds configured limits";
        case AGM_V2_ERR_BUFFER_TOO_SMALL: return "output buffer too small";
        case AGM_V2_ERR_TRUNCATED: return "truncated or invalid tile payload";
        case AGM_V2_ERR_CHECKSUM: return "checksum mismatch";
        case AGM_V2_ERR_OOM: return "out of memory";
        case AGM_V2_ERR_CODEC: return "compression backend error";
        default: return "unknown AGM v2 error";
    }
}
