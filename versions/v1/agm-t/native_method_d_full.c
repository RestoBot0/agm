/* C99 Method-D PPM range coder. Wire arithmetic matches native_ppm_codec.py. */
#include <stdint.h>
#include <stddef.h>
#include <stdlib.h>
#include <string.h>

#define MASK32 UINT32_C(0xffffffff)
#define HALF UINT32_C(0x80000000)
#define QUARTER UINT32_C(0x40000000)
#define THREEQ UINT32_C(0xc0000000)
#define MAX_TOTAL (UINT32_C(1) << 20)

typedef struct {
    uint32_t counts[256];
    uint8_t symbols[256];
    uint16_t n;
    uint32_t total;
} Model;

typedef struct { uint64_t key; uint32_t index; uint8_t used; } MapEntry;
typedef struct {
    uint32_t limit, n, hcap;
    Model *models;
    MapEntry *map;
} ModelTable;
typedef struct { int max_order; uint32_t rescale; ModelTable tables[8]; Model base; } Models;
typedef struct { uint8_t *data; size_t cap, bytes; unsigned used; uint8_t acc; uint64_t bit_count; } BitWriter;
typedef struct { const uint8_t *data; uint64_t limit, pos; } BitReader;

static uint64_t mix64(uint64_t x) {
    x ^= x >> 30; x *= UINT64_C(0xbf58476d1ce4e5b9);
    x ^= x >> 27; x *= UINT64_C(0x94d049bb133111eb);
    return x ^ (x >> 31);
}
static uint32_t next_pow2(uint32_t x) {
    uint32_t v = 1; while (v < x && v < UINT32_C(0x80000000)) v <<= 1; return v;
}
static void models_free(Models *ms);
static int models_init(Models *ms, int max_order, uint32_t rescale, const uint32_t *limits) {
    int o;
    if (!ms) return -1;
    memset(ms, 0, sizeof(*ms));
    if (!limits || max_order < 1 || max_order > 8 || rescale < 512 || rescale > 32768) return -1;
    ms->max_order = max_order; ms->rescale = rescale;
    for (o = 1; o <= max_order; ++o) {
        ModelTable *t = &ms->tables[o - 1];
        t->limit = limits[o];
        if (!t->limit) continue;
        if (t->limit > 1000000U) { models_free(ms); return -2; }
        t->hcap = next_pow2(t->limit * 2U + 1U);
        t->models = (Model *)calloc(t->limit, sizeof(Model));
        t->map = (MapEntry *)calloc(t->hcap, sizeof(MapEntry));
        if (!t->models || !t->map) { models_free(ms); return -3; }
    }
    return 0;
}
static void models_free(Models *ms) {
    int o; for (o=0;o<8;++o) { free(ms->tables[o].models); free(ms->tables[o].map); }
}
static uint64_t ctx_key(uint64_t history, int order) {
    if (order >= 8) return history;
    return history & ((UINT64_C(1) << (order * 8)) - 1);
}
static Model *table_get(ModelTable *t, uint64_t key, int create) {
    uint32_t mask, pos, probes;
    if (!t->limit || !t->hcap) return NULL;
    mask=t->hcap-1U; pos=(uint32_t)mix64(key)&mask;
    for (probes=0;probes<t->hcap;++probes) {
        MapEntry *e=&t->map[pos];
        if (!e->used) {
            if (!create || t->n>=t->limit) return NULL;
            e->used=1; e->key=key; e->index=t->n++;
            return &t->models[e->index];
        }
        if (e->key==key) return &t->models[e->index];
        pos=(pos+1U)&mask;
    }
    return NULL;
}
static void model_add(Model *m, uint8_t s, uint32_t rescale, int mtf) {
    uint32_t old=m->counts[s];
    if (!old) {
        uint16_t i=m->n;
        if (mtf) m->symbols[m->n++]=s;
        else {
            while (i && m->symbols[i-1]>s) { m->symbols[i]=m->symbols[i-1]; --i; }
            m->symbols[i]=s; ++m->n;
        }
        m->counts[s]=1;
    } else {
        m->counts[s]=old+1;
        if (mtf) {
            uint16_t i; for(i=0;i<m->n && m->symbols[i]!=s;++i) {}
            if(i>0 && i<m->n) { uint8_t t=m->symbols[i-1]; m->symbols[i-1]=m->symbols[i]; m->symbols[i]=t; }
        }
    }
    ++m->total;
    if (m->total>=rescale) {
        uint32_t sum=0; uint16_t i;
        for(i=0;i<m->n;++i) { uint8_t x=m->symbols[i]; uint32_t v=(m->counts[x]+1U)>>1; if(!v)v=1; m->counts[x]=v; sum+=v; }
        m->total=sum;
    }
}
static int bw_reserve(BitWriter *w, size_t add) {
    size_t need=w->bytes+add, nc; uint8_t *p;
    if(need<=w->cap)return 0;
    nc=w->cap?w->cap:256; while(nc<need) { if(nc>SIZE_MAX/2)return -1; nc*=2; }
    p=(uint8_t *)realloc(w->data,nc); if(!p)return -1; w->data=p;w->cap=nc;return 0;
}
static int bw_emit(BitWriter *w, unsigned bit) {
    w->acc=(uint8_t)((w->acc<<1)|(bit&1U)); ++w->used; ++w->bit_count;
    if(w->used==8) { if(bw_reserve(w,1))return -1; w->data[w->bytes++]=w->acc;w->acc=0;w->used=0; }
    return 0;
}
static int bw_follow(BitWriter *w,unsigned bit,uint64_t *pending) {
    uint64_t n=*pending; if(bw_emit(w,bit))return -1;
    while(n--) if(bw_emit(w,1U-(bit&1U)))return -1;
    *pending=0; return 0;
}
static int range_encode(uint32_t *low,uint32_t *high,uint64_t *pending,BitWriter *w,uint32_t cum,uint32_t freq,uint32_t total) {
    uint64_t span=(uint64_t)*high-*low+1U, lo, hi;
    if(!freq || !total || total>MAX_TOTAL)return -1;
    hi=(uint64_t)*low + span*((uint64_t)cum+freq)/total - 1U;
    lo=(uint64_t)*low + span*cum/total;
    *low=(uint32_t)lo; *high=(uint32_t)hi;
    for(;;) {
        if(*high<HALF) { if(bw_follow(w,0,pending))return -1; }
        else if(*low>=HALF) { if(bw_follow(w,1,pending))return -1; *low-=HALF;*high-=HALF; }
        else if(*low>=QUARTER && *high<THREEQ) { ++*pending;*low-=QUARTER;*high-=QUARTER; }
        else break;
        *low=(*low<<1)&MASK32; *high=((*high<<1)|1U)&MASK32;
    }
    return 0;
}
static uint32_t active_count(const Model *m,const uint16_t *ex,uint16_t ep,uint64_t *sum) {
    uint32_t i,n=0;*sum=0;
    for(i=0;i<m->n;++i) { uint8_t s=m->symbols[i]; if(ex[s]!=ep) { ++n;*sum+=m->counts[s]; } }
    return n;
}
static void update_models(Models *ms,uint64_t history,uint8_t s,int min_order,int mtf) {
    int o;
    for(o=ms->max_order;o>=((min_order>0)?min_order:1);--o) {
        Model *m=table_get(&ms->tables[o-1],ctx_key(history,o),1);
        if(m)model_add(m,s,ms->rescale,mtf);
    }
    if(min_order==0)model_add(&ms->base,s,ms->rescale,mtf);
}
static int bit_read(BitReader *r) {
    if(r->pos>=r->limit) { ++r->pos; return 0; }
    { uint8_t b=r->data[r->pos>>3]; unsigned bit=(b>>(7U-(unsigned)(r->pos&7U)))&1U; ++r->pos; return (int)bit; }
}
static uint32_t range_target(uint32_t low,uint32_t high,uint32_t code,uint32_t total) {
    uint64_t span=(uint64_t)high-low+1U;
    return (uint32_t)((((uint64_t)code-low+1U)*total-1U)/span);
}
static int range_advance(uint32_t *low,uint32_t *high,uint32_t *code,uint32_t cum,uint32_t freq,uint32_t total,BitReader *r) {
    uint64_t span=(uint64_t)*high-*low+1U, lo,hi;
    if(!freq || !total || total>MAX_TOTAL)return -1;
    hi=(uint64_t)*low+span*((uint64_t)cum+freq)/total-1U;
    lo=(uint64_t)*low+span*cum/total;
    *low=(uint32_t)lo;*high=(uint32_t)hi;
    for(;;) {
        if(*high<HALF){}
        else if(*low>=HALF){*low-=HALF;*high-=HALF;*code-=HALF;}
        else if(*low>=QUARTER && *high<THREEQ){*low-=QUARTER;*high-=QUARTER;*code-=QUARTER;}
        else break;
        *low=(*low<<1)&MASK32;*high=((*high<<1)|1U)&MASK32;*code=((*code<<1)|(uint32_t)bit_read(r))&MASK32;
    }
    return 0;
}

int agmt_md_encode(const uint8_t *src,size_t n,int order,uint32_t rescale,const uint32_t *limits,int mtf,uint8_t **out,size_t *out_n,uint64_t *bits) {
    Models ms; BitWriter w={0}; uint64_t history=0,pending=0; uint32_t low=0,high=MASK32; uint16_t excluded[256]={0},epoch=0; size_t pos; int rc;
    if(!out||!out_n||!bits)return -11;
    *out=NULL;*out_n=0;*bits=0;
    if((!src&&n)||!limits)return -11;
    rc=models_init(&ms,order,rescale,limits);if(rc)return rc;
    for(pos=0;pos<n;++pos) {
        uint8_t s=src[pos]; int matched=-1,o,found=0; uint64_t sum; uint32_t num,total,cum;
        if(++epoch==0){memset(excluded,0,sizeof(excluded));epoch=1;}
        for(o=order;o>=0;--o) {
            Model *m=(o?table_get(&ms.tables[o-1],ctx_key(history,o),0):&ms.base);
            if(!m)continue;
            num=active_count(m,excluded,epoch,&sum);if(!num)continue;
            if(num==1) {
                uint8_t only=0;uint32_t i,c;
                for(i=0;i<m->n;++i)if(excluded[m->symbols[i]]!=epoch){only=m->symbols[i];break;}
                c=m->counts[only];total=c+1U;
                if(s==only){if(range_encode(&low,&high,&pending,&w,0,c,total))goto fail;matched=o;found=1;break;}
                if(range_encode(&low,&high,&pending,&w,c,1,total))goto fail;
                excluded[only]=epoch;continue;
            }
            total=(uint32_t)(2U*sum);cum=0;
            for(uint32_t i=0;i<m->n;++i){uint8_t x=m->symbols[i];if(excluded[x]==epoch)continue;
                uint32_t f=2U*m->counts[x]-1U;
                if(x==s){if(range_encode(&low,&high,&pending,&w,cum,f,total))goto fail;matched=o;found=1;break;}cum+=f;
            }
            if(found)break;
            if(range_encode(&low,&high,&pending,&w,total-num,num,total))goto fail;
            for(uint32_t i=0;i<m->n;++i){uint8_t x=m->symbols[i];if(excluded[x]!=epoch)excluded[x]=epoch;}
        }
        if(!found){uint32_t remaining=0,index=0;for(unsigned x=0;x<256;++x)if(excluded[x]!=epoch){if(x==s)index=remaining;++remaining;}
            if(!remaining)goto fail;
            if(remaining>1 && range_encode(&low,&high,&pending,&w,index,1,remaining))goto fail;
        }
        update_models(&ms,history,s,(matched<0)?0:((matched<0)?0:matched),mtf);
        history=(history<<8)|s;
    }
    ++pending;if(bw_follow(&w,(low<QUARTER)?0:1,&pending))goto fail;
    if(w.used){if(bw_reserve(&w,1))goto fail;w.data[w.bytes++]=(uint8_t)(w.acc<<(8U-w.used));}
    *out=w.data;*out_n=w.bytes;*bits=w.bit_count;models_free(&ms);return 0;
fail:
    free(w.data);models_free(&ms);return -10;
}

int agmt_md_decode(uint64_t bit_count,const uint8_t *packed,size_t packed_n,size_t expected,int order,uint32_t rescale,const uint32_t *limits,int mtf,uint8_t **out) {
    Models ms; BitReader r={packed,bit_count,0}; uint8_t *dst; uint64_t history=0; uint16_t excluded[256]={0},epoch=0; uint32_t low=0,high=MASK32,code=0; size_t p; int rc;
    if(!out)return -11;
    *out=NULL;
    if((!packed&&packed_n)||bit_count<1 || bit_count>(uint64_t)packed_n*8U || (bit_count+7U)/8U!=packed_n)return -11;
    rc=models_init(&ms,order,rescale,limits);if(rc)return rc;
    dst=(uint8_t *)malloc(expected?expected:1);if(!dst){models_free(&ms);return -3;}
    for(unsigned i=0;i<32;++i)code=((code<<1)|(uint32_t)bit_read(&r))&MASK32;
    for(p=0;p<expected;++p){int matched=-1,found=0,o;uint8_t s=0;uint64_t sum;uint32_t num,total,target,cum;
        if(++epoch==0){memset(excluded,0,sizeof(excluded));epoch=1;}
        for(o=order;o>=0;--o){Model *m=(o?table_get(&ms.tables[o-1],ctx_key(history,o),0):&ms.base);if(!m)continue;
            num=active_count(m,excluded,epoch,&sum);if(!num)continue;
            if(num==1){uint8_t only=0;uint32_t i,c;for(i=0;i<m->n;++i)if(excluded[m->symbols[i]]!=epoch){only=m->symbols[i];break;}
                c=m->counts[only];total=c+1U;target=range_target(low,high,code,total);
                if(target<c){if(range_advance(&low,&high,&code,0,c,total,&r))goto dfail;s=only;matched=o;found=1;break;}
                if(target!=c)goto dfail;
                if(range_advance(&low,&high,&code,c,1,total,&r))goto dfail;
                excluded[only]=epoch;continue;
            }
            total=(uint32_t)(2U*sum);target=range_target(low,high,code,total);cum=0;
            if(target>=total-num){if(range_advance(&low,&high,&code,total-num,num,total,&r))goto dfail;
                for(uint32_t i=0;i<m->n;++i){uint8_t x=m->symbols[i];if(excluded[x]!=epoch)excluded[x]=epoch;}continue;}
            for(uint32_t i=0;i<m->n;++i){uint8_t x=m->symbols[i];if(excluded[x]==epoch)continue;uint32_t f=2U*m->counts[x]-1U;
                if(target<cum+f){if(range_advance(&low,&high,&code,cum,f,total,&r))goto dfail;s=x;matched=o;found=1;break;}cum+=f;}
            if(!found)goto dfail;
            break;
        }
        if(!found){uint32_t remaining=0;for(unsigned x=0;x<256;++x)if(excluded[x]!=epoch)++remaining;if(!remaining)goto dfail;
            if(remaining==1){for(unsigned x=0;x<256;++x)if(excluded[x]!=epoch){s=(uint8_t)x;break;}}
            else {target=range_target(low,high,code,remaining);if(target>=remaining)goto dfail;
                if(range_advance(&low,&high,&code,target,1,remaining,&r))goto dfail;
                {uint32_t i=0;for(unsigned x=0;x<256;++x)if(excluded[x]!=epoch){if(i++==target){s=(uint8_t)x;break;}}}}
        }
        dst[p]=s;update_models(&ms,history,s,(matched<0)?0:matched,mtf);history=(history<<8)|s;
    }
    if(r.pos>bit_count+32U)goto dfail;
    *out=dst;models_free(&ms);return 0;
dfail:
    free(dst);models_free(&ms);return -12;
}
void agmt_md_free(void *p){free(p);}


/* appended from transcript, verbatim */
/* Exact cyclic-shift BWT by stable radix-doubling, matching agm_t._bwt_transform. */ int agmt_bwt_transform(const uint8_t *src, size_t n, uint8_t **out, uint32_t *primary)
{ uint32_t *order = NULL, *classes = NULL, *shifted = NULL, *new_classes = NULL; uint32_t *counts = NULL; uint8_t *last = NULL; size_t i; uint32_t class_count = 0; uint32_t shift; uint32_t alpha[256] =
{0}, starts[256]; if (!src || !out || !primary || n == 0 || n > UINT32_MAX) return -20; *out = NULL; order = (uint32_t *)malloc(n * sizeof(uint32_t)); classes = (uint32_t *)malloc(n * sizeof(uint32_t)); shifted = (uint32_t *)malloc(n * sizeof(uint32_t)); new_classes = (uint32_t *)malloc(n * sizeof(uint32_t)); counts = (uint32_t *)malloc(n * sizeof(uint32_t)); last = (uint8_t *)malloc(n); if (!order || !classes || !shifted || !new_classes || !counts || !last) goto fail; for (i = 0; i < n; ++i) ++alpha[src[i]]; starts[0] = 0; for (i = 1; i < 256; ++i) starts[i] = starts[i - 1] + alpha[i - 1]; for (i = 0; i < n; ++i) order[starts[src[i]]++] = (uint32_t)i; classes[order[0]] = 0; class_count = 1; for (i = 1; i < n; ++i)
{ if (src[order[i]] != src[order[i - 1]]) ++class_count; classes[order[i]] = class_count - 1; }
for (shift = 1; shift < n; shift <<= 1)
{ uint32_t sum = 0; for (i = 0; i < n; ++i)
{ uint32_t p = order[i]; shifted[i] = p >= shift ? p - shift : p + (uint32_t)n - shift; }
memset(counts, 0, (size_t)class_count * sizeof(uint32_t)); for (i = 0; i < n; ++i) ++counts[classes[shifted[i]]]; for (i = 0; i < class_count; ++i)
{ uint32_t c = counts[i]; counts[i] = sum; sum += c; }
for (i = 0; i < n; ++i)
{ uint32_t p = shifted[i], c = classes[p]; order[counts[c]++] = p; }
new_classes[order[0]] = 0;
{ uint32_t new_count = 1; for (i = 1; i < n; ++i)
{ uint32_t cur = order[i], prev = order[i - 1]; uint32_t cur_next = cur + shift, prev_next = prev + shift; if (cur_next >= n) cur_next -= (uint32_t)n; if (prev_next >= n) prev_next -= (uint32_t)n; if (classes[cur] != classes[prev] || classes[cur_next] != classes[prev_next]) ++new_count; new_classes[cur] = new_count - 1; }
{ uint32_t *tmp = classes; classes = new_classes; new_classes = tmp; }
class_count = new_count; }
if (class_count >= (uint32_t)n) break;  /* every rotation distinct: order is final */
if (shift > UINT32_MAX / 2) break; }
for (i = 0; i < n; ++i)
{ uint32_t p = order[i]; last[i] = src[p ? p - 1 : n - 1]; if (p == 0) *primary = (uint32_t)i; }
*out = last; last = NULL; free(order); free(classes); free(shifted); free(new_classes); free(counts); return 0; fail: free(order); free(classes); free(shifted); free(new_classes); free(counts); free(last); return -21; }
