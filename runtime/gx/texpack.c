/* TEXTURE PACKS IN DOLPHIN'S FORMAT (HD textures and text).
 *
 * Dolphin names every texture a game loads
 *
 *     tex1_<w>x<h>[_m]_<XXH64 of the level-0 data>[_<XXH64 of the palette
 *     range the indices use>]_<GX format>[.png | .dds]
 *
 * and a pack is a folder of such files, usually much larger than the
 * originals. The same rule as gminustwo/mgs-snakes (MIT; tex_dump.cpp name())
 * and Dolphin's TextureInfo::CalculateTextureName, so their packs work here:
 * put the pack's GGSEA4 folder in "textures" next to the discs (PS5:
 * /app0/twin-snakes/textures/GGSEA4), or point MGS_TEXTURES_DIR at it.
 *
 * Names are indexed once at start. A texture's name is worked out when it is
 * decoded (a few times a frame, not per draw), and a file that matches is
 * loaded on a worker thread - PNG through stb_image, DDS (BC1/2/3/4/5/7 or
 * plain RGBA) through bcdec - while the original stays on screen. Loaded
 * textures are kept to a budget (MGS_TEXPACK_MB, default 1536) and the
 * least recently used go first; MGS_TEXPACK_MAX caps the size (default
 * 2048 a side, larger ones are halved on load). MGS_TEXPACK=0 turns packs
 * off. Only the GPU renderer uses them. */
#define _GNU_SOURCE
#include "texpack.h"

#include <dirent.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>

#define XXH_INLINE_ALL
#include "../third_party/xxhash.h"

#define STB_IMAGE_IMPLEMENTATION
#define STBI_ONLY_PNG
#define STBI_NO_STDIO
#define STBI_NO_THREAD_LOCALS
#include "../third_party/stb_image.h"

#define BCDEC_IMPLEMENTATION
#include "../third_party/bcdec.h"

typedef struct Entry {
    char*     name;          /* basename, lower case, no extension */
    char*     path;
    uint64_t  key;           /* the GPU cache's key for it */
    volatile int state;      /* 0 not loaded, 1 queued, 2 ready, 3 failed */
    uint32_t* texels;        /* ARGB8888 */
    unsigned  w, h;
    unsigned  used;          /* frame last bound */
} Entry;

static Entry*    s_e;
static unsigned  s_n, s_cap;
static uint32_t* s_slot;     /* open addressing: entry index + 1 */
static unsigned  s_slots;
static int       s_ready = -1;
static uint64_t  s_bytes, s_budget;
static unsigned  s_max_side;
static unsigned  s_frame;
static unsigned  s_done;     /* loads finished: the renderer rebinds */
static unsigned  s_found, s_loaded, s_failed, s_evicted;

static pthread_mutex_t s_qlock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t  s_qcond = PTHREAD_COND_INITIALIZER;
static uint32_t* s_q;
static unsigned  s_qh, s_qt, s_qcap;

static uint64_t fnv(const char* s)
{
    uint64_t h = 1469598103934665603ull;
    while (*s) { h ^= (uint8_t)*s++; h *= 1099511628211ull; }
    return h;
}

static int lookup(const char* name)
{
    unsigned i;
    if (!s_slots) return -1;
    i = (unsigned)fnv(name) & (s_slots - 1u);
    while (s_slot[i]) {
        if (!strcmp(s_e[s_slot[i] - 1u].name, name)) return (int)(s_slot[i] - 1u);
        i = (i + 1u) & (s_slots - 1u);
    }
    return -1;
}

static void add(const char* dir, const char* file)
{
    char name[256];
    const char* dot = strrchr(file, '.');
    size_t n;
    int dds, old;
    unsigned k;
    if (!dot || strncmp(file, "tex1_", 5)) return;
    dds = !strcasecmp(dot, ".dds");
    if (!dds && strcasecmp(dot, ".png")) return;
    n = (size_t)(dot - file);
    if (n >= sizeof name) return;
    for (k = 0; k < n; ++k) name[k] = (char)((file[k] >= 'A' && file[k] <= 'Z') ? file[k] + 32 : file[k]);
    name[n] = 0;
    if (strstr(name, "_mip")) return;            /* extra mip levels: not used */
    old = lookup(name);
    if (old >= 0) {                              /* one name twice: DDS wins */
        if (dds) {
            free(s_e[old].path);
            s_e[old].path = (char*)malloc(strlen(dir) + strlen(file) + 2u);
            sprintf(s_e[old].path, "%s/%s", dir, file);
        }
        return;
    }
    if (s_n == s_cap) {
        unsigned c = s_cap ? s_cap * 2u : 4096u;
        Entry* ne = (Entry*)realloc(s_e, c * sizeof *ne);
        if (!ne) return;
        s_e = ne; s_cap = c;
    }
    if ((s_n + 1u) * 2u > s_slots) {             /* rehash */
        unsigned ns = s_slots ? s_slots * 2u : 8192u, j;
        uint32_t* nt = (uint32_t*)calloc(ns, sizeof *nt);
        if (!nt) return;
        free(s_slot);
        s_slot = nt; s_slots = ns;
        for (j = 0; j < s_n; ++j) {
            unsigned i = (unsigned)fnv(s_e[j].name) & (s_slots - 1u);
            while (s_slot[i]) i = (i + 1u) & (s_slots - 1u);
            s_slot[i] = j + 1u;
        }
    }
    memset(&s_e[s_n], 0, sizeof s_e[s_n]);
    s_e[s_n].name = strdup(name);
    s_e[s_n].path = (char*)malloc(strlen(dir) + strlen(file) + 2u);
    sprintf(s_e[s_n].path, "%s/%s", dir, file);
    s_e[s_n].key = fnv(name) | 0x8000000000000000ull;
    {
        unsigned i = (unsigned)fnv(name) & (s_slots - 1u);
        while (s_slot[i]) i = (i + 1u) & (s_slots - 1u);
        s_slot[i] = s_n + 1u;
    }
    ++s_n;
}

static void scan(const char* dir, int depth)
{
    DIR* d;
    struct dirent* de;
    if (depth > 8) return;
    d = opendir(dir);
    if (!d) return;
    while ((de = readdir(d)) != NULL) {
        char sub[1024];
        struct stat st;
        if (de->d_name[0] == '.') continue;
        snprintf(sub, sizeof sub, "%s/%s", dir, de->d_name);
        if (stat(sub, &st) != 0) continue;
        if (S_ISDIR(st.st_mode)) scan(sub, depth + 1);
        else add(dir, de->d_name);
    }
    closedir(d);
}

/* ---- loading ------------------------------------------------------------ */

static uint8_t* read_file(const char* path, size_t* n)
{
    FILE* f = fopen(path, "rb");
    uint8_t* b;
    long sz;
    if (!f) return NULL;
    fseek(f, 0, SEEK_END);
    sz = ftell(f);
    fseek(f, 0, SEEK_SET);
    if (sz <= 0) { fclose(f); return NULL; }
    b = (uint8_t*)malloc((size_t)sz);
    if (b && fread(b, 1, (size_t)sz, f) != (size_t)sz) { free(b); b = NULL; }
    fclose(f);
    *n = (size_t)sz;
    return b;
}

static uint32_t rd32(const uint8_t* p) { return p[0] | (p[1] << 8) | (p[2] << 16) | ((uint32_t)p[3] << 24); }

/* Level 0 of a DDS as RGBA bytes (malloc'd), or NULL. */
static uint8_t* load_dds(const uint8_t* b, size_t n, unsigned* w, unsigned* h)
{
    uint32_t flags4cc, fourcc, bpp, rmask, gmask, bmask, amask;
    const uint8_t* data;
    size_t left;
    int kind = 0;        /* 1 BC1, 2 BC2, 3 BC3, 4 BC4, 5 BC5, 7 BC7, 9 RGBA */
    uint8_t* out;
    unsigned x, y;
    if (n < 128u || memcmp(b, "DDS ", 4)) return NULL;
    *h = rd32(b + 12); *w = rd32(b + 16);
    flags4cc = rd32(b + 80); fourcc = rd32(b + 84); bpp = rd32(b + 88);
    rmask = rd32(b + 92); gmask = rd32(b + 96); bmask = rd32(b + 100); amask = rd32(b + 104);
    data = b + 128;
    if (flags4cc & 4u) {
        if (fourcc == 0x31545844u) kind = 1;           /* DXT1 */
        else if (fourcc == 0x33545844u) kind = 2;      /* DXT3 */
        else if (fourcc == 0x35545844u) kind = 3;      /* DXT5 */
        else if (fourcc == 0x31495441u || fourcc == 0x55344342u) kind = 4;  /* ATI1, BC4U */
        else if (fourcc == 0x32495441u || fourcc == 0x55354342u) kind = 5;  /* ATI2, BC5U */
        else if (fourcc == 0x30315844u) {              /* DX10 */
            uint32_t dxgi;
            if (n < 148u) return NULL;
            dxgi = rd32(b + 128);
            data = b + 148;
            if (dxgi == 71u || dxgi == 72u) kind = 1;
            else if (dxgi == 74u || dxgi == 75u) kind = 2;
            else if (dxgi == 77u || dxgi == 78u) kind = 3;
            else if (dxgi == 80u) kind = 4;
            else if (dxgi == 83u) kind = 5;
            else if (dxgi == 98u || dxgi == 99u) kind = 7;
            else if (dxgi == 28u || dxgi == 29u) { kind = 9; rmask = 0xFFu; gmask = 0xFF00u; bmask = 0xFF0000u; amask = 0xFF000000u; bpp = 32u; }
            else if (dxgi == 87u || dxgi == 91u) { kind = 9; rmask = 0xFF0000u; gmask = 0xFF00u; bmask = 0xFFu; amask = 0xFF000000u; bpp = 32u; }
        }
    } else if (bpp == 32u) kind = 9;
    if (!kind || !*w || !*h || *w > 16384u || *h > 16384u) return NULL;
    left = n - (size_t)(data - b);
    out = (uint8_t*)malloc((size_t)*w * *h * 4u);
    if (!out) return NULL;
    if (kind == 9) {
        int rs = __builtin_ctz(rmask ? rmask : 1u), gs = __builtin_ctz(gmask ? gmask : 1u);
        int bs = __builtin_ctz(bmask ? bmask : 1u), as = __builtin_ctz(amask ? amask : 1u);
        if (left < (size_t)*w * *h * 4u) { free(out); return NULL; }
        for (y = 0; y < *h; ++y)
            for (x = 0; x < *w; ++x) {
                uint32_t v = rd32(data + ((size_t)y * *w + x) * 4u);
                uint8_t* o = out + ((size_t)y * *w + x) * 4u;
                o[0] = (uint8_t)((v & rmask) >> rs); o[1] = (uint8_t)((v & gmask) >> gs);
                o[2] = (uint8_t)((v & bmask) >> bs); o[3] = amask ? (uint8_t)((v & amask) >> as) : 255u;
            }
        return out;
    }
    {
        unsigned bw = (*w + 3u) / 4u, bh = (*h + 3u) / 4u;
        size_t bsz = (kind == 1 || kind == 4) ? 8u : 16u;
        uint8_t blk[16 * 4];
        if (left < (size_t)bw * bh * bsz) { free(out); return NULL; }
        for (y = 0; y < bh; ++y)
            for (x = 0; x < bw; ++x) {
                const uint8_t* s = data + ((size_t)y * bw + x) * bsz;
                unsigned px, py;
                switch (kind) {
                    case 1: bcdec_bc1(s, blk, 16); break;
                    case 2: bcdec_bc2(s, blk, 16); break;
                    case 3: bcdec_bc3(s, blk, 16); break;
                    case 7: bcdec_bc7(s, blk, 16); break;
                    case 4: {
                        uint8_t r[16]; unsigned i;
                        bcdec_bc4(s, r, 4);
                        for (i = 0; i < 16u; ++i) { blk[i*4] = blk[i*4+1] = blk[i*4+2] = r[i]; blk[i*4+3] = 255u; }
                        break;
                    }
                    default: {
                        uint8_t rg[32]; unsigned i;
                        bcdec_bc5(s, rg, 8);
                        for (i = 0; i < 16u; ++i) { blk[i*4] = rg[i*2]; blk[i*4+1] = rg[i*2+1]; blk[i*4+2] = 0; blk[i*4+3] = 255u; }
                        break;
                    }
                }
                for (py = 0; py < 4u; ++py)
                    for (px = 0; px < 4u; ++px) {
                        unsigned ox = x * 4u + px, oy = y * 4u + py;
                        if (ox < *w && oy < *h)
                            memcpy(out + ((size_t)oy * *w + ox) * 4u, blk + (py * 4u + px) * 4u, 4u);
                    }
            }
    }
    return out;
}

static void load(Entry* e)
{
    size_t n = 0;
    uint8_t* file = read_file(e->path, &n);
    uint8_t* rgba = NULL;
    unsigned w = 0, h = 0, x, y, sh = 0;
    uint32_t* t;
    if (file) {
        if (n >= 4u && !memcmp(file, "DDS ", 4)) rgba = load_dds(file, n, &w, &h);
        else {
            int iw, ih, ic;
            rgba = stbi_load_from_memory(file, (int)n, &iw, &ih, &ic, 4);
            w = (unsigned)iw; h = (unsigned)ih;
        }
        free(file);
    }
    if (!rgba || !w || !h) {
        free(rgba);
        __atomic_add_fetch(&s_failed, 1u, __ATOMIC_RELAXED);
        __atomic_store_n(&e->state, 3, __ATOMIC_RELEASE);
        return;
    }
    while ((w >> sh) > s_max_side || (h >> sh) > s_max_side) ++sh;
    {
        unsigned ow = w >> sh ? w >> sh : 1u, oh = h >> sh ? h >> sh : 1u;
        unsigned f = 1u << sh;
        t = (uint32_t*)malloc((size_t)ow * oh * 4u);
        if (t) {
            for (y = 0; y < oh; ++y)
                for (x = 0; x < ow; ++x) {
                    unsigned r = 0, g = 0, b = 0, a = 0, cnt = 0, dx, dy;
                    for (dy = 0; dy < f; ++dy)
                        for (dx = 0; dx < f; ++dx) {
                            unsigned sx = x * f + dx, sy = y * f + dy;
                            const uint8_t* p;
                            if (sx >= w || sy >= h) continue;
                            p = rgba + ((size_t)sy * w + sx) * 4u;
                            r += p[0]; g += p[1]; b += p[2]; a += p[3]; ++cnt;
                        }
                    if (!cnt) cnt = 1;
                    t[(size_t)y * ow + x] = ((a / cnt) << 24) | ((r / cnt) << 16) |
                                            ((g / cnt) << 8) | (b / cnt);
                }
        }
        w = ow; h = oh;
    }
    stbi_image_free(rgba);
    if (!t) { __atomic_store_n(&e->state, 3, __ATOMIC_RELEASE); return; }
    e->texels = t; e->w = w; e->h = h;
    __atomic_add_fetch(&s_bytes, (uint64_t)w * h * 4u, __ATOMIC_RELAXED);
    __atomic_add_fetch(&s_loaded, 1u, __ATOMIC_RELAXED);
    __atomic_store_n(&e->state, 2, __ATOMIC_RELEASE);
    __atomic_add_fetch(&s_done, 1u, __ATOMIC_RELEASE);
}

static void* worker(void* u)
{
    (void)u;
    for (;;) {
        uint32_t id;
        pthread_mutex_lock(&s_qlock);
        while (s_qh == s_qt) pthread_cond_wait(&s_qcond, &s_qlock);
        id = s_q[s_qh % s_qcap];
        ++s_qh;
        pthread_mutex_unlock(&s_qlock);
        load(&s_e[id]);
    }
    return NULL;
}

static void enqueue(uint32_t id)
{
    pthread_mutex_lock(&s_qlock);
    if (s_qt - s_qh < s_qcap) {
        s_q[s_qt % s_qcap] = id;
        ++s_qt;
        __atomic_store_n(&s_e[id].state, 1, __ATOMIC_RELEASE);
        pthread_cond_signal(&s_qcond);
    }
    pthread_mutex_unlock(&s_qlock);
}

/* ---- the interface ------------------------------------------------------ */

int mgs_texpack_active(void)
{
    if (s_ready < 0) {
        const char* off = getenv("MGS_TEXPACK");
        const char* dir = getenv("MGS_TEXTURES_DIR");
        char sub[1024];
        s_ready = 0;
        if ((off && *off == '0') || !dir || !*dir) return 0;
        snprintf(sub, sizeof sub, "%s/GGSEA4", dir);
        {
            struct stat st;
            scan(stat(sub, &st) == 0 && S_ISDIR(st.st_mode) ? sub : dir, 0);
        }
        if (s_n) {
            const char* mb = getenv("MGS_TEXPACK_MB");
            const char* mx = getenv("MGS_TEXPACK_MAX");
            unsigned i, workers = 3;
            s_budget = (uint64_t)(mb && *mb ? strtoull(mb, NULL, 10) : 1536u) << 20;
            s_max_side = mx && *mx ? (unsigned)strtoul(mx, NULL, 10) : 2048u;
            if (s_max_side < 64u) s_max_side = 64u;
            s_qcap = 8192u;
            s_q = (uint32_t*)malloc(s_qcap * sizeof *s_q);
            for (i = 0; s_q && i < workers; ++i) {
                pthread_t th;
                pthread_create(&th, NULL, worker, NULL);
                pthread_detach(th);
            }
            s_ready = s_q ? 1 : 0;
        }
        fprintf(stderr, "[texpack] %u replacement textures in %s%s\n", s_n, dir,
                s_ready ? "" : " (none used)");
    }
    return s_ready;
}

static unsigned level_bytes(unsigned fmt, unsigned w, unsigned h)
{
    unsigned bw = 4, bh = 4, bpp;
    switch (fmt) {
        case 0: case 8: bw = 8; bh = 8; bpp = 4; break;     /* I4, C4 */
        case 1: case 9: bw = 8; bh = 4; bpp = 8; break;     /* I8, C8 */
        case 2: bw = 8; bh = 4; bpp = 8; break;             /* IA4 */
        case 3: case 4: case 5: case 10: bpp = 16; break;   /* IA8 RGB565 RGB5A3 C14X2 */
        case 6: bpp = 32; break;                            /* RGBA8 */
        case 14: bw = 8; bh = 8; bpp = 4; break;            /* CMPR */
        default: return 0;
    }
    return ((w + bw - 1u) / bw * bw) * ((h + bh - 1u) / bh * bh) * bpp / 8u;
}

uint32_t mgs_texpack_find(unsigned fmt, unsigned w, unsigned h,
                          const uint8_t* data, const uint8_t* tlut,
                          unsigned tlut_entries)
{
    unsigned bytes, m;
    unsigned long long th, ph = 0;
    int palette = fmt == 8u || fmt == 9u || fmt == 10u;
    char name[128];
    static int names = -1;
    if (names < 0) names = getenv("MGS_TEX_NAMES") != NULL;
    if (!data || (!names && !mgs_texpack_active())) return 0;
    bytes = level_bytes(fmt, w, h);
    if (!bytes) return 0;
    th = XXH64(data, bytes, 0);
    if (palette) {
        unsigned lo = 0xFFFFu, hi = 0, i;
        for (i = 0; i < bytes; ++i) {
            if (fmt == 8u) {
                unsigned a = data[i] & 15u, b = data[i] >> 4;
                if (a < lo) lo = a; if (b < lo) lo = b;
                if (a > hi) hi = a; if (b > hi) hi = b;
            } else if (fmt == 9u) {
                if (data[i] < lo) lo = data[i];
                if (data[i] > hi) hi = data[i];
            } else if (!(i & 1u)) {
                unsigned v = (((unsigned)data[i] << 8) | data[i + 1u]) & 0x3FFFu;
                if (v < lo) lo = v;
                if (v > hi) hi = v;
            }
        }
        if (tlut && lo <= hi && hi < tlut_entries) ph = XXH64(tlut + 2u * lo, 2u * (hi + 1u - lo), 0);
    }
    if (names) {   /* MGS_TEX_NAMES: each decoded texture's name, for packs */
        if (palette) fprintf(stderr, "[texname] tex1_%ux%u_%016llx_%016llx_%u\n", w, h, th, ph, fmt);
        else fprintf(stderr, "[texname] tex1_%ux%u_%016llx_%u\n", w, h, th, fmt);
        if (!mgs_texpack_active()) return 0;
    }
    for (m = 0; m < 2u; ++m) {
        const char* mip = m ? "_m" : "";
        unsigned v;
        for (v = 0; v < (palette ? 4u : 2u); ++v) {
            int id;
            const char* arb = (v & 1u) ? "_arb" : "";
            if (!palette)
                snprintf(name, sizeof name, "tex1_%ux%u%s_%016llx_%u%s", w, h, mip, th, fmt, arb);
            else if (v < 2u)
                snprintf(name, sizeof name, "tex1_%ux%u%s_%016llx_%016llx_%u%s", w, h, mip, th, ph, fmt, arb);
            else
                snprintf(name, sizeof name, "tex1_%ux%u%s_%016llx_$_%u%s", w, h, mip, th, fmt, arb);
            id = lookup(name);
            if (id >= 0) { ++s_found; return (uint32_t)id + 1u; }
        }
    }
    return 0;
}

const uint32_t* mgs_texpack_texels(uint32_t id, unsigned* w, unsigned* h, uint64_t* key)
{
    Entry* e;
    int st;
    if (!id || id > s_n) return NULL;
    e = &s_e[id - 1u];
    st = __atomic_load_n(&e->state, __ATOMIC_ACQUIRE);
    if (st == 2) {
        e->used = s_frame;
        *w = e->w; *h = e->h; *key = e->key;
        return e->texels;
    }
    if (st == 0) enqueue(id - 1u);
    return NULL;
}

unsigned mgs_texpack_completed(void) { return __atomic_load_n(&s_done, __ATOMIC_ACQUIRE); }

int mgs_texpack_end_frame(void)
{
    int dropped = 0;
    ++s_frame;
    if (s_ready != 1) return 0;
    while (__atomic_load_n(&s_bytes, __ATOMIC_RELAXED) > s_budget) {
        unsigned i, v = s_n, oldest = ~0u;
        for (i = 0; i < s_n; ++i)
            if (__atomic_load_n(&s_e[i].state, __ATOMIC_ACQUIRE) == 2 &&
                s_e[i].used < oldest) { oldest = s_e[i].used; v = i; }
        if (v == s_n || s_frame - oldest < 3u) break;
        __atomic_store_n(&s_e[v].state, 0, __ATOMIC_RELEASE);
        __atomic_sub_fetch(&s_bytes, (uint64_t)s_e[v].w * s_e[v].h * 4u, __ATOMIC_RELAXED);
        free(s_e[v].texels);
        s_e[v].texels = NULL;
        ++s_evicted;
        dropped = 1;
    }
    if (!(s_frame % 600u))
        fprintf(stderr, "[texpack] %u found, %u loaded, %u failed, %u dropped, %llu MB held\n",
                s_found, s_loaded, s_failed, s_evicted,
                (unsigned long long)(__atomic_load_n(&s_bytes, __ATOMIC_RELAXED) >> 20));
    return dropped;
}
