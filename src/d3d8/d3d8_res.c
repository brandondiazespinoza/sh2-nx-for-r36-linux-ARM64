/* Textures, surfaces and buffers. The game locks a guest memory copy; GL work happens lazily on the
 * render thread (at bind or draw time), so a loader thread may create and fill resources. */
#include "d3d8.h"
#include <SDL2/SDL.h>
#ifdef __ARM_FEATURE_CRC32
#include <arm_acle.h>
#endif

Res *g_d3d_res_table[1 << 16];
static uint32_t next_slot = 1;
uint32_t g_tex_dirty_gen = 1;
uint32_t g_tex_content_gen = 1;
uint32_t g_tex_mt_gen = 1;
uint32_t g_buf_mod_gen = 1;

/* Slow path for NULL or non-live resource objects (logged once). */
Res *res_of_slow(uint32_t obj) {
    if (!obj) return NULL;
    uint32_t slot = MEM32(obj + 4);
    Res *r = slot < (1u << 16) ? g_d3d_res_table[slot] : NULL;
    if (r && r->obj == obj) return r;
    static uint32_t warned;
    if (warned != obj) rt_log("D3D: %08X is not a live resource (slot %08X)", obj, slot), warned = obj;
    return NULL;
}

#undef res_of
Res *res_of(uint32_t obj) {
    return res_of_fast(obj);
}

/* ---- formats ---- */
typedef struct { uint32_t fmt; int bpp, block; GLenum ifmt, gfmt, type; GLint swz[4]; } Fmt;
#define RGBA {GL_RED, GL_GREEN, GL_BLUE, GL_ALPHA}
#define RGB1 {GL_RED, GL_GREEN, GL_BLUE, GL_ONE}
static const Fmt fmts[] = {
    {FMT_A8R8G8B8, 4, 0, GL_RGBA8, GL_BGRA, GL_UNSIGNED_BYTE, RGBA},
    {FMT_X8R8G8B8, 4, 0, GL_RGBA8, GL_BGRA, GL_UNSIGNED_BYTE, RGB1},
    {FMT_R5G6B5, 2, 0, GL_RGB565, GL_RGB, GL_UNSIGNED_SHORT_5_6_5, RGB1},
    {FMT_X1R5G5B5, 2, 0, GL_RGB5_A1, GL_BGRA, GL_UNSIGNED_SHORT_1_5_5_5_REV, RGB1},
    {FMT_A1R5G5B5, 2, 0, GL_RGB5_A1, GL_BGRA, GL_UNSIGNED_SHORT_1_5_5_5_REV, RGBA},
    {FMT_A4R4G4B4, 2, 0, GL_RGBA4, GL_BGRA, GL_UNSIGNED_SHORT_4_4_4_4_REV, RGBA},
    {FMT_X4R4G4B4, 2, 0, GL_RGBA4, GL_BGRA, GL_UNSIGNED_SHORT_4_4_4_4_REV, RGB1},
    {FMT_A8, 1, 0, GL_R8, GL_RED, GL_UNSIGNED_BYTE, {GL_ZERO, GL_ZERO, GL_ZERO, GL_RED}},
    {FMT_L8, 1, 0, GL_R8, GL_RED, GL_UNSIGNED_BYTE, {GL_RED, GL_RED, GL_RED, GL_ONE}},
    {FMT_A8L8, 2, 0, GL_RG8, GL_RG, GL_UNSIGNED_BYTE, {GL_RED, GL_RED, GL_RED, GL_GREEN}},
    {FMT_V8U8, 2, 0, GL_RG8_SNORM, GL_RG, GL_BYTE, {GL_RED, GL_GREEN, GL_ONE, GL_ONE}},
    {FMT_P8, 1, 0, GL_RGBA8, GL_RGBA, GL_UNSIGNED_BYTE, RGBA},  /* expanded through the palette */
    {FMT_DXT1, 0, 8, 0x83F1, 0, 0, RGBA},
    {FMT_DXT2, 0, 16, 0x83F2, 0, 0, RGBA},
    {FMT_DXT3, 0, 16, 0x83F2, 0, 0, RGBA},
    {FMT_DXT4, 0, 16, 0x83F3, 0, 0, RGBA},
    {FMT_DXT5, 0, 16, 0x83F3, 0, 0, RGBA},
    {FMT_D16, 2, 0, GL_DEPTH24_STENCIL8, 0, 0, RGBA}, {FMT_D16_LOCKABLE, 2, 0, GL_DEPTH24_STENCIL8, 0, 0, RGBA},
    {FMT_D24S8, 4, 0, GL_DEPTH24_STENCIL8, 0, 0, RGBA}, {FMT_D24X8, 4, 0, GL_DEPTH24_STENCIL8, 0, 0, RGBA},
    {FMT_D24X4S4, 4, 0, GL_DEPTH24_STENCIL8, 0, 0, RGBA}, {FMT_D32, 4, 0, GL_DEPTH24_STENCIL8, 0, 0, RGBA},
    {FMT_D15S1, 2, 0, GL_DEPTH24_STENCIL8, 0, 0, RGBA},
};
static const Fmt *fmt_info(uint32_t f) {
    for (size_t i = 0; i < sizeof fmts / sizeof *fmts; i++)
        if (fmts[i].fmt == f) return &fmts[i];
    rt_fatal("unsupported D3D format %u (0x%08X)", f, f);
}
static int is_depth_fmt(uint32_t f) { return f >= FMT_D16_LOCKABLE && f <= FMT_D16; }

static void level_size(const Fmt *f, uint32_t w, uint32_t h, uint32_t *pitch, uint32_t *size) {
    if (f->block) {
        *pitch = (w + 3) / 4 * f->block;
        *size = *pitch * ((h + 3) / 4);
    } else {
        *pitch = w * f->bpp;
        *size = *pitch * h;
    }
}

static uint64_t etc_hash64(uint32_t fmt, uint32_t w, uint32_t h, const uint8_t *p, uint32_t len) {
    uint64_t x = 0xcbf29ce484222325ull;
    x = (x ^ fmt) * 0x100000001b3ull;
    x = (x ^ w) * 0x100000001b3ull;
    x = (x ^ h) * 0x100000001b3ull;
    uint32_t i = 0;
    for (; i + 8 <= len; i += 8) {
        uint64_t v;
        memcpy(&v, p + i, 8);
        x = (x ^ v) * 0x100000001b3ull;
    }
    for (; i < len; i++) x = (x ^ p[i]) * 0x100000001b3ull;
    return x ? x : 1;
}

static uint64_t tex_fast_hash64(uint32_t fmt, uint32_t w, uint32_t h, const uint8_t *p, uint32_t len) {
#ifdef __ARM_FEATURE_CRC32
    uint32_t c0 = 0x811c9dc5u ^ fmt;
    uint32_t c1 = 0x9e3779b9u ^ w;
    uint32_t c2 = 0xbf58476du ^ h;
    uint32_t c3 = 0x94d049bbu ^ len;
    uint32_t i = 0;
    for (; i + 32 <= len; i += 32) {
        if (i + 256 < len) __builtin_prefetch(p + i + 256, 0, 0);
        uint64_t v0, v1, v2, v3;
        memcpy(&v0, p + i, 8);
        memcpy(&v1, p + i + 8, 8);
        memcpy(&v2, p + i + 16, 8);
        memcpy(&v3, p + i + 24, 8);
        c0 = __crc32cd(c0, v0);
        c1 = __crc32cd(c1, v1);
        c2 = __crc32cd(c2, v2);
        c3 = __crc32cd(c3, v3);
    }
    uint64_t x = ((uint64_t)c0 | ((uint64_t)c1 << 32)) ^
                 (((uint64_t)c2 << 16) | ((uint64_t)c3 << 48)) ^
                 ((uint64_t)(c2 ^ c3) << 8);
    for (; i + 8 <= len; i += 8) {
        uint64_t v;
        memcpy(&v, p + i, 8);
        c0 = __crc32cd(c0, v);
    }
    for (; i < len; i++) c0 = __crc32cb(c0, p[i]);
    x ^= (uint64_t)c0 * 0x9e3779b185ebca87ull;
    x ^= x >> 33;
    x *= 0xff51afd7ed558ccdull;
    x ^= x >> 33;
    return x ? x : 1;
#else
    uint64_t h0 = 0xcbf29ce484222325ull ^ fmt;
    uint64_t h1 = 0x9e3779b97f4a7c15ull ^ w;
    uint64_t h2 = 0xbf58476d1ce4e5b9ull ^ h;
    uint64_t h3 = 0x94d049bb133111ebull ^ len;
    uint32_t i = 0;
    for (; i + 32 <= len; i += 32) {
        uint64_t v0, v1, v2, v3;
        memcpy(&v0, p + i, 8);
        memcpy(&v1, p + i + 8, 8);
        memcpy(&v2, p + i + 16, 8);
        memcpy(&v3, p + i + 24, 8);
        h0 = (h0 ^ v0) * 0x100000001b3ull;
        h1 = (h1 ^ v1) * 0x100000001b3ull;
        h2 = (h2 ^ v2) * 0x100000001b3ull;
        h3 = (h3 ^ v3) * 0x100000001b3ull;
    }
    uint64_t x = h0 ^ (h1 * 0x9e3779b185ebca87ull) ^ (h2 * 0xc2b2ae3d27d4eb4full) ^ (h3 * 0x165667b19e3779f9ull);
    for (; i + 8 <= len; i += 8) {
        uint64_t v;
        memcpy(&v, p + i, 8);
        x = (x ^ v) * 0x100000001b3ull;
    }
    for (; i < len; i++) x = (x ^ p[i]) * 0x100000001b3ull;
    x ^= x >> 33;
    return x ? x : 1;
#endif
}

static uint8_t *conv_tmp[2];
static size_t conv_tmp_cap[2];
static void *conv_buf(int slot, size_t bytes) {
    if (bytes > conv_tmp_cap[slot]) {
        uint8_t *p = realloc(conv_tmp[slot], bytes);
        if (!p) return NULL;
        conv_tmp[slot] = p;
        conv_tmp_cap[slot] = bytes;
    }
    return conv_tmp[slot];
}

#ifdef SH2_GLES
#include "../../third_party/etcpak/sh2_etc_wrap.h"  /* DXT -> ETC2 transcode (patch 0011) */
/* DXT decode on CPU (Mali has no S3TC). Adapted from the SH4 port's production decoder
 * (sh4vita/port/src/d3d8/resource.c dxt_to_rgba): DXT1/3/5 to RGBA8. DXT2 decodes as
 * DXT3 and DXT4 as DXT5; their premultiplication is ignored, as in the SH4 port.
 * One fix vs the SH4 original: DXT4 uses the interpolated (DXT5-style) alpha block,
 * not the explicit 4-bit one. */
static uint32_t dxt_block(uint32_t f) { return f == FMT_DXT1 ? 8 : 16; }
static const uint8_t r5_lut[32] = {
    0, 8, 16, 24, 32, 41, 49, 57, 65, 74, 82, 90, 98, 106, 115, 123,
    131, 139, 148, 156, 164, 172, 180, 189, 197, 205, 213, 222, 230, 238, 246, 255
};
static const uint8_t g6_lut[64] = {
    0, 4, 8, 12, 16, 20, 24, 28, 32, 36, 40, 44, 48, 52, 56, 60,
    64, 68, 72, 76, 80, 85, 89, 93, 97, 101, 105, 109, 113, 117, 121, 125,
    129, 133, 137, 141, 145, 149, 153, 157, 161, 165, 170, 174, 178, 182, 186, 190,
    194, 198, 202, 206, 210, 214, 218, 222, 226, 230, 234, 238, 242, 246, 250, 255
};
static void dxt_decode(uint32_t f, const uint8_t *src, uint8_t *dst, uint32_t w, uint32_t h, int bgra, int *has_alpha_out) {
    uint32_t bs = dxt_block(f);
    int has_alpha = 0;
    int aligned4 = ((w | h) & 3u) == 0;
    for (uint32_t by = 0; by < (h + 3) / 4; by++)
        for (uint32_t bx = 0; bx < (w + 3) / 4; bx++, src += bs) {
            const uint8_t *cb = src + (bs == 8 ? 0 : 8);
            uint32_t c0 = cb[0] | cb[1] << 8, c1 = cb[2] | cb[3] << 8, idx = cb[4] | cb[5] << 8 | cb[6] << 16 | (uint32_t)cb[7] << 24;
            uint8_t pal[4][4];
            uint32_t cc[2] = {c0, c1};
            for (int k = 0; k < 2; k++) {
                uint8_t r = r5_lut[(cc[k] >> 11) & 31];
                uint8_t g = g6_lut[(cc[k] >> 5) & 63];
                uint8_t b = r5_lut[cc[k] & 31];
                pal[k][0] = bgra ? b : r; pal[k][1] = g; pal[k][2] = bgra ? r : b; pal[k][3] = 255;
            }
            for (int k = 0; k < 3; k++) {
                if (c0 > c1 || bs == 16) {
                    pal[2][k] = (uint8_t)(((uint32_t)(2u * pal[0][k] + pal[1][k]) * 683u) >> 11);
                    pal[3][k] = (uint8_t)(((uint32_t)(pal[0][k] + 2u * pal[1][k]) * 683u) >> 11);
                } else {
                    pal[2][k] = (uint8_t)((pal[0][k] + pal[1][k]) >> 1);
                    pal[3][k] = 0;
                }
            }
            pal[2][3] = 255; pal[3][3] = (c0 > c1 || bs == 16) ? 255 : 0;
            uint8_t al[16];
            if (f == FMT_DXT1) {
                if (c0 <= c1) has_alpha = 1;  /* conservative: punch-through DXT1 may use index 3 */
            } else if (f == FMT_DXT5 || f == FMT_DXT4) {
                uint8_t a0 = src[0], a1 = src[1], ap[8];
                uint64_t bits = 0; for (int i = 0; i < 6; i++) bits |= (uint64_t)src[2 + i] << (8 * i);
                ap[0] = a0; ap[1] = a1;
                if (a0 > a1) {
                    for (int k = 1; k < 7; k++) ap[1 + k] = (uint8_t)(((uint32_t)((7 - k) * a0 + k * a1) * 2341u) >> 14);
                } else {
                    for (int k = 1; k < 5; k++) ap[1 + k] = (uint8_t)(((uint32_t)((5 - k) * a0 + k * a1) * 1639u) >> 13);
                    ap[6] = 0; ap[7] = 255;
                }
                for (int i = 0; i < 16; i++) { al[i] = ap[(bits >> (3 * i)) & 7]; if (al[i] != 255) has_alpha = 1; }
            } else {
                for (int i = 0; i < 16; i++) { al[i] = (src[i >> 1] >> (4 * (i & 1)) & 15) * 17; if (al[i] != 255) has_alpha = 1; }
            }
            if (aligned4) {
                uint32_t pal32[4];
                for (int k = 0; k < 4; k++)
                    pal32[k] = (uint32_t)pal[k][0] | ((uint32_t)pal[k][1] << 8) | ((uint32_t)pal[k][2] << 16) | ((uint32_t)pal[k][3] << 24);
                uint32_t *d = (uint32_t *)dst + (size_t)(by * 4u) * w + bx * 4u;
                if (f == FMT_DXT1) {
                    for (uint32_t y = 0; y < 4; y++, idx >>= 8, d += w) {
                        d[0] = pal32[idx & 3];
                        d[1] = pal32[(idx >> 2) & 3];
                        d[2] = pal32[(idx >> 4) & 3];
                        d[3] = pal32[(idx >> 6) & 3];
                    }
                } else {
                    const uint8_t *a = al;
                    for (uint32_t y = 0; y < 4; y++, idx >>= 8, a += 4, d += w) {
                        d[0] = (pal32[idx & 3] & 0x00FFFFFFu) | ((uint32_t)a[0] << 24);
                        d[1] = (pal32[(idx >> 2) & 3] & 0x00FFFFFFu) | ((uint32_t)a[1] << 24);
                        d[2] = (pal32[(idx >> 4) & 3] & 0x00FFFFFFu) | ((uint32_t)a[2] << 24);
                        d[3] = (pal32[(idx >> 6) & 3] & 0x00FFFFFFu) | ((uint32_t)a[3] << 24);
                    }
                }
            } else {
                for (uint32_t y = 0; y < 4; y++)
                    for (uint32_t x = 0; x < 4; x++) {
                        uint32_t px = bx * 4 + x, py = by * 4 + y;
                        if (px >= w || py >= h) continue;
                        uint8_t *o = dst + 4 * (py * w + px);
                        const uint8_t *p = pal[idx >> (2 * (y * 4 + x)) & 3];
                        o[0] = p[0]; o[1] = p[1]; o[2] = p[2]; o[3] = f == FMT_DXT1 ? p[3] : al[y * 4 + x];
                    }
            }
        }
    if (has_alpha_out) *has_alpha_out = has_alpha;
}
static void dxt_to_rgba(uint32_t f, const uint8_t *src, uint8_t *dst, uint32_t w, uint32_t h) {
    dxt_decode(f, src, dst, w, h, 0, NULL);
}

/* Whether this GPU can upload S3TC/DXT textures natively. Mali cannot; checked once. */
static int s3tc_ok(void) {
    static int checked = 0, ok = 0;
    if (!checked) {
        checked = 1;
        const char *ext = (const char *)glGetString(GL_EXTENSIONS);
        ok = ext && strstr(ext, "GL_EXT_texture_compression_s3tc") != NULL;
        if (!ok) rt_log("[tex] S3TC/DXT not supported by this GPU: decoding DXT textures on CPU");
    }
    return ok;
}

/* ---- ETC2 transcode (patch 0011): DXT -> ETC2 once per surface level, cached in the
 * surface, uploaded compressed (Mali reads ETC2 natively). Adapted from the SH4
 * port's patch 0016 (same etcpak encoder, vendored in third_party/etcpak/).
 * SH2_NOETC2=1 (env.txt) reverts to the plain RGBA8 decode below. */
#ifndef GL_COMPRESSED_RGB8_ETC2
#define GL_COMPRESSED_RGB8_ETC2 0x9274
#endif
#ifndef GL_COMPRESSED_RGBA8_ETC2_EAC
#define GL_COMPRESSED_RGBA8_ETC2_EAC 0x9278
#endif

/* ETC2 availability, checked once (needs a GL context, so it runs on the first DXT
 * upload, not at startup). Returns 0 = no ETC2, 1 = ETC2 RGB only, 2 = RGB + RGBA.
 * ETC2 is core in GLES 3.0; SH2_NOETC2=1 forces 0 (kill switch: RGBA8 path). */
static int etc2_mode(void) {
    static int mode = -1;
    if (mode < 0) {
        int rgb = 0, rgba = 0;
        const char *ver = (const char *)glGetString(GL_VERSION);
        const char *ext = (const char *)glGetString(GL_EXTENSIONS);
        if (ver && strncmp(ver, "OpenGL ES 3.", 12) == 0) { rgb = rgba = 1; }
        else if (ext) {
            rgb = strstr(ext, "GL_OES_compressed_ETC2_RGB8_texture") != NULL;
            rgba = strstr(ext, "GL_OES_compressed_ETC2_RGBA8_texture") != NULL;
        }
        mode = rgb ? (rgba ? 2 : 1) : 0;
        if (getenv("SH2_NOETC2")) mode = 0;
        rt_log("[texfmt] ETC2 mode=%d (rgb=%d rgba=%d)%s, GL version: %s",
               mode, rgb, rgba, getenv("SH2_NOETC2") ? " [SH2_NOETC2=1]" : "",
               ver ? ver : "?");
    }
    return mode;
}

static uint64_t etc2_tex_count, etc2_bytes_saved, etc2_cache_hits;

#define ETC_CACHE_MAGIC 0x31435445u
typedef struct {
    uint64_t hash;
    uint32_t fmt, w, h, etc2_size, rgba, magic;
} EtcDiskHdr;

typedef struct {
    uint64_t hash, file_off;
    uint32_t fmt, w, h, etc2_size, lru;
    uint8_t rgba;
    uint8_t *ram;
} EtcIdx;

typedef struct {
    EtcDiskHdr hdr;
    uint8_t *data;
} EtcPend;

static EtcIdx *etc_tab;
static uint32_t etc_cap, etc_len;
static FILE *etc_cf;
static int etc_cache_init_done;
#define ETC_RAM_MAX (16u << 20)
#define ETC_PEND_MAX_BYTES (32u << 20)
static uint64_t etc_ram_used;
static uint32_t etc_lru_clock;
static EtcPend *etc_pend;
static size_t etc_pend_len, etc_pend_cap, etc_pend_bytes;

static void etc_ram_store(EtcIdx *e, const uint8_t *data, uint32_t sz) {
    if (!e || e->ram || !e->file_off || sz > ETC_RAM_MAX) return;
    while (etc_ram_used + sz > ETC_RAM_MAX) {
        EtcIdx *victim = NULL;
        for (uint32_t i = 0; i < etc_cap; i++) {
            if (etc_tab[i].hash && etc_tab[i].ram && etc_tab[i].file_off) {
                if (!victim || etc_tab[i].lru < victim->lru) victim = &etc_tab[i];
            }
        }
        if (!victim) break;
        etc_ram_used -= victim->etc2_size;
        free(victim->ram);
        victim->ram = NULL;
    }
    if (etc_ram_used + sz > ETC_RAM_MAX) return;
    uint8_t *copy = malloc(sz);
    if (!copy) return;
    memcpy(copy, data, sz);
    e->ram = copy;
    e->lru = ++etc_lru_clock;
    etc_ram_used += sz;
}

static void etc_tab_insert(const EtcIdx *e) {
    if ((etc_len + 1) * 10 >= etc_cap * 7) {
        uint32_t ncap = etc_cap ? etc_cap * 2 : 1024;
        EtcIdx *nt = calloc(ncap, sizeof *nt);
        if (!nt) return;
        for (uint32_t i = 0; i < etc_cap; i++) if (etc_tab[i].hash) {
            uint32_t j = (uint32_t)etc_tab[i].hash & (ncap - 1);
            while (nt[j].hash) j = (j + 1) & (ncap - 1);
            nt[j] = etc_tab[i];
        }
        free(etc_tab); etc_tab = nt; etc_cap = ncap;
    }
    uint32_t j = (uint32_t)e->hash & (etc_cap - 1);
    while (etc_tab[j].hash) {
        if (etc_tab[j].hash == e->hash && etc_tab[j].fmt == e->fmt && etc_tab[j].w == e->w && etc_tab[j].h == e->h) {
            if (etc_tab[j].ram && etc_tab[j].file_off && etc_tab[j].ram != e->ram) {
                etc_ram_used -= etc_tab[j].etc2_size;
                free(etc_tab[j].ram);
            }
            etc_tab[j] = *e;
            return;
        }
        j = (j + 1) & (etc_cap - 1);
    }
    etc_tab[j] = *e;
    etc_len++;
}

static EtcIdx *etc_tab_find(uint64_t h64, uint32_t fmt, uint32_t w, uint32_t h) {
    if (!etc_cap) return NULL;
    uint32_t j = (uint32_t)h64 & (etc_cap - 1);
    while (etc_tab[j].hash) {
        if (etc_tab[j].hash == h64 && etc_tab[j].fmt == fmt && etc_tab[j].w == w && etc_tab[j].h == h)
            return &etc_tab[j];
        j = (j + 1) & (etc_cap - 1);
    }
    return NULL;
}

static void etc_cache_init(void) {
    etc_cache_init_done = 1;
    if (getenv("SH2_NO_ETC2_CACHE")) return;
    etc_cf = fopen("sh2-etc2-cache.bin", "r+b");
    if (!etc_cf) etc_cf = fopen("sh2-etc2-cache.bin", "w+b");
    if (!etc_cf) return;
    setvbuf(etc_cf, NULL, _IOFBF, 256 * 1024);
    EtcDiskHdr hdr;
    while (fread(&hdr, sizeof hdr, 1, etc_cf) == 1) {
        if (hdr.magic != ETC_CACHE_MAGIC || hdr.etc2_size == 0 || hdr.etc2_size > (32u << 20)) break;
        off_t data_off = ftello(etc_cf);
        if (fseeko(etc_cf, hdr.etc2_size, SEEK_CUR) != 0) break;
        EtcIdx idx = {hdr.hash, (uint64_t)data_off, hdr.fmt, hdr.w, hdr.h, hdr.etc2_size, 0, (uint8_t)hdr.rgba, NULL};
        etc_tab_insert(&idx);
    }
    rt_log("[texfmt] ETC2 disk cache: %u entries loaded", etc_len);
}

void res_etc2_cache_flush(void) {
    if (etc_cf && etc_pend_len > 0) {
        if (fseeko(etc_cf, 0, SEEK_END) == 0) {
            size_t written = 0;
            for (size_t i = 0; i < etc_pend_len; i++) {
                if (fwrite(&etc_pend[i].hdr, sizeof etc_pend[i].hdr, 1, etc_cf) != 1) break;
                if (fwrite(etc_pend[i].data, 1, etc_pend[i].hdr.etc2_size, etc_cf) != etc_pend[i].hdr.etc2_size) break;
                written++;
            }
            fflush(etc_cf);
            rt_log("[texfmt] ETC2 cache flushed %zu/%zu entries (%llu KB)",
                   written, etc_pend_len, (unsigned long long)(etc_pend_bytes / 1024));
        }
    }
    if (etc_pend) {
        for (size_t i = 0; i < etc_pend_len; i++) free(etc_pend[i].data);
        free(etc_pend);
        etc_pend = NULL;
        etc_pend_len = etc_pend_cap = 0;
        etc_pend_bytes = 0;
    }
    for (uint32_t i = 0; i < etc_cap; i++) {
        if (etc_tab[i].hash && etc_tab[i].file_off == 0) etc_tab[i].ram = NULL;
    }
    if (etc_cf) {
        fclose(etc_cf);
        etc_cf = NULL;
    }
}

static int bgra_etc2_eligible(const Res *t, const Res *s) {
    return t && s && !t->is_rt && !t->is_depth && t->kind == RES_TEXTURE && t->levels == 1 &&
           (s->fmt == FMT_A8R8G8B8 || s->fmt == FMT_X8R8G8B8) &&
           s->w >= 4 && s->h >= 4 && !(s->w & 3u) && !(s->h & 3u) &&
           ((uint64_t)s->w * s->h >= 65536u);
}

static int auto_mip_eligible(const Res *t, const Fmt *f) {
    return t && f && !t->is_rt && !t->is_depth && t->kind == RES_TEXTURE && t->levels == 1 && !f->block &&
           t->w >= 256 && t->h >= 256 && !(t->w & (t->w - 1u)) && !(t->h & (t->h - 1u));
}

/* Decode one DXT level (or read BGRA8888) and transcode it to ETC2 into the surface cache. Returns 1
 * on success; 0 leaves s->etc2 NULL so the caller uploads RGBA8 instead (odd size,
 * alpha without RGBA ETC2, or an allocation failure -- never a failed upload). */
static int etc2_transcode_from(Res *s, uint64_t h64, const void *src_mem) {
    uint32_t w = s->w, h = s->h;
    if (w < 4 || h < 4 || (w & 3) || (h & 3)) return 0;
    int mode = etc2_mode();
    if (!etc_cache_init_done) etc_cache_init();
    int is_bgra = (s->fmt == FMT_A8R8G8B8 || s->fmt == FMT_X8R8G8B8);
    uint32_t src_bytes = is_bgra ? (w * h * 4u) : (((w + 3) / 4) * ((h + 3) / 4) * dxt_block(s->fmt));
    if (!h64) h64 = etc_hash64(s->fmt, w, h, src_mem, src_bytes);
    if (s->etc2 && s->etc2_hash == h64 && !(s->etc2_rgba && mode != 2)) return 1;
    EtcIdx *hit = etc_tab_find(h64, s->fmt, w, h);
    if (hit && !(hit->rgba && mode != 2)) {
        if (hit->ram) {
            uint8_t *etc = malloc(hit->etc2_size);
            if (etc) {
                memcpy(etc, hit->ram, hit->etc2_size);
                hit->lru = ++etc_lru_clock;
                free(s->etc2);
                s->etc2 = etc; s->etc2_size = hit->etc2_size; s->etc2_rgba = hit->rgba; s->etc2_hash = h64;
                etc2_cache_hits++;
                return 1;
            }
        } else if (etc_cf && hit->file_off) {
            uint8_t *etc = malloc(hit->etc2_size);
            if (etc && fseeko(etc_cf, (off_t)hit->file_off, SEEK_SET) == 0 && fread(etc, 1, hit->etc2_size, etc_cf) == hit->etc2_size) {
                free(s->etc2);
                s->etc2 = etc; s->etc2_size = hit->etc2_size; s->etc2_rgba = hit->rgba; s->etc2_hash = h64;
                etc2_cache_hits++;
                etc_ram_store(hit, etc, hit->etc2_size);
                return 1;
            }
            free(etc);
        }
    }

    int has_alpha = 0;
    const uint32_t *rgba_in = NULL;
    if (is_bgra) {
        rgba_in = (const uint32_t *)src_mem;
        if (s->fmt == FMT_A8R8G8B8) {
            uint32_t n = w * h;
            for (uint32_t i = 0; i < n; i++) {
                if ((rgba_in[i] & 0xFF000000u) != 0xFF000000u) { has_alpha = 1; break; }
            }
        }
    } else {
        static uint8_t *etc_tmp;
        static size_t etc_tmp_cap;
        size_t need_tmp = (size_t)4 * w * h;
        if (need_tmp > etc_tmp_cap) {
            uint8_t *nt = realloc(etc_tmp, need_tmp);
            if (!nt) return 0;
            etc_tmp = nt; etc_tmp_cap = need_tmp;
        }
        dxt_decode(s->fmt, src_mem, etc_tmp, w, h, 1, &has_alpha);
        rgba_in = (const uint32_t *)etc_tmp;
    }
    if (has_alpha && mode != 2) return 0;
    uint32_t blocks = (w / 4) * (h / 4);
    size_t bytes = blocks * (has_alpha ? 16 : 8);
    uint64_t *etc = malloc(bytes);
    if (!etc) return 0;
    if (has_alpha) sh2_etc2_rgba((uint32_t *)rgba_in, etc, blocks, w, 1);
    else sh2_etc2_rgb((uint32_t *)rgba_in, etc, blocks, w, 1);
    free(s->etc2);
    s->etc2 = (uint8_t *)etc; s->etc2_size = (uint32_t)bytes; s->etc2_rgba = has_alpha; s->etc2_hash = h64;
    s->etc2_encodes++;
    etc2_tex_count++;
    etc2_bytes_saved += 4ull * w * h - bytes;
    if (etc_cf && s->etc2_encodes <= 1 && etc_pend_bytes + bytes <= ETC_PEND_MAX_BYTES) {
        uint8_t *qcopy = malloc(bytes);
        if (qcopy) {
            memcpy(qcopy, etc, bytes);
            if (etc_pend_len == etc_pend_cap) {
                size_t ncap = etc_pend_cap ? etc_pend_cap * 2 : 64;
                EtcPend *np = realloc(etc_pend, ncap * sizeof *np);
                if (np) { etc_pend = np; etc_pend_cap = ncap; }
            }
            if (etc_pend_len < etc_pend_cap) {
                etc_pend[etc_pend_len].hdr = (EtcDiskHdr){h64, s->fmt, w, h, (uint32_t)bytes, (uint32_t)has_alpha, ETC_CACHE_MAGIC};
                etc_pend[etc_pend_len].data = qcopy;
                etc_pend_len++;
                etc_pend_bytes += bytes;
                EtcIdx idx = {h64, 0, s->fmt, w, h, (uint32_t)bytes, 0, (uint8_t)has_alpha, qcopy};
                etc_tab_insert(&idx);
            } else {
                free(qcopy);
            }
        }
    }
    if (!(etc2_tex_count & 255))
        rt_log("[texfmt] ETC2: %llu encoded, %llu cache hits, ~%llu KB saved",
               (unsigned long long)etc2_tex_count, (unsigned long long)etc2_cache_hits,
               (unsigned long long)(etc2_bytes_saved / 1024));
    return 1;
}

/* Format mapping for GLES: GL_BGRA and the _REV types are not valid upload/readback
 * formats in ES. Returns the ES-valid (format, type) for a D3D format, and whether
 * the guest data needs a CPU conversion. */
static void gles_fmt(const Fmt *f, GLenum *gfmt, GLenum *type, int *convert) {
    *gfmt = f->gfmt; *type = f->type; *convert = 0;
    switch (f->fmt) {
    case FMT_A8R8G8B8: case FMT_X8R8G8B8:
        *gfmt = GL_RGBA; *type = GL_UNSIGNED_BYTE; *convert = 1; break;
    case FMT_X1R5G5B5: case FMT_A1R5G5B5:
        *gfmt = GL_RGBA; *type = GL_UNSIGNED_SHORT_5_5_5_1; *convert = 1; break;
    case FMT_A4R4G4B4: case FMT_X4R4G4B4:
        *gfmt = GL_RGBA; *type = GL_UNSIGNED_SHORT_4_4_4_4; *convert = 1; break;
    default: break;
    }
}

/* Bytes per pixel of a GL format/type pair (upload diagnostic only). */
static uint32_t gl_pixel_bytes(GLenum gfmt, GLenum type) {
    switch (type) {
    case GL_UNSIGNED_BYTE: case GL_BYTE:
        switch (gfmt) {
        case GL_RGBA: case GL_BGRA: return 4;
        case GL_RGB: return 3;
        case GL_RG: return 2;
        default: return 1;
        }
    case GL_UNSIGNED_SHORT_5_5_5_1: case GL_UNSIGNED_SHORT_4_4_4_4: case GL_UNSIGNED_SHORT_5_6_5:
    case GL_UNSIGNED_SHORT: case GL_SHORT: return 2;
    case GL_UNSIGNED_INT: case GL_INT: case GL_FLOAT: return 4;
    default: return 4;
    }
}

/* Swap R and B channels of 32-bit BGRA/RGBA rows (in-place when dst == src). */
static void swap_rb_rows(uint32_t *dst, const uint32_t *src, uint32_t w, uint32_t h,
                         uint32_t dst_stride, uint32_t src_stride) {
#if defined(__aarch64__) || defined(_M_ARM64)
    static const uint8_t swz[16] = {2, 1, 0, 3, 6, 5, 4, 7, 10, 9, 8, 11, 14, 13, 12, 15};
    uint8x16_t tbl = vld1q_u8(swz);
#endif
    for (uint32_t y = 0; y < h; y++) {
        const uint32_t *s = src + y * src_stride;
        uint32_t *d = dst + y * dst_stride;
        uint32_t x = 0;
#if defined(__aarch64__) || defined(_M_ARM64)
        for (; x + 4 <= w; x += 4)
            vst1q_u8((uint8_t *)(d + x), vqtbl1q_u8(vld1q_u8((const uint8_t *)(s + x)), tbl));
#endif
        for (; x < w; x++) {
            uint32_t v = s[x];
            d[x] = (v & 0xFF00FF00u) | ((v & 0xFF) << 16) | ((v >> 16) & 0xFF);
        }
    }
}

/* Convert between the guest layout and the ES layout for one surface. to_gl = 1 converts
 * guest -> GL (upload), to_gl = 0 converts GL -> guest (readback). Returns a shared scratch
 * buffer (caller does not free), or NULL if no conversion is needed. Source rows are row_len
 * pixels apart (0 = packed w); the result is always packed w*h. */
static uint8_t *gles_convert(const Fmt *f, const void *src, uint32_t w, uint32_t h, uint32_t row_len, int to_gl) {
    if (!row_len) row_len = w;
    uint32_t n = w * h;
    int slot = to_gl ? 0 : 1;
    switch (f->fmt) {
    case FMT_A8R8G8B8: case FMT_X8R8G8B8: {
        uint32_t *out = conv_buf(slot, 4u * n);
        if (!out) return NULL;
        swap_rb_rows(out, (const uint32_t *)src, w, h, w, row_len);
        return (uint8_t *)out;
    }
    case FMT_X1R5G5B5: case FMT_A1R5G5B5: {
        uint16_t *out = conv_buf(slot, 2u * n);
        if (!out) return NULL;
        const uint16_t *in = src;
        for (uint32_t y = 0; y < h; y++) {
            const uint16_t *s = in + y * row_len;
            uint16_t *d = out + y * w;
            uint32_t x = 0;
            if (to_gl) {
#if defined(__aarch64__) || defined(_M_ARM64)
                for (; x + 8 <= w; x += 8) {
                    uint16x8_t v = vld1q_u16(s + x);
                    vst1q_u16(d + x, vorrq_u16(vshlq_n_u16(v, 1), vshrq_n_u16(v, 15)));
                }
#endif
                for (; x < w; x++) {
                    uint16_t v = s[x];
                    d[x] = (uint16_t)((v << 1) | (v >> 15));
                }
            } else {
                for (; x < w; x++) {
                    uint16_t v = s[x];
                    d[x] = (uint16_t)(((v & 1) << 15) | ((v >> 11 & 31) << 10) | ((v >> 6 & 31) << 5) | ((v >> 1 & 31)));
                }
            }
        }
        return (uint8_t *)out;
    }
    case FMT_A4R4G4B4: case FMT_X4R4G4B4: {
        uint16_t *out = conv_buf(slot, 2u * n);
        if (!out) return NULL;
        const uint16_t *in = src;
        for (uint32_t y = 0; y < h; y++) {
            const uint16_t *s = in + y * row_len;
            uint16_t *d = out + y * w;
            uint32_t x = 0;
            if (to_gl) {
#if defined(__aarch64__) || defined(_M_ARM64)
                for (; x + 8 <= w; x += 8) {
                    uint16x8_t v = vld1q_u16(s + x);
                    vst1q_u16(d + x, vorrq_u16(vshlq_n_u16(v, 4), vshrq_n_u16(v, 12)));
                }
#endif
                for (; x < w; x++) {
                    uint16_t v = s[x];
                    d[x] = (uint16_t)((v << 4) | (v >> 12));
                }
            } else {
                for (; x < w; x++) {
                    uint16_t v = s[x];
                    d[x] = (uint16_t)(((v & 15) << 12) | ((v >> 12 & 15) << 8) | ((v >> 8 & 15) << 4) | ((v >> 4 & 15)));
                }
            }
        }
        return (uint8_t *)out;
    }
    default: return NULL;
    }
}
#endif

/* ---- objects ---- */
static uint32_t vt_tex, vt_cube, vt_surf, vt_vb, vt_ib;

static Res *new_res(int kind, uint32_t vtable) {
    uint32_t slot = 0;
    for (uint32_t i = 0; i < (1u << 16) && !slot; i++) {
        uint32_t s = (next_slot + i) & 0xFFFF;
        if (s && !g_d3d_res_table[s]) slot = s;
    }
    if (!slot) rt_fatal("too many D3D resources");
    next_slot = slot + 1;
    Res *r = calloc(1, sizeof *r);
    r->kind = kind;
    r->refs = 1;
    r->obj = com_new(vtable, 16);
    MEM32(r->obj + 4) = slot;
    g_d3d_res_table[slot] = r;
    return r;
}

/* Pool of pre-attached FBOs keyed by (rt, ds, target, levels) so Mali-G31 does not
 * re-validate attachments or flush tile lists on every render-target switch. */
#define FBO_POOL_MAX 32
typedef struct {
    GLuint fbo, rt, ds;
    GLenum target;
    int rt_level, ds_level;
    uint32_t last_used;
} FboEntry;
static FboEntry fbo_pool[FBO_POOL_MAX];
static uint32_t fbo_lru_tick;
static GLuint scratch_fbo[2], scratch_tex[2];
static int scratch_lvl[2];

static void delete_texture(GLuint tex) {
    glDeleteTextures(1, &tex);
    gls_texture_deleted(tex);  /* GL drops a deleted texture from every unit and the bound framebuffer */
    for (int i = 0; i < FBO_POOL_MAX; i++)
        if (fbo_pool[i].rt == tex || fbo_pool[i].ds == tex) {
            fbo_pool[i].rt = 0;
            fbo_pool[i].ds = 0;
        }
    if (scratch_tex[0] == tex) scratch_tex[0] = 0;
    if (scratch_tex[1] == tex) scratch_tex[1] = 0;
    res_targets_forget();
}

void res_free_gl(Res *r) {
    if (r->tex && !r->parent) delete_texture(r->tex);
    if (r->buf) { glDeleteBuffers(1, &r->buf); gls_buffer_deleted(r->buf); }
    if (r->mem) gfree(r->mem);
    free(r->etc2);
    free(r->r_shadow);
    for (int f = 0; f < 6; f++)
        for (int l = 0; l < 14; l++)
            if (r->surf[f][l]) res_free_gl(res_of(r->surf[f][l]));
    g_d3d_res_table[MEM32(r->obj + 4)] = NULL;
    gfree(r->obj);
    free(r);
}

void res_addref(uint32_t obj) {
    Res *r = res_of(obj);
    if (!r) return;
    if (r->parent) r = r->parent;  /* a texture level shares its texture's count */
    r->refs++;
}
void res_release(uint32_t obj) {
    Res *r = res_of(obj);
    if (!r) return;
    if (r->parent) r = r->parent;
    /* Fase 4B: defer GL resource deletion to the render thread when MT is active. */
    if (--r->refs == 0) {
        if (d3d8_mt_active()) d3d8_mt_queue_free_res(r);
        else res_free_gl(r);
    }
}

uint32_t res_surface(uint32_t w, uint32_t h, uint32_t fmt, int is_rt, int is_depth) {
    Res *r = new_res(RES_SURFACE, vt_surf);
    r->fmt = fmt;
    r->w = w;
    r->h = h;
    r->is_rt = is_rt;
    r->is_depth = is_depth || is_depth_fmt(fmt);
    level_size(fmt_info(fmt), w, h, &r->pitch, &r->size);
    if (!r->is_rt && !r->is_depth) r->mem = galloc(r->size);  /* image surfaces live in guest memory only */
    return r->obj;
}

uint32_t res_texture(uint32_t w, uint32_t h, uint32_t levels, uint32_t usage, uint32_t fmt, uint32_t pool, int cube) {
    Res *t = new_res(cube ? RES_CUBE : RES_TEXTURE, cube ? vt_cube : vt_tex);
    uint32_t max = 1;
    while ((w >> max) || (h >> max)) max++;
    if (!levels || levels > max) levels = max;
    if (levels > 14) levels = 14;
    *t = (Res){t->kind, t->obj, 1, fmt, usage, pool, w, h, levels};
    t->is_rt = usage & 1;
    t->is_depth = (usage & 2) || is_depth_fmt(fmt);
    const Fmt *f = fmt_info(fmt);
    for (int face = 0; face < (cube ? 6 : 1); face++)
        for (uint32_t l = 0; l < levels; l++) {
            Res *s = new_res(RES_SURFACE, vt_surf);
            s->fmt = fmt;
            s->w = w >> l ? w >> l : 1;
            s->h = h >> l ? h >> l : 1;
            s->parent = t;
            s->level = l;
            s->face = face;
            s->is_rt = t->is_rt;
            s->is_depth = t->is_depth;
            level_size(f, s->w, s->h, &s->pitch, &s->size);
            if (!s->is_rt && !s->is_depth) s->mem = galloc(s->size);
            t->surf[face][l] = s->obj;
        }
    return t->obj;
}

uint32_t res_buffer(int kind, uint32_t size, uint32_t usage, uint32_t fmt_or_fvf, uint32_t pool) {
    Res *b = new_res(kind, kind == RES_VB ? vt_vb : vt_ib);
    b->size = size;
    b->usage = usage;
    b->fmt = fmt_or_fvf;
    b->pool = pool;
    b->mem = galloc(size);
    b->dirty = 1;
    g_buf_mod_gen++;
    return b->obj;
}

/* ---- GL side ---- */

static GLenum face_target(Res *t, int face) {
    return t->kind == RES_CUBE ? GL_TEXTURE_CUBE_MAP_POSITIVE_X + face : GL_TEXTURE_2D;
}

/* Smaller render targets can share the screen-sized depth buffer. Scale both attachments in the
 * same coordinate space so the depth buffer still covers the whole color target after scaling. */
int res_scaled(const Res *t) {
    return rt_scale != 1 && (t->is_rt || t->is_depth) && t->kind != RES_CUBE &&
           t->w <= dev->bb_w && t->h <= dev->bb_h;
}

/* Creates the GL texture of a texture or standalone surface, with every level allocated. A render-scaled
 * target made for another scale is remade (its contents are lost: the game redraws them). */
static void gl_ensure(Res *t) {
    float want = res_scaled(t) ? rt_scale : 1;
    if (t->tex && t->tex_scale == want) return;
    if (t->tex) delete_texture(t->tex);
    t->tex_scale = want;
    t->tw = want == 1 ? t->w : (uint32_t)(scaled_px(t->w, want) > 0 ? scaled_px(t->w, want) : 1);
    t->th = want == 1 ? t->h : (uint32_t)(scaled_px(t->h, want) > 0 ? scaled_px(t->h, want) : 1);
    const Fmt *f = fmt_info(t->fmt);
    GLenum target = t->kind == RES_CUBE ? GL_TEXTURE_CUBE_MAP : GL_TEXTURE_2D;
    glGenTextures(1, &t->tex);
    gls_bind_texture(0, target, t->tex);
    if (dev) dev->tex_dirty_mask |= 1u;
    uint32_t levels = t->kind == RES_SURFACE ? 1 : t->levels;
#ifdef SH2_GLES
    Res *s0 = t->kind == RES_TEXTURE ? res_of(t->surf[0][0]) : NULL;
    int mutable_etc2 = bgra_etc2_eligible(t, s0) && etc2_mode();
    uint32_t alloc_levels = levels;
    if (!mutable_etc2 && auto_mip_eligible(t, f)) {
        uint32_t m = 1;
        while ((t->tw >> m) || (t->th >> m)) m++;
        alloc_levels = m;
    }
    glTexParameteri(target, GL_TEXTURE_MAX_LEVEL, alloc_levels - 1);
#else
    uint32_t alloc_levels = levels;
    glTexParameteri(target, GL_TEXTURE_MAX_LEVEL, levels - 1);
#endif
#ifdef SH2_GLES
    {
        static const GLint bgra_swz[2][4] = {
            {GL_BLUE, GL_GREEN, GL_RED, GL_ALPHA},
            {GL_BLUE, GL_GREEN, GL_RED, GL_ONE},
        };
        const GLint *swz = (!t->is_rt && (t->fmt == FMT_A8R8G8B8 || t->fmt == FMT_X8R8G8B8))
                           ? bgra_swz[t->fmt == FMT_X8R8G8B8] : f->swz;
        glTexParameteri(target, GL_TEXTURE_SWIZZLE_R, swz[0]);
        glTexParameteri(target, GL_TEXTURE_SWIZZLE_G, swz[1]);
        glTexParameteri(target, GL_TEXTURE_SWIZZLE_B, swz[2]);
        glTexParameteri(target, GL_TEXTURE_SWIZZLE_A, swz[3]);
    }
#else
    glTexParameteriv(target, GL_TEXTURE_SWIZZLE_RGBA, f->swz);
#endif
    /* Fresh GL storage is RGBA8 on every level (DXT included); uploads that
     * transcode to ETC2 re-allocate their level and record it in glfmt. */
    t->glfmt = 0;
    for (int face = 0; face < (t->kind == RES_CUBE ? 6 : 1); face++)
        for (uint32_t l = 0; l < levels; l++) {
            Res *s = res_of(t->surf[face][l]);
            if (s) { s->glfmt = 0; s->gl_hash_valid = 0; }
        }
#ifdef SH2_GLES
    if (p_glTexStorage2D && (t->is_depth || (!f->block && !mutable_etc2))) {
        glTexStorage2D(target, (GLsizei)alloc_levels, t->is_depth ? GL_DEPTH24_STENCIL8 : f->ifmt, (GLsizei)t->tw, (GLsizei)t->th);
    } else {
#else
    if (p_glTexStorage2D && (t->is_depth || !f->block)) {
        glTexStorage2D(target, (GLsizei)alloc_levels, t->is_depth ? GL_DEPTH24_STENCIL8 : f->ifmt, (GLsizei)t->tw, (GLsizei)t->th);
    } else {
#endif
        for (int face = 0; face < (t->kind == RES_CUBE ? 6 : 1); face++)
            for (uint32_t l = 0; l < levels; l++) {
                uint32_t w = t->tw >> l ? t->tw >> l : 1, h = t->th >> l ? t->th >> l : 1, pitch, size;
                if (t->is_depth)
                    glTexImage2D(face_target(t, face), l, GL_DEPTH24_STENCIL8, w, h, 0, GL_DEPTH_STENCIL,
                                 GL_UNSIGNED_INT_24_8, NULL);
                else if (f->block) {
#ifdef SH2_GLES
                    if (!s3tc_ok())
                        glTexImage2D(face_target(t, face), l, GL_RGBA8, w, h, 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
                    else {
                        level_size(f, w, h, &pitch, &size);
                        glCompressedTexImage2D(face_target(t, face), l, f->ifmt, w, h, 0, size, NULL);
                    }
#else
                    level_size(f, w, h, &pitch, &size);
                    glCompressedTexImage2D(face_target(t, face), l, f->ifmt, w, h, 0, size, NULL);
#endif
                } else {
#ifdef SH2_GLES
                    /* GL_BGRA and the _REV types are not valid upload formats in ES: allocate
                     * with the mapped format/type (NULL data, but the pair must still be valid). */
                    GLenum gfmt = f->gfmt, type = f->type;
                    int convert = 0;
                    gles_fmt(f, &gfmt, &type, &convert);
                    glTexImage2D(face_target(t, face), l, f->ifmt, w, h, 0, gfmt, type, NULL);
#else
                    glTexImage2D(face_target(t, face), l, f->ifmt, w, h, 0, f->gfmt, f->type, NULL);
#endif
                }
            }
    }
}

static GLuint surface_tex(Res *s) { if (s->parent) { gl_ensure(s->parent); return s->parent->tex; } gl_ensure(s); return s->tex; }

/* The GL size of a surface's level. */
static void gl_level_size(Res *s, uint32_t *w, uint32_t *h) {
    Res *t = s->parent ? s->parent : s;
    *w = t->tw >> s->level ? t->tw >> s->level : 1;
    *h = t->th >> s->level ? t->th >> s->level : 1;
}

void res_scale_factors(Res *s, float *sx, float *sy) {
    uint32_t w, h;
    surface_tex(s);
    gl_level_size(s, &w, &h);
    *sx = w == s->w ? 1 : (float)w / s->w;
    *sy = h == s->h ? 1 : (float)h / s->h;
}

/* ---- copies ----
 * Two scratch framebuffers (read and draw) made once, and a texture of the game's size that anything
 * crossing between a render-scaled target and guest memory goes through. */
static void scratch_bind(int draw, GLuint tex, int level) {
    if (!scratch_fbo[0]) glGenFramebuffers(2, scratch_fbo);
    GLenum target = draw ? GL_DRAW_FRAMEBUFFER : GL_READ_FRAMEBUFFER;
    gls_bind_framebuffer(target, scratch_fbo[draw]);
    if (scratch_tex[draw] != tex || scratch_lvl[draw] != level) {
        glFramebufferTexture2D(target, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, tex, level);
        scratch_tex[draw] = tex;
        scratch_lvl[draw] = level;
    }
}
static void blit_ex(GLuint src, int sl, const int *sr, GLuint dst, int dl, const int *dr, GLenum filter, int full_dst) {  /* rects x0 y0 x1 y1 */
    scratch_bind(0, src, sl);
    scratch_bind(1, dst, dl);
    gls_enable(GL_SCISSOR_TEST, 0);
#ifdef SH2_GLES
    if (full_dst && p_glInvalidateFramebuffer) {
        static const GLenum c0 = GL_COLOR_ATTACHMENT0;
        glInvalidateFramebuffer(GL_DRAW_FRAMEBUFFER, 1, &c0);
    }
#endif
    glBlitFramebuffer(sr[0], sr[1], sr[2], sr[3], dr[0], dr[1], dr[2], dr[3], GL_COLOR_BUFFER_BIT, filter);
}
static void blit(GLuint src, int sl, const int *sr, GLuint dst, int dl, const int *dr, GLenum filter) {
    blit_ex(src, sl, sr, dst, dl, dr, filter, 0);
}
static GLuint tmp_tex;
static uint32_t tmp_w, tmp_h;
static GLuint tmp_texture(uint32_t w, uint32_t h) {
    if (!tmp_tex || tmp_w != w || tmp_h != h) {
        if (tmp_tex) delete_texture(tmp_tex);
        glGenTextures(1, &tmp_tex);
        gls_bind_texture(0, GL_TEXTURE_2D, tmp_tex);
        if (dev) dev->tex_dirty_mask |= 1u;
        if (p_glTexStorage2D) glTexStorage2D(GL_TEXTURE_2D, 1, GL_RGBA8, (GLsizei)w, (GLsizei)h);
        else glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, w, h, 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        tmp_w = w;
        tmp_h = h;
    }
    return tmp_tex;
}
static void scale_rect(int *r, float sx, float sy) {
    r[0] = scaled_px(r[0], sx); r[1] = scaled_px(r[1], sy); r[2] = scaled_px(r[2], sx); r[3] = scaled_px(r[3], sy);
}

/* Writes pixels (rows of row_len pixels) into a rectangle of a render target, scaling them in when the
 * target is render-scaled. */
static void upload_rt(Res *dst, int dx, int dy, int w, int h, const Fmt *f, const void *px, int row_len) {
    GLuint tex = surface_tex(dst);
    float sx, sy;
    res_scale_factors(dst, &sx, &sy);
    GLenum gfmt = f->gfmt, type = f->type;
#ifdef SH2_GLES
    /* Convert the guest pixels to the ES layout first (the converted buffer is packed). */
    int convert = 0;
    gles_fmt(f, &gfmt, &type, &convert);
    if (convert) { px = gles_convert(f, px, w, h, row_len, 1); row_len = 0; }
#endif
    glPixelStorei(GL_UNPACK_ROW_LENGTH, row_len);
    glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
    if (sx == 1 && sy == 1) {
        gls_bind_texture(0, GL_TEXTURE_2D, tex);
        if (dev) dev->tex_dirty_mask |= 1u;
        glTexSubImage2D(GL_TEXTURE_2D, dst->level, dx, dy, w, h, gfmt, type, px);
    } else {
        GLuint tmp = tmp_texture(dst->w, dst->h);
        gls_bind_texture(0, GL_TEXTURE_2D, tmp);
        if (dev) dev->tex_dirty_mask |= 1u;
        glTexSubImage2D(GL_TEXTURE_2D, 0, dx, dy, w, h, gfmt, type, px);
        int sr[4] = {dx, dy, dx + w, dy + h}, dr[4] = {dx, dy, dx + w, dy + h};
        scale_rect(dr, sx, sy);
        blit(tmp, 0, sr, tex, dst->level, dr, GL_LINEAR);
        res_bind_targets();
    }
#ifdef SH2_GLES  /* gl_pixel_bytes is GLES-only; the diagnostic targets the handheld build */
    sh2_up_tex((uint64_t)h * (uint32_t)(row_len ? row_len : w) * gl_pixel_bytes(gfmt, type));
#endif
    glPixelStorei(GL_UNPACK_ROW_LENGTH, 0);
}

/* Uploads one level from src_mem (guest copy or command-buffer snapshot). */
static void upload_level_from(Res *t, Res *s, const void *src_mem) {
    const Fmt *f = fmt_info(s->fmt);
    GLenum target = face_target(t, s->face);
    s->dirty = 0;
    if (t->is_rt && !f->block && s->fmt != FMT_P8) { upload_rt(s, 0, 0, s->w, s->h, f, src_mem, 0); return; }
    uint64_t h64 = 0;
    if (src_mem && s->size) {
        h64 = tex_fast_hash64(s->fmt, s->w, s->h, src_mem, s->size);
        if (s->fmt == FMT_P8)
            h64 ^= tex_fast_hash64(FMT_P8, 256, 1, (const uint8_t *)dev->palette[dev->cur_palette], 1024);
        if (s->gl_hash_valid && s->gl_hash == h64) return;
    }
    gls_bind_texture(0, t->kind == RES_CUBE ? GL_TEXTURE_CUBE_MAP : GL_TEXTURE_2D, t->tex);
    if (dev) dev->tex_dirty_mask |= 1u;
    glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
    if (f->block) {
#ifdef SH2_GLES
        if (!s3tc_ok()) {
            if (!t->is_rt && !s->etc2_bad && etc2_mode()) {
                if (s->etc2_encodes > 3) {  /* dynamic texture: stop re-encoding, stay on RGBA8 */
                    s->etc2_bad = 1;
                    free(s->etc2); s->etc2 = NULL; s->etc2_size = 0;
                } else if (!s->etc2 || !s->gl_hash_valid || s->gl_hash != h64)
                    etc2_transcode_from(s, 0, src_mem);  /* uses deterministic etc_hash64 for disk cache compatibility */
            }
            if (s->etc2) {
                GLenum ifmt = s->etc2_rgba ? GL_COMPRESSED_RGBA8_ETC2_EAC : GL_COMPRESSED_RGB8_ETC2;
                int want = s->etc2_rgba ? 5 : 4;
                if (s->glfmt == want)
                    glCompressedTexSubImage2D(target, s->level, 0, 0, s->w, s->h, ifmt, s->etc2_size, s->etc2);
                else {
                    glCompressedTexImage2D(target, s->level, ifmt, s->w, s->h, 0, s->etc2_size, s->etc2);
                    s->glfmt = want;
                }
                sh2_up_tex(s->etc2_size);
            } else {
                uint8_t *rgba = conv_buf(0, 4u * s->w * s->h);
                if (rgba) {
                    dxt_to_rgba(s->fmt, src_mem, rgba, s->w, s->h);
                    if (s->glfmt == 0)
                        glTexSubImage2D(target, s->level, 0, 0, s->w, s->h, GL_RGBA, GL_UNSIGNED_BYTE, rgba);
                    else {
                        glTexImage2D(target, s->level, GL_RGBA8, s->w, s->h, 0, GL_RGBA, GL_UNSIGNED_BYTE, rgba);
                        s->glfmt = 0;
                    }
                    sh2_up_tex(4u * s->w * s->h);
                }
            }
        } else {
            glCompressedTexSubImage2D(target, s->level, 0, 0, s->w, s->h, f->ifmt, s->size, src_mem);
            sh2_up_tex(s->size);
        }
#else
        glCompressedTexSubImage2D(target, s->level, 0, 0, s->w, s->h, f->ifmt, s->size, src_mem);
        sh2_up_tex(s->size);
#endif
    }
    else if (s->fmt == FMT_P8) {
        uint32_t *rgba = conv_buf(0, 4u * s->w * s->h);
        if (rgba) {
            const uint8_t *src = src_mem;
            const uint32_t *pal = dev->palette[dev->cur_palette];  /* PALETTEENTRY is R,G,B,flags in memory */
            for (uint32_t i = 0; i < s->w * s->h; i++) rgba[i] = pal[src[i]] | 0xFF000000u;
            glTexSubImage2D(target, s->level, 0, 0, s->w, s->h, GL_RGBA, GL_UNSIGNED_BYTE, rgba);
            sh2_up_tex(4u * s->w * s->h);
        }
    } else {
#ifdef SH2_GLES
        if (!t->is_rt && (s->fmt == FMT_A8R8G8B8 || s->fmt == FMT_X8R8G8B8)) {
            int can_etc2 = bgra_etc2_eligible(t, s) && etc2_mode();
            if (can_etc2 && !s->etc2_bad) {
                if (s->etc2_encodes > 3) {
                    s->etc2_bad = 1;
                    free(s->etc2); s->etc2 = NULL; s->etc2_size = 0;
                } else if (!s->etc2 || !s->gl_hash_valid || s->gl_hash != h64) {
                    etc2_transcode_from(s, 0, src_mem);
                }
            }
            if (s->etc2) {
                GLenum ifmt = s->etc2_rgba ? GL_COMPRESSED_RGBA8_ETC2_EAC : GL_COMPRESSED_RGB8_ETC2;
                int want = s->etc2_rgba ? 5 : 4;
                if (s->glfmt == want) {
                    glCompressedTexSubImage2D(target, s->level, 0, 0, s->w, s->h, ifmt, s->etc2_size, s->etc2);
                } else {
                    if (s->glfmt == 0 && s->level == 0) {
                        glTexParameteri(target, GL_TEXTURE_SWIZZLE_R, GL_RED);
                        glTexParameteri(target, GL_TEXTURE_SWIZZLE_B, GL_BLUE);
                    }
                    glCompressedTexImage2D(target, s->level, ifmt, s->w, s->h, 0, s->etc2_size, s->etc2);
                    s->glfmt = want;
                }
                sh2_up_tex(s->etc2_size);
            } else {
                if (s->glfmt != 0) {
                    if (s->level == 0) {
                        glTexParameteri(target, GL_TEXTURE_SWIZZLE_R, GL_BLUE);
                        glTexParameteri(target, GL_TEXTURE_SWIZZLE_B, GL_RED);
                    }
                    glTexImage2D(target, s->level, GL_RGBA8, s->w, s->h, 0, GL_RGBA, GL_UNSIGNED_BYTE, src_mem);
                    s->glfmt = 0;
                } else {
                    /* Hardware texture swizzle handles BGRA channel order with zero CPU copy. */
                    glTexSubImage2D(target, s->level, 0, 0, s->w, s->h, GL_RGBA, GL_UNSIGNED_BYTE, src_mem);
                }
                if (!can_etc2 && s->level == 0 && auto_mip_eligible(t, f)) glGenerateMipmap(target);
                sh2_up_tex((uint64_t)s->w * s->h * 4u);
            }
        } else {
            /* Convert the guest pixels to the ES layout (GL_BGRA / _REV are not valid here). */
            GLenum gfmt = f->gfmt, type = f->type;
            int convert = 0;
            gles_fmt(f, &gfmt, &type, &convert);
            if (convert) {
                uint8_t *px = gles_convert(f, src_mem, s->w, s->h, 0, 1);
                glTexSubImage2D(target, s->level, 0, 0, s->w, s->h, gfmt, type, px);
            } else {
                glTexSubImage2D(target, s->level, 0, 0, s->w, s->h, gfmt, type, src_mem);
            }
            if (s->level == 0 && auto_mip_eligible(t, f)) glGenerateMipmap(target);
            sh2_up_tex((uint64_t)s->w * s->h * gl_pixel_bytes(gfmt, type));
        }
#else
        glTexSubImage2D(target, s->level, 0, 0, s->w, s->h, f->gfmt, f->type, src_mem);
#endif
    }
    if (h64) { s->gl_hash = h64; s->gl_hash_valid = 1; }
}

static void upload_level(Res *t, Res *s) { upload_level_from(t, s, GPTR(s->mem)); }

int res_is_block_fmt(uint32_t fmt) { return fmt_info(fmt)->block != 0; }
void res_ensure_gl(Res *t) { gl_ensure(t); }
void res_upload_level_data(Res *t, Res *s, const void *data) {
    gl_ensure(t);
    upload_level_from(t, s, data);
}

void res_upload_dirty(Res *t) {
    gl_ensure(t);
    if (!t->dirty) return;
    t->dirty = 0;
    for (int face = 0; face < (t->kind == RES_CUBE ? 6 : 1); face++)
        for (uint32_t l = 0; l < t->levels; l++) {
            Res *s = res_of(t->surf[face][l]);
            if (s->dirty) upload_level(t, s);
        }
}

static void mark_dirty(Res *s) {
    s->dirty = 1;
    if (s->parent) s->parent->dirty = 1;
    g_tex_dirty_gen++;
    g_tex_content_gen++;
    g_tex_mt_gen++;
}

/* dev->fbo's attachments are only changed when the targets change: attaching and validating a
 * framebuffer is not cheap, and the game switches targets several times a frame. */
static struct { GLuint rt, ds; GLenum target; int rt_level, ds_level, valid; } attached;
void res_targets_forget(void) { attached.valid = 0; }

void res_bind_targets(void) {
    Res *rt = res_of(dev->rt), *ds = res_of(dev->ds);
    GLuint rtex = surface_tex(rt), dtex = ds ? surface_tex(ds) : 0;
    GLenum target = rt->parent ? face_target(rt->parent, rt->face) : GL_TEXTURE_2D;
    int dlevel = ds ? ds->level : 0;
    if (attached.valid && attached.rt == rtex && attached.target == target && attached.rt_level == rt->level &&
        attached.ds == dtex && attached.ds_level == dlevel) {
        gls_bind_framebuffer(GL_FRAMEBUFFER, dev->fbo);
        return;
    }
#ifdef SH2_GLES
    if (attached.valid && dev->fbo && attached.ds && attached.ds != dtex && p_glInvalidateFramebuffer) {
        static const GLenum ds_att[2] = {GL_DEPTH_ATTACHMENT, GL_STENCIL_ATTACHMENT};
        gls_bind_framebuffer(GL_FRAMEBUFFER, dev->fbo);
        glInvalidateFramebuffer(GL_FRAMEBUFFER, 2, ds_att);
    }
#endif
    if (!fbo_pool[0].fbo && dev->fbo) fbo_pool[0].fbo = dev->fbo;
    FboEntry *hit = NULL, *victim = &fbo_pool[0];
    for (int i = 0; i < FBO_POOL_MAX; i++) {
        FboEntry *e = &fbo_pool[i];
        if (e->fbo && e->rt == rtex && e->target == target && e->rt_level == rt->level &&
            e->ds == dtex && e->ds_level == dlevel) {
            hit = e;
            break;
        }
        if (!e->rt && !e->ds) {
            if (victim->rt || victim->ds || (!victim->fbo && e->fbo)) victim = e;
        } else if ((victim->rt || victim->ds) && e->last_used < victim->last_used) {
            victim = e;
        }
    }
    if (hit) {
        hit->last_used = ++fbo_lru_tick;
        dev->fbo = hit->fbo;
        gls_bind_framebuffer(GL_FRAMEBUFFER, dev->fbo);
    } else {
        if (!victim->fbo) glGenFramebuffers(1, &victim->fbo);
        dev->fbo = victim->fbo;
        gls_bind_framebuffer(GL_FRAMEBUFFER, dev->fbo);
        glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, target, rtex, rt->level);
        glFramebufferTexture2D(GL_FRAMEBUFFER, GL_DEPTH_STENCIL_ATTACHMENT, GL_TEXTURE_2D, dtex, dlevel);
        victim->rt = rtex;
        victim->ds = dtex;
        victim->target = target;
        victim->rt_level = rt->level;
        victim->ds_level = dlevel;
        victim->last_used = ++fbo_lru_tick;
    }
    attached.rt = rtex; attached.ds = dtex; attached.target = target; attached.rt_level = rt->level;
    attached.ds_level = dlevel; attached.valid = 1;
#ifndef NDEBUG
    GLenum st = glCheckFramebufferStatus(GL_FRAMEBUFFER);
    if (st != GL_FRAMEBUFFER_COMPLETE) rt_log("framebuffer incomplete: %04X (rt %ux%u fmt %u)", st, rt->w, rt->h, rt->fmt);
#endif
}

/* Reads a render target back into the surface's guest copy, for locks of rendered images. A render-scaled
 * one is scaled to the game's size first. */
static void readback(Res *s) {
    const Fmt *f = fmt_info(s->fmt);
    if (!s->mem) s->mem = galloc(s->size);
    GLuint tex = surface_tex(s);
    int level = s->level;
    uint32_t tw, th;
    gl_level_size(s, &tw, &th);
    if (tw != s->w || th != s->h) {
        int sr[4] = {0, 0, (int)tw, (int)th}, dr[4] = {0, 0, (int)s->w, (int)s->h};
        tex = tmp_texture(s->w, s->h);
        blit_ex(surface_tex(s), s->level, sr, tex, 0, dr, GL_LINEAR, 1);
        level = 0;
    }
    scratch_bind(0, tex, level);
    glPixelStorei(GL_PACK_ALIGNMENT, 1);
#ifdef SH2_GLES
    /* Read with the mapped format/type, then convert back to the guest layout. */
    {
        GLenum gfmt = f->gfmt, type = f->type;
        int convert = 0;
        gles_fmt(f, &gfmt, &type, &convert);
        if (convert) {
            static uint8_t *rb_px;
            static size_t rb_px_cap;
            size_t need = (size_t)s->w * s->h * f->bpp;
            if (need > rb_px_cap) {
                uint8_t *p = realloc(rb_px, need);
                if (p) { rb_px = p; rb_px_cap = need; }
            }
            glReadPixels(0, 0, s->w, s->h, gfmt, type, rb_px);
            uint8_t *back = gles_convert(f, rb_px, s->w, s->h, 0, 0);
            memcpy(GPTR(s->mem), back, need);
        } else {
            glReadPixels(0, 0, s->w, s->h, gfmt, type, GPTR(s->mem));
        }
    }
#else
    glReadPixels(0, 0, s->w, s->h, f->gfmt, f->type, GPTR(s->mem));
#endif
    res_bind_targets();
}

/* The last presented frame. Direct3D's front buffer is what was last shown, not the back buffer the game has
 * already cleared for the next frame; the game uses it for the transition cross-fades and the save thumbnail. */
static GLuint front_tex, front_fbo;
static uint32_t front_w, front_h;

GLuint res_swap_front(void) {  /* called by Present: ping-pong swaps backbuffer and front_tex with zero copy */
    Res *bb = res_of(dev->backbuffer);
    if (!bb) return 0;
    GLuint bb_tex = surface_tex(bb);
    if (!front_tex || front_w != bb->tw || front_h != bb->th) {
        if (front_tex) { delete_texture(front_tex); if (front_fbo) { glDeleteFramebuffers(1, &front_fbo); front_fbo = 0; } }
        front_w = bb->tw;
        front_h = bb->th;
        glGenTextures(1, &front_tex);
        gls_bind_texture(0, GL_TEXTURE_2D, front_tex);
        if (dev) dev->tex_dirty_mask |= 1u;
        if (p_glTexStorage2D) glTexStorage2D(GL_TEXTURE_2D, 1, GL_RGBA8, (GLsizei)front_w, (GLsizei)front_h);
        else glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, front_w, front_h, 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    }
    static int force_blit = -1;
    if (force_blit < 0) {
        const char *e = getenv("SH2_FRONT_BLIT");
        force_blit = (e && e[0] == '1') ? 1 : 0;
    }
    if (force_blit) {
        if (!front_fbo) {
            glGenFramebuffers(1, &front_fbo);
            gls_bind_framebuffer(GL_DRAW_FRAMEBUFFER, front_fbo);
            glFramebufferTexture2D(GL_DRAW_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, front_tex, 0);
        } else {
            gls_bind_framebuffer(GL_DRAW_FRAMEBUFFER, front_fbo);
        }
        scratch_bind(0, bb_tex, 0);
        glBlitFramebuffer(0, 0, front_w, front_h, 0, 0, front_w, front_h, GL_COLOR_BUFFER_BIT, GL_NEAREST);
        gls_bind_framebuffer(GL_DRAW_FRAMEBUFFER, 0);
        return bb_tex;
    }
    bb->tex = front_tex;
    front_tex = bb_tex;
    res_targets_forget();
    return bb_tex;
}

/* GetFrontBuffer: the last presented image into an A8R8G8B8 image surface. */
typedef struct { uint32_t dst_o, ret; } ReadFrontArgs;
static void res_read_front_gl(void *arg) {
    ReadFrontArgs *a = (ReadFrontArgs *)arg;
    Res *src = res_of(dev->backbuffer), *dst = res_of(a->dst_o);
    if (!dst || !dst->mem || dst->fmt != FMT_A8R8G8B8) { a->ret = D3DERR_INVALIDCALL; return; }
    /* the presented frame when there is one, else the back buffer */
    GLuint tex = front_tex && front_w == src->tw && front_h == src->th ? front_tex : surface_tex(src);
    if (src->tw != src->w || src->th != src->h) {  /* render-scaled: back to the game's size */
        int sr[4] = {0, 0, (int)src->tw, (int)src->th}, dr[4] = {0, 0, (int)src->w, (int)src->h};
        GLuint tmp = tmp_texture(src->w, src->h);
        blit_ex(tex, 0, sr, tmp, 0, dr, GL_LINEAR, 1);
        tex = tmp;
    }
    scratch_bind(0, tex, 0);
    glPixelStorei(GL_PACK_ALIGNMENT, 1);
    glPixelStorei(GL_PACK_ROW_LENGTH, dst->pitch / 4);
    GLenum fbst = glCheckFramebufferStatus(GL_READ_FRAMEBUFFER);
#ifdef SH2_GLES
    /* GL_BGRA is not a valid readback format in ES: read RGBA, then swap R<->B in place
     * (rows are dst->pitch/4 pixels apart, as set by GL_PACK_ROW_LENGTH above). */
    glReadPixels(0, 0, src->w < dst->w ? src->w : dst->w, src->h < dst->h ? src->h : dst->h, GL_RGBA,
                 GL_UNSIGNED_BYTE, GPTR(dst->mem));
    {
        uint32_t w = src->w < dst->w ? src->w : dst->w, h = src->h < dst->h ? src->h : dst->h;
        uint32_t *px = GPTR(dst->mem);
        swap_rb_rows(px, px, w, h, dst->pitch / 4, dst->pitch / 4);
    }
#else
    glReadPixels(0, 0, src->w < dst->w ? src->w : dst->w, src->h < dst->h ? src->h : dst->h, GL_BGRA,
                 GL_UNSIGNED_BYTE, GPTR(dst->mem));
#endif
    if (rt_trace) {   /* debugging: what the capture holds (grey transitions / thumbnails) */
        const uint8_t *px = GPTR(dst->mem);
        uint64_t sum[3] = {0, 0, 0};
        uint32_t n = 0;
        for (uint32_t i = 0; i + 3 < dst->size; i += 4 * 97) { sum[0] += px[i]; sum[1] += px[i + 1]; sum[2] += px[i + 2]; n++; }
#ifdef SH2_GLES
        rt_log("front buffer: src %ux%u fmt %u dst %ux%u pitch %u fb %04X avg R%u G%u B%u first %02X%02X%02X",
               src->w, src->h, src->fmt, dst->w, dst->h, dst->pitch, fbst,
               n ? (unsigned)(sum[0] / n) : 0, n ? (unsigned)(sum[1] / n) : 0, n ? (unsigned)(sum[2] / n) : 0, px[0], px[1], px[2]);
#else
        rt_log("front buffer: src %ux%u fmt %u dst %ux%u pitch %u fb %04X avg B%u G%u R%u first %02X%02X%02X",
               src->w, src->h, src->fmt, dst->w, dst->h, dst->pitch, fbst,
               n ? (unsigned)(sum[0] / n) : 0, n ? (unsigned)(sum[1] / n) : 0, n ? (unsigned)(sum[2] / n) : 0, px[0], px[1], px[2]);
#endif
    }
    glPixelStorei(GL_PACK_ROW_LENGTH, 0);
    for (uint32_t i = 0; i < dst->size; i += 4) *(uint8_t *)GPTR(dst->mem + i + 3) = 0xFF;
    mark_dirty(dst);
    res_bind_targets();
    a->ret = 0;
}
uint32_t res_read_front(uint32_t dst_o) {
    d3d8_mt_note_sync(1);
    ReadFrontArgs a = { dst_o, 0 };
    d3d8_mt_run(res_read_front_gl, &a);
    return a.ret;
}

void res_copy_rects_rt_gl(Res *src, Res *dst, uint32_t n, const int32_t *rects, const int32_t *points) {
    int32_t whole[4] = {0, 0, (int32_t)src->w, (int32_t)src->h};
    uint32_t cnt = n ? n : 1;
    for (uint32_t i = 0; i < cnt; i++) {
        const int32_t *r = (n && rects) ? rects + 4 * i : whole;
        int32_t dx = (n && points) ? points[2 * i] : r[0];
        int32_t dy = (n && points) ? points[2 * i + 1] : r[1];
        int w = r[2] - r[0], h = r[3] - r[1];
        float ssx, ssy, dsx, dsy;
        res_scale_factors(src, &ssx, &ssy);
        res_scale_factors(dst, &dsx, &dsy);
        int sr[4] = {r[0], r[1], r[2], r[3]}, dr[4] = {dx, dy, dx + w, dy + h};
        scale_rect(sr, ssx, ssy);
        scale_rect(dr, dsx, dsy);
        GLuint dtex = surface_tex(dst);
        uint32_t dtw, dth;
        gl_level_size(dst, &dtw, &dth);
        int full_dst = (dr[0] == 0 && dr[1] == 0 && dr[2] == (int)dtw && dr[3] == (int)dth);
        blit_ex(surface_tex(src), src->level, sr, dtex, dst->level, dr, GL_NEAREST, full_dst);
        res_bind_targets();
    }
}

typedef struct { Res *src, *dst; uint32_t rects, n, points; } CopyRectsArgs;
static void res_copy_rects_gl(void *arg) {
    CopyRectsArgs *a = (CopyRectsArgs *)arg;
    Res *src = a->src, *dst = a->dst;
    uint32_t rects = a->rects, n = a->n, points = a->points;
    int32_t whole[4] = {0, 0, (int32_t)src->w, (int32_t)src->h};
    if (!n) n = 1;
    for (uint32_t i = 0; i < n; i++) {
        const int32_t *r = rects ? (const int32_t *)GPTR(rects + 16 * i) : whole;  /* RECT l t r b */
        int32_t dx = points ? ((int32_t *)GPTR(points + 8 * i))[0] : r[0];
        int32_t dy = points ? ((int32_t *)GPTR(points + 8 * i))[1] : r[1];
        int w = r[2] - r[0], h = r[3] - r[1];
        if (src->is_rt && dst->is_rt) {  /* GPU to GPU, each side in its own scale */
            float ssx, ssy, dsx, dsy;
            res_scale_factors(src, &ssx, &ssy);
            res_scale_factors(dst, &dsx, &dsy);
            int sr[4] = {r[0], r[1], r[2], r[3]}, dr[4] = {dx, dy, dx + w, dy + h};
            scale_rect(sr, ssx, ssy);
            scale_rect(dr, dsx, dsy);
            GLuint dtex = surface_tex(dst);
            uint32_t dtw, dth;
            gl_level_size(dst, &dtw, &dth);
            int full_dst = (dr[0] == 0 && dr[1] == 0 && dr[2] == (int)dtw && dr[3] == (int)dth);
            blit_ex(surface_tex(src), src->level, sr, dtex, dst->level, dr, GL_NEAREST, full_dst);
            res_bind_targets();
            continue;
        }
        if (src->is_rt) readback(src);
        const Fmt *f = fmt_info(src->fmt);
        if (dst->mem) {  /* row copies between guest copies */
            int bpp = f->block ? f->block : f->bpp, div = f->block ? 4 : 1;
            for (int y = 0; y < h / div; y++)
                memcpy(GPTR(dst->mem + (dy / div + y) * dst->pitch + dx / div * bpp),
                       GPTR(src->mem + (r[1] / div + y) * src->pitch + r[0] / div * bpp), w / div * bpp);
            mark_dirty(dst);
        } else           /* guest copy into a render target */
            upload_rt(dst, dx, dy, w, h, f, GPTR(src->mem + r[1] * src->pitch + r[0] * f->bpp), src->w);
    }
}

uint32_t res_copy_rects(uint32_t src_o, uint32_t rects, uint32_t n, uint32_t dst_o, uint32_t points) {
    Res *src = res_of(src_o), *dst = res_of(dst_o);
    if (src->fmt != dst->fmt && !(src->is_rt && dst->is_rt)) return D3DERR_INVALIDCALL;
    if (src->is_rt && dst->is_rt && d3d8_mt_active()) {
        d3d8_mt_copy_rects_rt(src, dst, n, rects, points);
        return 0;
    }
    d3d8_mt_note_sync(2);
    CopyRectsArgs a = { src, dst, rects, n, points };
    d3d8_mt_run(res_copy_rects_gl, &a);
    return 0;
}

/* ---- COM methods ---- */

#define RES ((Res *)res_of(THIS))
METHOD(r_QueryInterface, 3) { return E_NOINTERFACE; }
METHOD(r_AddRef, 1) { res_addref(THIS); return RES->parent ? RES->parent->refs : RES->refs; }
METHOD(r_Release, 1) {
    Res *r = RES->parent ? RES->parent : RES;
    uint32_t left = r->refs - 1;
    res_release(THIS);
    return left;
}
METHOD(r_GetDevice, 2) { MEM32(ARG(1)) = dev->obj; return 0; }
METHOD(r_SetPrivateData, 5) { return 0; }
METHOD(r_GetPrivateData, 4) { return D3DERR_NOTAVAILABLE; }
METHOD(r_FreePrivateData, 2) { return 0; }
METHOD(r_SetPriority, 2) { return 0; }
METHOD(r_GetPriority, 1) { return 0; }
METHOD(r_PreLoad, 1) { return 0; }
METHOD(r_GetType, 1) {
    static const uint32_t type[] = {0, 3, 5, 1, 6, 7};
    return type[RES->kind];
}
METHOD(t_SetLOD, 2) { return 0; }
METHOD(t_GetLOD, 1) { return 0; }
METHOD(t_GetLevelCount, 1) { return RES->levels; }

static void surface_desc(Res *s, uint32_t d) {
    uint32_t usage = s->is_rt ? 1 : s->is_depth ? 2 : 0;
    uint32_t v[8] = {s->fmt, 1, usage, s->parent ? s->parent->pool : 0, s->size, 0, s->w, s->h};
    memcpy(GPTR(d), v, 32);
}
static Res *level_of(Res *t, int face, uint32_t l) { return l < t->levels ? res_of(t->surf[face][l]) : NULL; }

#define D3DLOCK_READONLY    0x0010u
#define D3DLOCK_NOOVERWRITE 0x1000u
#define D3DLOCK_DISCARD     0x2000u  /* contents outside the locked range are undefined */

static void readback_gl(void *arg) { readback((Res *)arg); }
static void upload_rt_gl(void *arg) {
    Res *s = (Res *)arg;
    upload_rt(s, 0, 0, s->w, s->h, fmt_info(s->fmt), GPTR(s->mem), 0);
}

static uint32_t lock_surface(Res *s, uint32_t locked, uint32_t rect, uint32_t flags) {
    if (!s) return D3DERR_INVALIDCALL;
    if (!s->mem) { d3d8_mt_note_sync(3); d3d8_mt_run(readback_gl, s); }
    uint32_t off = 0;
    if (rect) {
        const int32_t *r = GPTR(rect);
        const Fmt *f = fmt_info(s->fmt);
        off = f->block ? r[1] / 4 * s->pitch + r[0] / 4 * f->block : r[1] * s->pitch + r[0] * f->bpp;
    }
    s->lk_ro = (flags & D3DLOCK_READONLY) != 0;
    MEM32(locked) = s->pitch;
    MEM32(locked + 4) = s->mem + off;
    return 0;
}
static uint32_t unlock_surface(Res *s) {
    if (!s) return D3DERR_INVALIDCALL;
    if (s->lk_ro) { s->lk_ro = 0; return 0; }
    if (s->parent || !s->is_rt) mark_dirty(s);
    else { d3d8_mt_note_sync(4); d3d8_mt_run(upload_rt_gl, s); }  /* a locked render target: push the guest copy back */
    return 0;
}

METHOD(t_GetLevelDesc, 3) { Res *s = level_of(RES, 0, ARG(1)); if (!s) return D3DERR_INVALIDCALL; surface_desc(s, ARG(2)); return 0; }
METHOD(t_GetSurfaceLevel, 3) {
    Res *s = level_of(RES, 0, ARG(1));
    if (!s) return D3DERR_INVALIDCALL;
    res_addref(s->obj);
    MEM32(ARG(2)) = s->obj;
    return 0;
}
METHOD(t_LockRect, 5) { return lock_surface(level_of(RES, 0, ARG(1)), ARG(2), ARG(3), ARG(4)); }
METHOD(t_UnlockRect, 2) { return unlock_surface(level_of(RES, 0, ARG(1))); }
METHOD(t_AddDirtyRect, 2) { RES->dirty = 1; g_tex_dirty_gen++; g_tex_content_gen++; g_tex_mt_gen++; return 0; }

METHOD(c_GetCubeMapSurface, 4) {
    Res *s = level_of(RES, ARG(1) % 6, ARG(2));
    if (!s) return D3DERR_INVALIDCALL;
    res_addref(s->obj);
    MEM32(ARG(3)) = s->obj;
    return 0;
}
METHOD(c_LockRect, 6) { return lock_surface(level_of(RES, ARG(1) % 6, ARG(2)), ARG(3), ARG(4), ARG(5)); }
METHOD(c_UnlockRect, 3) { return unlock_surface(level_of(RES, ARG(1) % 6, ARG(2))); }
METHOD(c_AddDirtyRect, 3) { RES->dirty = 1; g_tex_dirty_gen++; g_tex_content_gen++; g_tex_mt_gen++; return 0; }

METHOD(s_GetContainer, 3) {
    Res *p = RES->parent;
    if (!p) return E_NOINTERFACE;
    res_addref(p->obj);
    MEM32(ARG(2)) = p->obj;
    return 0;
}
METHOD(s_GetDesc, 2) { surface_desc(RES, ARG(1)); return 0; }
METHOD(s_LockRect, 4) { return lock_surface(RES, ARG(1), ARG(2), ARG(3)); }
METHOD(s_UnlockRect, 1) { return unlock_surface(RES); }

METHOD(b_Lock, 5) {
    Uint64 lt0 = __builtin_expect(sh2_stats_on, 0) ? sh2_fast_ticks() : 0;
    Res *b = RES;
    uint32_t off = ARG(1) < b->size ? ARG(1) : 0;
    uint32_t len = ARG(2) ? ARG(2) : (b->size > off ? b->size - off : 0);  /* SizeToLock 0 = to end */
    if (len > b->size - off) len = b->size - off;
    MEM32(ARG(3)) = b->mem + off;
    /* Partial-upload bookkeeping (patch 0015): union the locked range; the guest writes
     * only through this pointer between Lock and Unlock, so the union covers every byte
     * that can change. Zero-length and READONLY locks write nothing and are not uploaded. */
    if (ARG(4) & D3DLOCK_READONLY) {
        if (!b->lk_valid) b->lk_ro = 1;
    } else if (len) {
        if (!b->lk_valid) {
            b->lk_off = off;
            b->lk_end = off + len;
            b->lk_to_end = (ARG(2) == 0);
        } else {
            if (off < b->lk_off) b->lk_off = off;
            if (off + len > b->lk_end) b->lk_end = off + len;
            if (ARG(2) == 0) b->lk_to_end = 1;
        }
        b->lk_valid = 1;
        b->lk_ro = 0;
        if (ARG(4) & D3DLOCK_DISCARD) b->lk_discard = 1;
        if (ARG(4) & D3DLOCK_NOOVERWRITE) b->lk_nooverwrite = 1;
    }
    if (lt0) { sh2_c0_lock_ticks += sh2_fast_ticks() - lt0; sh2_c0_lock_count++; }
    return 0;
}
METHOD(b_Unlock, 1) {
    Uint64 lt0 = __builtin_expect(sh2_stats_on, 0) ? sh2_fast_ticks() : 0;
    Res *b = RES;
    if (b->lk_valid) {
        if (b->lk_discard) {
            b->up_off = b->lk_off;
            b->up_len = b->lk_end - b->lk_off;
            b->up_full = 1;
            b->up_nooverwrite = 0;
            b->up_to_end = b->lk_to_end;
            b->up_drawn_end = b->up_off;
        } else if (b->dirty && b->up_to_end && b->lk_off < b->up_drawn_end) {
            /* Overwrote bytes already drawn from an active progressive upload: force clean re-orphan. */
            b->up_full = 1;
            b->up_off = 0;
            b->up_len = b->size;
            b->up_to_end = 0;
            b->up_drawn_end = 0;
            b->up_nooverwrite = 0;
        } else if (b->dirty && b->up_to_end && b->up_drawn_end > b->up_off) {
            if (b->lk_end > b->up_off + b->up_len) b->up_len = b->lk_end - b->up_off;
            b->up_to_end = 1;
        } else if (b->dirty && b->up_len) {  /* merge with a still-pending range from an earlier Unlock */
            uint32_t off = b->lk_off < b->up_off ? b->lk_off : b->up_off;
            uint32_t end = b->lk_end > b->up_off + b->up_len ? b->lk_end : b->up_off + b->up_len;
            b->up_off = off; b->up_len = end - off;
            b->up_nooverwrite = b->up_nooverwrite && b->lk_nooverwrite;
            b->up_to_end |= b->lk_to_end;
            b->up_drawn_end = b->up_off;
        } else {
            b->up_off = b->lk_off;
            b->up_len = b->lk_end - b->lk_off;
            b->up_nooverwrite = b->lk_nooverwrite;
            b->up_to_end = b->lk_to_end;
            b->up_drawn_end = b->up_off;
        }
        b->dirty = 1;
        g_buf_mod_gen++;
    } else if (!b->dirty && !b->lk_ro) {
        b->up_full = 1;  /* unlock without a lock: range unknown, upload whole (defensive) */
        b->up_to_end = 0;
        b->up_nooverwrite = 0;
        b->dirty = 1;
        g_buf_mod_gen++;
    }
    b->lk_valid = 0; b->lk_discard = 0; b->lk_ro = 0; b->lk_to_end = 0; b->lk_nooverwrite = 0; b->lk_off = b->lk_end = 0;
    if (lt0) sh2_c0_lock_ticks += sh2_fast_ticks() - lt0;
    return 0;
}
METHOD(vb_GetDesc, 2) {
    Res *b = RES;
    uint32_t v[6] = {FMT_VERTEXDATA, 6, b->usage, b->pool, b->size, b->fmt};
    memcpy(GPTR(ARG(1)), v, 24);
    return 0;
}
METHOD(ib_GetDesc, 2) {
    Res *b = RES;
    uint32_t v[5] = {b->fmt, 7, b->usage, b->pool, b->size};
    memcpy(GPTR(ARG(1)), v, 20);
    return 0;
}

#define RESOURCE(i) \
    {i "::QueryInterface", r_QueryInterface}, {i "::AddRef", r_AddRef}, {i "::Release", r_Release}, \
    {i "::GetDevice", r_GetDevice}, {i "::SetPrivateData", r_SetPrivateData}, {i "::GetPrivateData", r_GetPrivateData}, \
    {i "::FreePrivateData", r_FreePrivateData}, {i "::SetPriority", r_SetPriority}, {i "::GetPriority", r_GetPriority}, \
    {i "::PreLoad", r_PreLoad}, {i "::GetType", r_GetType}
static const ComEntry tex_vt[] = {
    RESOURCE("IDirect3DTexture8"), {"IDirect3DTexture8::SetLOD", t_SetLOD}, {"IDirect3DTexture8::GetLOD", t_GetLOD},
    {"IDirect3DTexture8::GetLevelCount", t_GetLevelCount}, {"IDirect3DTexture8::GetLevelDesc", t_GetLevelDesc},
    {"IDirect3DTexture8::GetSurfaceLevel", t_GetSurfaceLevel}, {"IDirect3DTexture8::LockRect", t_LockRect},
    {"IDirect3DTexture8::UnlockRect", t_UnlockRect}, {"IDirect3DTexture8::AddDirtyRect", t_AddDirtyRect},
};
static const ComEntry cube_vt[] = {
    RESOURCE("IDirect3DCubeTexture8"), {"IDirect3DCubeTexture8::SetLOD", t_SetLOD},
    {"IDirect3DCubeTexture8::GetLOD", t_GetLOD}, {"IDirect3DCubeTexture8::GetLevelCount", t_GetLevelCount},
    {"IDirect3DCubeTexture8::GetLevelDesc", t_GetLevelDesc},
    {"IDirect3DCubeTexture8::GetCubeMapSurface", c_GetCubeMapSurface},
    {"IDirect3DCubeTexture8::LockRect", c_LockRect}, {"IDirect3DCubeTexture8::UnlockRect", c_UnlockRect},
    {"IDirect3DCubeTexture8::AddDirtyRect", c_AddDirtyRect},
};
static const ComEntry surf_vt[] = {
    {"IDirect3DSurface8::QueryInterface", r_QueryInterface}, {"IDirect3DSurface8::AddRef", r_AddRef},
    {"IDirect3DSurface8::Release", r_Release}, {"IDirect3DSurface8::GetDevice", r_GetDevice},
    {"IDirect3DSurface8::SetPrivateData", r_SetPrivateData}, {"IDirect3DSurface8::GetPrivateData", r_GetPrivateData},
    {"IDirect3DSurface8::FreePrivateData", r_FreePrivateData}, {"IDirect3DSurface8::GetContainer", s_GetContainer},
    {"IDirect3DSurface8::GetDesc", s_GetDesc}, {"IDirect3DSurface8::LockRect", s_LockRect},
    {"IDirect3DSurface8::UnlockRect", s_UnlockRect},
};
static const ComEntry vb_vt[] = {
    RESOURCE("IDirect3DVertexBuffer8"), {"IDirect3DVertexBuffer8::Lock", b_Lock},
    {"IDirect3DVertexBuffer8::Unlock", b_Unlock}, {"IDirect3DVertexBuffer8::GetDesc", vb_GetDesc},
};
static const ComEntry ib_vt[] = {
    RESOURCE("IDirect3DIndexBuffer8"), {"IDirect3DIndexBuffer8::Lock", b_Lock},
    {"IDirect3DIndexBuffer8::Unlock", b_Unlock}, {"IDirect3DIndexBuffer8::GetDesc", ib_GetDesc},
};

void res_init_vtables(void) {
    vt_tex = com_vtable(tex_vt, sizeof tex_vt / sizeof *tex_vt);
    vt_cube = com_vtable(cube_vt, sizeof cube_vt / sizeof *cube_vt);
    vt_surf = com_vtable(surf_vt, sizeof surf_vt / sizeof *surf_vt);
    vt_vb = com_vtable(vb_vt, sizeof vb_vt / sizeof *vb_vt);
    vt_ib = com_vtable(ib_vt, sizeof ib_vt / sizeof *ib_vt);
}
