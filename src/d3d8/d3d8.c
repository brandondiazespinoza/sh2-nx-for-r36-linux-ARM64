/* IDirect3D8 and IDirect3DDevice8 on OpenGL. */
#include "d3d8.h"
#include "../runtime/host.h"
#include <math.h>
#include <pthread.h>
#ifdef __linux__
#include <sched.h>
#include <unistd.h>
#endif
#include <sys/stat.h>
#if defined(__aarch64__) || defined(_M_ARM64)
#include <arm_neon.h>
#endif

Dev *dev;
static Dev *gdev, r_dev;
static uint32_t d3d_obj;
static SDL_GLContext gl_ctx;

/* Upload diagnostic counters (defined with gl_buffer below; used by Present). */
int sh2_stats_on;
uint64_t sh2_c0_lock_ticks;
uint32_t sh2_c0_lock_count;
static uint64_t up_tex_bytes, up_vb_bytes, up_vb_buf_bytes, up_vb_ring_bytes, draw_ticks;
static uint64_t c0_ee_ticks, c0_snap_ticks, c0_draw_rec_ticks, c0_set_ticks, c1_buf_up_ticks;
static uint32_t up_draws, c0_snap_count, c0_set_count, c1_buf_up_count;
static uint32_t c1_idx_in, c1_idx_out, c1_prim_in, c1_prim_out, c1_up_out;
static int stats_on, sa_cache_ok;
static void up_batch_flush(void);
static uint32_t up_batch_verts;
static inline void up_batch_sync(void) { if (__builtin_expect(up_batch_verts != 0, 0)) up_batch_flush(); }

static inline int mem_diff64(const void *pa, const void *pb) {
#if defined(__aarch64__) || defined(_M_ARM64)
    const uint8_t *a = (const uint8_t *)pa;
    const uint8_t *b = (const uint8_t *)pb;
    uint64x2_t d0 = veorq_u64(vreinterpretq_u64_u8(vld1q_u8(a +  0)), vreinterpretq_u64_u8(vld1q_u8(b +  0)));
    uint64x2_t d1 = veorq_u64(vreinterpretq_u64_u8(vld1q_u8(a + 16)), vreinterpretq_u64_u8(vld1q_u8(b + 16)));
    uint64x2_t d2 = veorq_u64(vreinterpretq_u64_u8(vld1q_u8(a + 32)), vreinterpretq_u64_u8(vld1q_u8(b + 32)));
    uint64x2_t d3 = veorq_u64(vreinterpretq_u64_u8(vld1q_u8(a + 48)), vreinterpretq_u64_u8(vld1q_u8(b + 48)));
    uint32x4_t r = vreinterpretq_u32_u64(vorrq_u64(vorrq_u64(d0, d1), vorrq_u64(d2, d3)));
    return vmaxvq_u32(r) != 0;
#else
    return memcmp(pa, pb, 64) != 0;
#endif
}

static inline void memcpy_nt_arm64(void *dst, const void *src, size_t n) {
#if defined(__aarch64__) || defined(_M_ARM64)
    if (n < 2048u) { memcpy(dst, src, n); return; }
    uint8_t *d = (uint8_t *)dst;
    const uint8_t *s = (const uint8_t *)src;
    size_t mis = (uintptr_t)d & 15u;
    if (mis) {
        size_t head = 16u - mis;
        memcpy(d, s, head);
        d += head; s += head; n -= head;
    }
    size_t chunks = n >> 6;
    if (chunks) {
        size_t i = chunks;
        __asm__ volatile(
            "1:\n\t"
            "prfm pldl1strm, [%[s], #256]\n\t"
            "ldp q0, q1, [%[s]]\n\t"
            "ldp q2, q3, [%[s], #32]\n\t"
            "add %[s], %[s], #64\n\t"
            "stnp q0, q1, [%[d]]\n\t"
            "stnp q2, q3, [%[d], #32]\n\t"
            "add %[d], %[d], #64\n\t"
            "subs %[i], %[i], #1\n\t"
            "b.ne 1b\n\t"
            : [d] "+r"(d), [s] "+r"(s), [i] "+r"(i)
            :
            : "v0", "v1", "v2", "v3", "cc", "memory");
        n &= 63u;
    }
    if (n) memcpy(d, s, n);
#else
    memcpy(dst, src, n);
#endif
}

/* ---- Fase 4B: double-buffered SPSC command stream + GLES render thread ---- */
typedef enum {
    CMD_FREE_RES = 1,
    CMD_SET_RT,
    CMD_CLEAR,
    CMD_SET_XFORM,
    CMD_MUL_XFORM,
    CMD_SET_VP,
    CMD_SET_MAT,
    CMD_SET_LIGHT,
    CMD_LIGHT_EN,
    CMD_SET_RS,
    CMD_APPLY_BLOCK,
    CMD_SET_TEX,
    CMD_SET_TSS,
    CMD_SET_PAL,
    CMD_SET_CUR_PAL,
    CMD_SET_VS,
    CMD_SET_VSC,
    CMD_SET_STREAM,
    CMD_SET_INDICES,
    CMD_SET_PS,
    CMD_SET_PSC,
    CMD_SET_GAMMA,
    CMD_BUF_UPLOAD,
    CMD_UPLOAD_TEX,
    CMD_ENSURE_TEX,
    CMD_TEX_LEVEL,
    CMD_DRAW_PRIM,
    CMD_DRAW_IDX,
    CMD_DRAW_UP_RAW,
    CMD_DRAW_IDX_UP_RAW,
    CMD_COPY_RECTS_RT,
    CMD_CALL,
    CMD_PRESENT,
} CmdType;

typedef struct {
    uint32_t type;
    uint32_t size; /* total packet size in bytes (8-byte aligned) */
} CmdHdr;

typedef struct {
    uint8_t *data;
    uint32_t used, cap;
} CmdBuf;

static CmdBuf mt_cmds[2];
static int mt_active, mt_cur, mt_exec_buf = -1, mt_busy, mt_stop, mt_ready, mt_pal_dirty;
static pthread_t mt_thread;
static pthread_mutex_t mt_mx = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t mt_cond_go = PTHREAD_COND_INITIALIZER;
static pthread_cond_t mt_cond_done = PTHREAD_COND_INITIALIZER;
static uint64_t mt_r_swap_ticks;
static double mt_r_worst_swap;
static uint32_t mt_sync_count, mt_sync_why[6];

void d3d8_mt_note_sync(int reason) {
    if (mt_active && reason >= 0 && reason < 6) mt_sync_why[reason]++;
}

int d3d8_mt_active(void) { return mt_active; }

static void *cmd_alloc(uint32_t type, uint32_t payload_bytes) {
    uint32_t total = (uint32_t)((sizeof(CmdHdr) + payload_bytes + 7u) & ~7u);
    CmdBuf *cb = &mt_cmds[mt_cur];
    if (__builtin_expect(cb->used + total > cb->cap, 0)) {
        uint32_t ncap = cb->cap ? cb->cap * 2u : (2u << 20);
        while (ncap < cb->used + total) ncap *= 2u;
        cb->data = realloc(cb->data, ncap);
        cb->cap = ncap;
    }
    CmdHdr *h = (CmdHdr *)(cb->data + cb->used);
    h->type = type;
    h->size = total;
    cb->used += total;
    return h + 1;
}

static void mt_submit(int wait) {
    pthread_mutex_lock(&mt_mx);
    while (mt_busy || mt_exec_buf >= 0) pthread_cond_wait(&mt_cond_done, &mt_mx);
    mt_exec_buf = mt_cur;
    mt_busy = 1;
    mt_cur ^= 1;
    pthread_cond_signal(&mt_cond_go);
    if (wait) {
        while (mt_busy || mt_exec_buf >= 0) pthread_cond_wait(&mt_cond_done, &mt_mx);
    }
    pthread_mutex_unlock(&mt_mx);
}

void d3d8_mt_sync(void) {
    if (!mt_active) return;
    mt_sync_count++;
    up_batch_sync();
    if (mt_cmds[mt_cur].used > 0) {
        mt_submit(1);
    } else {
        pthread_mutex_lock(&mt_mx);
        while (mt_busy || mt_exec_buf >= 0) pthread_cond_wait(&mt_cond_done, &mt_mx);
        pthread_mutex_unlock(&mt_mx);
    }
}

void d3d8_mt_queue_free_res(Res *r) {
    Res **p = cmd_alloc(CMD_FREE_RES, sizeof(Res *));
    *p = r;
}

typedef struct { void (*fn)(void *); void *arg; } MtCall;
void d3d8_mt_run(void (*fn)(void *), void *arg) {
    if (!mt_active) { fn(arg); return; }
    mt_sync_count++;
    up_batch_sync();
    MtCall *c = cmd_alloc(CMD_CALL, sizeof *c);
    c->fn = fn;
    c->arg = arg;
    mt_submit(1);
}

typedef struct { Res *src, *dst; uint32_t n, has_rects, has_points; } CopyRectsRtHdr;
void d3d8_mt_copy_rects_rt(Res *src, Res *dst, uint32_t n, uint32_t rects, uint32_t points) {
    up_batch_sync();
    uint32_t cnt = n ? n : 1;
    uint32_t rb = (n && rects) ? cnt * 16u : 0;
    uint32_t pb = (n && points) ? cnt * 8u : 0;
    uint8_t *p = cmd_alloc(CMD_COPY_RECTS_RT, sizeof(CopyRectsRtHdr) + rb + pb);
    CopyRectsRtHdr hdr = { src, dst, n, rb != 0, pb != 0 };
    memcpy(p, &hdr, sizeof hdr);
    if (rb) memcpy(p + sizeof hdr, GPTR(rects), rb);
    if (pb) memcpy(p + sizeof hdr + rb, GPTR(points), pb);
}

static void d3d8_mt_start(void);
static void d3d8_mt_stop(void);

static float f32(uint32_t u) { float f; memcpy(&f, &u, 4); return f; }
static uint32_t u32(float f) { uint32_t u; memcpy(&u, &f, 4); return u; }

/* ---- cached GL state ----
 * What GL currently holds, as far as this file set it. UNSET means "not known", so the first use after
 * the context is created sets it. A draw compares against this and only calls GL for what differs. */
#define UNSET 0xFFFFFFFFu
#define TEX_UNITS 16
enum { CAP_DEPTH, CAP_BLEND, CAP_CULL, CAP_STENCIL, CAP_SCISSOR, CAP_POLYOFF, CAP_DEPTHCLAMP, CAP_COUNT };
static const GLenum cap_enum[CAP_COUNT] = {GL_DEPTH_TEST, GL_BLEND, GL_CULL_FACE, GL_STENCIL_TEST, GL_SCISSOR_TEST,
                                           GL_POLYGON_OFFSET_FILL, GL_DEPTH_CLAMP};
typedef struct { GLuint buf; GLint size; GLenum type; GLint norm; GLsizei stride; uintptr_t off; } Attr;  /* compared whole: no padding */
static struct {
    uint32_t cap[CAP_COUNT];
    uint32_t depth_func, depth_mask, blend_src, blend_dst, blend_eq, cull_face, front_face;
    uint32_t sfunc, sref, smask, sop[3], swmask, cmask, poly, poff_set;
    float poff;
    uint32_t vp[4], dr_set, sc[4];
    float dr[2];
    uint32_t active_unit, tex[TEX_UNITS][2];  /* [unit][0: 2D, 1: cube] */
    uint32_t array_buf, elem_buf, fbo[2];     /* [0: read, 1: draw] */
    uint32_t attr_on;                         /* enabled vertex attribute arrays, bit per location */
    Attr attr[16];
    uint32_t program;
    float clear_color[4];
    uint32_t clear_set;
} gls;

static void gls_reset(void) {
    memset(&gls, 0xFF, sizeof gls);  /* every uint32_t field becomes UNSET */
    gls.attr_on = 0;                 /* a fresh VAO has every array disabled */
    gls.clear_set = 0;
    gls.dr_set = 0;
    gls.poff_set = 0;
    sa_cache_ok = 0;
    if (dev) dev->tex_dirty_mask = 0xFF;
    g_tex_dirty_gen++;
}

void gls_enable(GLenum cap, int on) {
    int i = 0;
    while (i < CAP_COUNT && cap_enum[i] != cap) i++;
    if (i == CAP_COUNT) { if (on) glEnable(cap); else glDisable(cap); return; }
    if (gls.cap[i] == (uint32_t)on) return;
    gls.cap[i] = on;
    if (on) glEnable(cap); else glDisable(cap);
}
static void gls_active_unit(int unit) {
    if (gls.active_unit == (uint32_t)unit) return;
    gls.active_unit = unit;
    glActiveTexture(GL_TEXTURE0 + unit);
}
void gls_bind_texture(int unit, GLenum target, GLuint tex) {
    int t = target == GL_TEXTURE_CUBE_MAP;
    gls_active_unit(unit);
    if (gls.tex[unit][t] == tex) return;
    gls.tex[unit][t] = tex;
    g_tex_dirty_gen++;
    glBindTexture(target, tex);
}
static GLuint present_fbo, present_tex;  /* Present's read framebuffer and what it has attached */
void gls_texture_deleted(GLuint tex) {
    if (present_tex == tex) present_tex = 0;
    for (int u = 0; u < TEX_UNITS; u++)
        for (int t = 0; t < 2; t++)
            if (gls.tex[u][t] == tex) { gls.tex[u][t] = 0; g_tex_dirty_gen++; }
    if (dev) dev->tex_dirty_mask = 0xFF;
}
/* ---- ES 3.2 Separate Vertex Format VAO cache ---- */
typedef struct FmtVao {
    uint32_t vs;
    uint16_t smask;
    uint16_t valid;
    int rhw;
    uint32_t present_mask;
    GLuint vao;
    GLuint elem_buf;
    GLuint vbuf[16];
    uintptr_t voff[16];
    uint32_t vstride[16];
} FmtVao;
#define MAX_FMT_VAOS 256
static FmtVao fmt_vaos[MAX_FMT_VAOS];
static int n_fmt_vaos;
static FmtVao *cur_fmt_vao;

void gls_bind_buffer(GLenum target, GLuint buf) {
    uint32_t *slot = target == GL_ELEMENT_ARRAY_BUFFER ? &gls.elem_buf : &gls.array_buf;
    if (*slot == buf) return;
    *slot = buf;
    if (target == GL_ELEMENT_ARRAY_BUFFER && cur_fmt_vao) cur_fmt_vao->elem_buf = buf;
    glBindBuffer(target, buf);
}
void gls_buffer_deleted(GLuint buf) {
    /* GL resets a deleted buffer's bindings to 0, in the VAO's attribute arrays included; a new buffer may
     * then get the same name, so those entries become unknown rather than 0. */
    if (gls.array_buf == buf) gls.array_buf = UNSET;
    if (gls.elem_buf == buf) gls.elem_buf = UNSET;
    for (int i = 0; i < 16; i++)
        if (gls.attr[i].buf == buf) gls.attr[i].buf = UNSET;
    for (int i = 0; i < n_fmt_vaos; i++) {
        if (fmt_vaos[i].elem_buf == buf) fmt_vaos[i].elem_buf = UNSET;
        for (int s = 0; s < 16; s++)
            if (fmt_vaos[i].vbuf[s] == buf) fmt_vaos[i].vbuf[s] = UNSET;
    }
    sa_cache_ok = 0;
}
void gls_bind_framebuffer(GLenum target, GLuint fbo) {
    int rd = target != GL_DRAW_FRAMEBUFFER, dr = target != GL_READ_FRAMEBUFFER;
    if ((!rd || gls.fbo[0] == fbo) && (!dr || gls.fbo[1] == fbo)) return;
    if (rd) gls.fbo[0] = fbo;
    if (dr) gls.fbo[1] = fbo;
    glBindFramebuffer(target, fbo);
}
void gls_color_mask(int r, int g, int b, int a) {
    uint32_t m = (r != 0) | (g != 0) << 1 | (b != 0) << 2 | (a != 0) << 3;
    if (gls.cmask == m) return;
    gls.cmask = m;
    glColorMask(r != 0, g != 0, b != 0, a != 0);
}
void gls_depth_mask(int on) {
    if (gls.depth_mask == (uint32_t)(on != 0)) return;
    gls.depth_mask = on != 0;
    glDepthMask(on != 0);
}
void gls_stencil_mask(uint32_t m) {
    if (gls.swmask == m) return;
    gls.swmask = m;
    glStencilMask(m);
}
void gls_scissor(int x, int y, int w, int h) {
    uint32_t v[4] = {(uint32_t)x, (uint32_t)y, (uint32_t)w, (uint32_t)h};
    if (!memcmp(gls.sc, v, sizeof v)) return;
    memcpy(gls.sc, v, sizeof v);
    glScissor(x, y, w, h);
}
static void gls_viewport(int x, int y, int w, int h) {
    uint32_t v[4] = {(uint32_t)x, (uint32_t)y, (uint32_t)w, (uint32_t)h};
    if (!memcmp(gls.vp, v, sizeof v)) return;
    memcpy(gls.vp, v, sizeof v);
    glViewport(x, y, w, h);
}
static void gls_depth_range(float lo, float hi) {
    if (gls.dr_set && gls.dr[0] == lo && gls.dr[1] == hi) return;
    gls.dr_set = 1;
    gls.dr[0] = lo;
    gls.dr[1] = hi;
#ifdef SH2_GLES
    glDepthRangef(lo, hi); /* GLES has only the float version */
#else
    glDepthRange(lo, hi);
#endif
}
void gls_use_program(GLuint id) {
    if (gls.program == id) return;
    gls.program = id;
    glUseProgram(id);
}
static void gls_clear_color(float r, float g, float b, float a) {
    float c[4] = {r, g, b, a};
    if (gls.clear_set && !memcmp(gls.clear_color, c, sizeof c)) return;
    gls.clear_set = 1;
    memcpy(gls.clear_color, c, sizeof c);
    glClearColor(r, g, b, a);
}
#define GLS_SET(field, value, call) do { if (gls.field != (uint32_t)(value)) { gls.field = (value); call; } } while (0)

/* ---- IDirect3D8 ---- */

uint32_t ee_res_w, ee_res_h;  /* the resolution sh2e.ini asks for (ee.c): always offered as the last mode */
static uint32_t modes[][2] = {{640, 480}, {800, 600}, {1024, 768}, {1280, 720}, {1280, 960},
                                    {1280, 1024}, {1600, 900}, {1920, 1080}, {960, 720}, {1440, 1080}, {0, 0}};
/* The last two are 4:3 at the Switch's 720p and 1080p heights; the game's resolution table (ee.c) can use them. */
#define N_MODES (sizeof modes / sizeof *modes)
static void sync_modes(void) { modes[N_MODES - 1][0] = ee_res_w; modes[N_MODES - 1][1] = ee_res_h; }

static void put_mode(uint32_t m, int i, uint32_t fmt) {
    sync_modes();
    MEM32(m) = modes[i][0];
    MEM32(m + 4) = modes[i][1];
    MEM32(m + 8) = 60;
    MEM32(m + 12) = fmt;
}

METHOD(d3d_AddRef, 1) { return 1; }
METHOD(d3d_Release, 1) { return 0; }
METHOD(d3d_GetAdapterCount, 1) { return 1; }
METHOD(d3d_GetAdapterIdentifier, 4) {
    uint32_t id = ARG(3);
    memset(GPTR(id), 0, 1068);
    strcpy(GPTR(id), "sh2-nx");
    strcpy(GPTR(id + 512), "OpenGL");
    MEM32(id + 1024) = 0x00010001;  /* DriverVersion */
    MEM32(id + 1028) = 0x0006000E;
    MEM32(id + 1032) = 0x10DE;      /* an NVIDIA vendor id keeps vendor-specific paths on their safe side */
    MEM32(id + 1036) = 0x0200;
    return 0;
}
/* Two formats per resolution: X8R8G8B8 then R5G6B5. */
METHOD(d3d_GetAdapterModeCount, 2) { return N_MODES * 2; }
METHOD(d3d_EnumAdapterModes, 4) {
    uint32_t i = ARG(2);
    if (i >= N_MODES * 2) return D3DERR_INVALIDCALL;
    put_mode(ARG(3), i % N_MODES, i < N_MODES ? FMT_X8R8G8B8 : FMT_R5G6B5);
    return 0;
}
METHOD(d3d_GetAdapterDisplayMode, 3) { put_mode(ARG(2), 3, FMT_X8R8G8B8); return 0; }
METHOD(d3d_CheckDeviceType, 6) { return 0; }
METHOD(d3d_CheckDeviceFormat, 7) {
    uint32_t fmt = ARG(6);
    switch (fmt) {
    case FMT_A8R8G8B8: case FMT_X8R8G8B8: case FMT_R5G6B5: case FMT_X1R5G5B5: case FMT_A1R5G5B5:
    case FMT_A4R4G4B4: case FMT_A8: case FMT_L8: case FMT_A8L8: case FMT_DXT1: case FMT_DXT2:
    case FMT_DXT3: case FMT_DXT4: case FMT_DXT5: case FMT_D16: case FMT_D24S8: case FMT_D24X8:
    case FMT_D32: case FMT_D16_LOCKABLE:
        return 0;
    }
    return D3DERR_NOTAVAILABLE;
}
METHOD(d3d_CheckDeviceMultiSampleType, 6) { return ARG(5) ? D3DERR_NOTAVAILABLE : 0; }
METHOD(d3d_CheckDepthStencilMatch, 6) { return 0; }

/* A GeForce3/4-class card with vs/ps 1.1, the hardware the PC version was made for. */
static void fill_caps(uint32_t c) {
    memset(GPTR(c), 0, 212);
    uint32_t v[53] = {0};
    v[0] = 1;                     /* D3DDEVTYPE_HAL */
    v[2] = 0x20000;               /* Caps: D3DCAPS_READ_SCANLINE */
    v[3] = 0x20000000 | 0x40000000;
    v[5] = 0x80000000u | 1 | 2;   /* PresentationIntervals: IMMEDIATE, ONE, TWO */
    v[7] = 0x10 | 0x40 | 0x80 | 0x200 | 0x400 | 0x2000 | 0x4000 | 0x10000 | 0x80000 | 0x100000;  /* DevCaps */
    v[8] = 0x2 | 0x4 | 0x8 | 0x10 | 0x20 | 0x40 | 0x80 | 0x100 | 0x400 | 0x800;              /* PrimitiveMiscCaps */
    v[9] = 0x1 | 0x10 | 0x80 | 0x100 | 0x2000 | 0x4000 | 0x8000 | 0x10000 | 0x20000 | 0x100000 | 0x200000;
    v[10] = v[13] = 0xFF;         /* ZCmpCaps, AlphaCmpCaps */
    v[11] = v[12] = 0x1FFF;       /* Src/DestBlendCaps */
    v[14] = 0x8 | 0x200 | 0x4000 | 0x80000;
    /* TextureCaps. No D3DPTEXTURECAPS_POW2 (0x2): GL takes any size, and with it the game rounds a
     * texture up to a power of two (the Enhanced Edition's 2732x2048 title became 4096x2048 with the
     * art misplaced). The modern GPUs EE runs on report no POW2 either. */
    v[15] = 0x1 | 0x4 | 0x8 | 0x40 | 0x400 | 0x800 | 0x4000 | 0x8000 | 0x10000;
    v[16] = v[17] = v[18] = 0x0100 | 0x0200 | 0x0400 | 0x010000 | 0x020000 | 0x01000000 | 0x02000000;
    v[19] = v[20] = 0x1F;         /* TextureAddressCaps */
    v[21] = 0x1F;
    v[22] = v[23] = 8192;         /* MaxTextureWidth/Height: the EE HD map pages are 5464x4096 */
    v[24] = 512;
    v[25] = 8192;
    v[26] = 4096;
    v[27] = 8;
    v[28] = u32(1e10f);
    v[29] = u32(-1e8f); v[30] = u32(-1e8f); v[31] = u32(1e8f); v[32] = u32(1e8f);
    v[34] = 0xFF;                 /* StencilCaps */
    v[35] = 8 | 0x80000;          /* FVFCaps: 8 texcoords, PSIZE */
    v[36] = 0x3FFFFFF;            /* TextureOpCaps */
    v[37] = 8;                    /* MaxTextureBlendStages */
    v[38] = 4;                    /* MaxSimultaneousTextures */
    v[39] = 0x1 | 0x2 | 0x8 | 0x10 | 0x20 | 0x40;
    v[40] = 8;                    /* MaxActiveLights */
    v[41] = 6;
    v[42] = 4;
    v[43] = 0;
    v[44] = u32(64.0f);
    v[45] = 0xFFFFF;
    v[46] = 0xFFFFF;
    v[47] = 16;
    v[48] = 256;
    v[49] = 0xFFFE0101;           /* vs_1_1 */
    v[50] = 96;
    v[51] = 0xFFFF0101;           /* ps_1_1 */
    v[52] = u32(8.0f);
    memcpy(GPTR(c), v, 212);
}
METHOD(d3d_GetDeviceCaps, 4) { fill_caps(ARG(3)); return 0; }
METHOD(d3d_GetAdapterMonitor, 2) { return 1; }

static uint32_t device_vtable(void);
static void device_reset(uint32_t pp);

/* ---- render scale (see d3d8.h) ----
 * sh2e.ini: handheld=720 and docked=0 (the defaults: 720p handheld, the game's 1080p docked) give the number
 * of lines screen-sized targets are drawn with in each mode; 0 draws them at the game's resolution. The mode is read every frame,
 * so docking or undocking switches at the next Present. On Linux SH2_HANDHELD=1 plays handheld. */
float rt_scale = 1;
static uint32_t scale_lines[2] = {720, 0};  /* [handheld, docked] */
static int scale_mode = -1;

static void render_scale_update(void) {
    int docked = host_console_docked();
    if (docked == scale_mode) return;
    scale_mode = docked;
    uint32_t lines = scale_lines[docked ? 1 : 0];
    float s = lines && dev->bb_h ? (float)lines / dev->bb_h : 1;
    const char *sc_env = getenv("SH2_SCALE");
    if (sc_env) {
        float sv = strtof(sc_env, NULL);
        if (sv >= 0.5f && sv <= 1.0f) s = sv;
    }
    if (s > 1) s = 1;  /* never more than the game's own resolution */
    if (s == rt_scale) return;
    rt_scale = s;
    res_targets_forget();
    rt_log("render scale: %s, %ux%u targets drawn at %ux%u", docked ? "docked" : "handheld", dev->bb_w, dev->bb_h,
           (unsigned)scaled_px(dev->bb_w, s), (unsigned)scaled_px(dev->bb_h, s));
}

static void render_scale_init(void) {
    FILE *f = fopen("sh2e.ini", "r");
    char line[128];
    unsigned v;
    while (f && fgets(line, sizeof line, f)) {
        if (sscanf(line, " handheld = %u", &v) == 1) scale_lines[0] = v;
        if (sscanf(line, " docked = %u", &v) == 1) scale_lines[1] = v;
    }
    if (f) fclose(f);
}

/* The GL context, made by the launcher or the first CreateDevice. */
void gl_context_open(void) {
    if (gl_ctx) return;
#ifdef SH2_GLES
    /* Mali (R36S/RG35XX) has no desktop GL core context: request an ES 3.2
     * context first, falling back to 3.1/3.0. The ES version is recorded for
     * the runtime decisions that depend on it (BaseVertex is 3.2-only,
     * border-clamp samplers are 3.2-only). */
    static const int versions[][2] = {{3, 2}, {3, 1}, {3, 0}};
    for (int i = 0; i < 3 && !gl_ctx; i++) {
        SDL_GL_SetAttribute(SDL_GL_CONTEXT_MAJOR_VERSION, versions[i][0]);
        SDL_GL_SetAttribute(SDL_GL_CONTEXT_MINOR_VERSION, versions[i][1]);
        SDL_GL_SetAttribute(SDL_GL_CONTEXT_PROFILE_MASK, SDL_GL_CONTEXT_PROFILE_ES);
        gl_ctx = SDL_GL_CreateContext(rt_window);
        if (!gl_ctx) rt_log("GL ES %d.%d: %s", versions[i][0], versions[i][1], SDL_GetError());
    }
    if (!gl_ctx) rt_fatal("no OpenGL ES 3.x context: %s", SDL_GetError());
    int major = 0, minor = 0;
    SDL_GL_GetAttribute(SDL_GL_CONTEXT_MAJOR_VERSION, &major);
    SDL_GL_GetAttribute(SDL_GL_CONTEXT_MINOR_VERSION, &minor);
    sh2_gl_es = major * 10 + minor;
    rt_log("GL ES %d.%d context", major, minor);
#else
    /* 4.5 core has glClipControl; older contexts are tried so the log says what the driver offers. */
    static const int versions[][2] = {{4, 6}, {4, 5}, {4, 3}};
    for (int i = 0; i < 3 && !gl_ctx; i++) {
        SDL_GL_SetAttribute(SDL_GL_CONTEXT_MAJOR_VERSION, versions[i][0]);
        SDL_GL_SetAttribute(SDL_GL_CONTEXT_MINOR_VERSION, versions[i][1]);
        SDL_GL_SetAttribute(SDL_GL_CONTEXT_PROFILE_MASK, SDL_GL_CONTEXT_PROFILE_CORE);
        gl_ctx = SDL_GL_CreateContext(rt_window);
        if (!gl_ctx) rt_log("GL %d.%d core: %s", versions[i][0], versions[i][1], SDL_GetError());
    }
    if (!gl_ctx) rt_fatal("no OpenGL 4.3+ core context: %s", SDL_GetError());
#endif
    SDL_GL_SetSwapInterval(1);
    gl_load();
}

METHOD(d3d_CreateDevice, 7) {
    uint32_t pp = ARG(5);
    rt_log("CreateDevice %ux%u fmt %u windowed %u depth %u/%u flags %08X", MEM32(pp), MEM32(pp + 4),
           MEM32(pp + 8), MEM32(pp + 28), MEM32(pp + 32), MEM32(pp + 36), ARG(4));
    int was_mt = mt_active;
    if (was_mt) d3d8_mt_stop();
    if (!gdev) {
        gl_context_open();
        rt_log("GL: %s / %s", glGetString(GL_RENDERER), glGetString(GL_VERSION));
        rt_log("perf: gl_es=%d.%d | %s | %s", sh2_gl_es / 10, sh2_gl_es % 10, glGetString(GL_RENDERER), glGetString(GL_VERSION));
#ifdef SH2_GLES
        /* GLES has no glClipControl: it is emulated in the vertex shader (patch 0004 in
         * build_sources: Y flip + depth remap), so no extension check and no call here. */
        rt_log("GL: ClipControl emulated in shaders (Y flip + depth remap)");
#else
        GLint n_ext = 0, clip_control = 0;
        glGetIntegerv(GL_NUM_EXTENSIONS, &n_ext);
        for (GLint i = 0; i < n_ext; i++)
            if (!strcmp((const char *)glGetStringi(GL_EXTENSIONS, i), "GL_ARB_clip_control")) clip_control = 1;
        if (!clip_control) rt_log("GL: no ARB_clip_control, the image will be upside down");
        glClipControl(GL_UPPER_LEFT, GL_ZERO_TO_ONE);  /* D3D's y-down rows and [0,1] depth */
#endif
        gdev = calloc(1, sizeof *gdev);
        dev = gdev;
        gdev->obj = com_new(device_vtable(), 16);
        gdev->vsc_gen = gdev->psc_gen = gdev->xform_gen = gdev->view_gen = gdev->texm_gen = gdev->mat_gen = 1;
        gdev->rs_gen = gdev->shader_key_gen = gdev->tss_gen = gdev->vp_gen = 1;
        res_init_vtables();
        gls_reset();
        glGenFramebuffers(1, &gdev->fbo);
        glGenVertexArrays(1, &gdev->vao);
        glBindVertexArray(gdev->vao);
        glGenBuffers(1, &gdev->stream_buf);
        glGenBuffers(1, &gdev->index_buf);
        render_scale_init();
    }
    device_reset(pp);
    /* Like D3D8 on Windows: without D3DCREATE_FPU_PRESERVE the creating thread's x87 is switched to
     * single precision, and the whole game ran its float logic that way. */
    if (!(ARG(4) & 2)) g_fp_control_word &= ~0x300u;
    MEM32(ARG(6)) = gdev->obj;
    {
        const char *nt = getenv("SH2_NOTHREAD");
        if (!nt || atoi(nt) == 0) d3d8_mt_start();
        else rt_log("d3d8: single-thread mode (SH2_NOTHREAD=1)");
    }
    return 0;
}

static const ComEntry d3d_vt[] = {
    {"IDirect3D8::QueryInterface", NULL}, {"IDirect3D8::AddRef", d3d_AddRef},
    {"IDirect3D8::Release", d3d_Release}, {"IDirect3D8::RegisterSoftwareDevice", NULL},
    {"IDirect3D8::GetAdapterCount", d3d_GetAdapterCount}, {"IDirect3D8::GetAdapterIdentifier", d3d_GetAdapterIdentifier},
    {"IDirect3D8::GetAdapterModeCount", d3d_GetAdapterModeCount}, {"IDirect3D8::EnumAdapterModes", d3d_EnumAdapterModes},
    {"IDirect3D8::GetAdapterDisplayMode", d3d_GetAdapterDisplayMode}, {"IDirect3D8::CheckDeviceType", d3d_CheckDeviceType},
    {"IDirect3D8::CheckDeviceFormat", d3d_CheckDeviceFormat},
    {"IDirect3D8::CheckDeviceMultiSampleType", d3d_CheckDeviceMultiSampleType},
    {"IDirect3D8::CheckDepthStencilMatch", d3d_CheckDepthStencilMatch}, {"IDirect3D8::GetDeviceCaps", d3d_GetDeviceCaps},
    {"IDirect3D8::GetAdapterMonitor", d3d_GetAdapterMonitor}, {"IDirect3D8::CreateDevice", d3d_CreateDevice},
};

WINAPI(Direct3DCreate8, "Direct3DCreate8", 1) {
    if (!d3d_obj) d3d_obj = com_new(com_vtable(d3d_vt, sizeof d3d_vt / sizeof *d3d_vt), 8);
    return d3d_obj;
}

/* ---- device state ---- */

static const float identity[16] = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1};
static void all_changed(void) {
    dev->vsc_gen++; dev->psc_gen++; dev->xform_gen++; dev->view_gen++; dev->texm_gen++; dev->mat_gen++;
    dev->rs_gen++; dev->shader_key_gen++; dev->tss_gen++; dev->vp_gen++;
    dev->vsc_dirty_lo = 0; dev->vsc_dirty_hi = 96;
    dev->tex_dirty_mask = 0xFF;
    sa_cache_ok = 0;
    g_tex_dirty_gen++;
}

static void set_defaults(int autodepth) {
    memset(dev->rs, 0, sizeof dev->rs);
    uint32_t *rs = dev->rs;
    rs[7] = autodepth;            /* ZENABLE */
    rs[8] = 3;                    /* FILLMODE solid */
    rs[9] = 2;                    /* SHADEMODE gouraud */
    rs[14] = 1;                   /* ZWRITEENABLE */
    rs[16] = 1;                   /* LASTPIXEL */
    rs[19] = 2; rs[20] = 1;       /* SRCBLEND one, DESTBLEND zero */
    rs[22] = 3;                   /* CULLMODE ccw */
    rs[23] = 4;                   /* ZFUNC lessequal */
    rs[25] = 8;                   /* ALPHAFUNC always */
    rs[37] = u32(1.0f);           /* FOGEND */
    rs[38] = u32(1.0f);           /* FOGDENSITY */
    rs[53] = rs[54] = rs[55] = 1; /* stencil ops keep */
    rs[56] = 8;                   /* STENCILFUNC always */
    rs[58] = rs[59] = 0xFFFFFFFFu;
    rs[60] = 0xFFFFFFFFu;         /* TEXTUREFACTOR */
    rs[136] = 1;                  /* CLIPPING */
    rs[137] = 1;                  /* LIGHTING */
    rs[141] = 1;                  /* COLORVERTEX */
    rs[142] = 1;                  /* LOCALVIEWER */
    rs[145] = 1;                  /* DIFFUSEMATERIALSOURCE color1 */
    rs[146] = 2;                  /* SPECULARMATERIALSOURCE color2 */
    rs[154] = u32(1.0f);          /* POINTSIZE */
    rs[158] = u32(1.0f);          /* POINTSCALE_A */
    rs[162] = 0xFFFFFFFFu;        /* MULTISAMPLEMASK */
    rs[166] = u32(64.0f);         /* POINTSIZE_MAX */
    rs[168] = 0xF;                /* COLORWRITEENABLE */
    rs[171] = 1;                  /* BLENDOP add */
    for (int s = 0; s < MAX_STAGES; s++) {
        uint32_t *t = dev->tss[s];
        memset(t, 0, TSS_COUNT * 4);
        t[1] = s ? 1 : 4;         /* COLOROP: modulate on stage 0, disable after */
        t[2] = 2; t[3] = 1;       /* COLORARG1 texture, COLORARG2 current */
        t[4] = s ? 1 : 2;         /* ALPHAOP: selectarg1 on stage 0 */
        t[5] = 2; t[6] = 1;
        t[11] = s;                /* TEXCOORDINDEX */
        t[13] = t[14] = t[25] = 1;/* ADDRESS wrap */
        t[16] = t[17] = 1;        /* MAG/MINFILTER point */
        t[21] = 1;                /* MAXANISOTROPY */
        t[26] = t[27] = 1;        /* ARG0 current */
        t[28] = 1;                /* RESULTARG current */
        memcpy(dev->texm[s], identity, 64);
    }
    for (int i = 0; i < 4; i++) memcpy(dev->world[i], identity, 64);
    memcpy(dev->view, identity, 64);
    memcpy(dev->proj, identity, 64);
    memset(dev->material, 0, sizeof dev->material);
    memset(dev->light, 0, sizeof dev->light);
    for (int i = 0; i < 8; i++) dev->light[i].cos_half_theta = dev->light[i].cos_half_phi = 1.0f;
    memset(dev->light_on, 0, sizeof dev->light_on);
    memset(dev->tex, 0, sizeof dev->tex);
    memset(dev->stream, 0, sizeof dev->stream);
    dev->stream_mask = 0;
    dev->ib = dev->vs = dev->ps = 0;
    all_changed();
}

static void device_reset(uint32_t pp) {
    uint32_t w = MEM32(pp), h = MEM32(pp + 4);
    if (!w || !h) { w = 1280; h = 720; }
    dev->bb_w = w;
    dev->bb_h = h;
    if (dev->rt) res_release(dev->rt);
    if (dev->ds) res_release(dev->ds);
    if (dev->backbuffer) res_release(dev->backbuffer);
    if (dev->autodepth) res_release(dev->autodepth);
    dev->backbuffer = res_surface(w, h, FMT_A8R8G8B8, 1, 0);
    dev->autodepth = MEM32(pp + 32) ? res_surface(w, h, MEM32(pp + 36), 0, 1) : 0;
    /* Bound as the render target and depth surface too: each binding holds its own reference. */
    dev->rt = dev->backbuffer;
    res_addref(dev->rt);
    dev->ds = dev->autodepth;
    if (dev->ds) res_addref(dev->ds);
    set_defaults(dev->autodepth != 0);
    dev->vp_x = dev->vp_y = 0;
    dev->vp_w = w;
    dev->vp_h = h;
    dev->vp_minz = 0;
    dev->vp_maxz = 1;
    scale_mode = -1;  /* the scale follows the new size */
    render_scale_update();
    res_bind_targets();
}

/* ---- IDirect3DDevice8 ---- */

METHOD(dev_QueryInterface, 3) { return E_NOINTERFACE; }
METHOD(dev_AddRef, 1) { return 1; }
METHOD(dev_Release, 1) { return 0; }
METHOD(dev_TestCooperativeLevel, 1) { return 0; }
METHOD(dev_GetAvailableTextureMem, 1) { return 256u << 20; }
METHOD(dev_ResourceManagerDiscardBytes, 2) { return 0; }
METHOD(dev_GetDirect3D, 2) { MEM32(ARG(1)) = d3d_obj; return 0; }
METHOD(dev_GetDeviceCaps, 2) { fill_caps(ARG(1)); return 0; }
METHOD(dev_GetDisplayMode, 2) {
    uint32_t m = ARG(1);
    MEM32(m) = dev->bb_w; MEM32(m + 4) = dev->bb_h; MEM32(m + 8) = 60; MEM32(m + 12) = FMT_X8R8G8B8;
    return 0;
}
METHOD(dev_GetCreationParameters, 2) {
    uint32_t p = ARG(1);
    MEM32(p) = 0; MEM32(p + 4) = 1; MEM32(p + 8) = 0x00010001; MEM32(p + 12) = 0x40;
    return 0;
}
METHOD(dev_SetCursorProperties, 4) { return 0; }
METHOD(dev_SetCursorPosition, 4) { return 0; }
METHOD(dev_ShowCursor, 2) { return 0; }
METHOD(dev_Reset, 2) {
    int was_mt = mt_active;
    if (was_mt) d3d8_mt_stop();
    device_reset(ARG(1));
    if (was_mt) d3d8_mt_start();
    return 0;
}

void ee_frame(void);  /* src/game/ee.c: per-frame Enhanced Edition logic */

static uint16_t gamma_ramp[3][256];
static int gamma_inited, gamma_active, gamma_dirty;
static int ps2_tint = -1;
static int ps2_shadows = -1;
static int fxaa_active = -1;
static GLuint gamma_prog, gamma_fxaa_prog, gamma_vao, gamma_vbo;
static GLuint gamma_fast_prog, gamma_fast_fxaa_prog;
static GLint gamma_loc_u, gamma_loc_tint;
static GLint fxaa_loc_u, fxaa_loc_tint, fxaa_loc_rcp;
static GLint gamma_fast_loc_tint;
static GLint fxaa_fast_loc_tint, fxaa_fast_loc_rcp;
static float gamma_exp[3] = {1.0f, 1.0f, 1.0f};

static int ps2_tint_enabled(void) {
    if (ps2_tint < 0) {
        const char *e = getenv("SH2_PS2_TINT");
        ps2_tint = (e && e[0] == '0' && !e[1]) ? 0 : 1;
    }
    return ps2_tint;
}

static int ps2_shadows_enabled(void) {
    if (ps2_shadows < 0) {
        const char *e = getenv("SH2_PS2_SHADOWS");
        ps2_shadows = (e && e[0] == '1') ? 1 : 0;
    }
    return ps2_shadows;
}

static int fxaa_enabled(void) {
    if (fxaa_active < 0) {
        const char *e = getenv("SH2_FXAA");
        fxaa_active = (e && e[0] == '1') ? 1 : 0;
    }
    return fxaa_active;
}

static GLuint shad_fbo, shad_tex, shad_half_fbo, shad_half_tex, shad_vao, shad_vbo;
static GLuint shad_mask_prog, shad_blur_prog;
static GLint shad_loc_alpha;
static int shad_init_done, in_ambient_shadow;
static uint32_t shad_w, shad_h, shad_hw, shad_hh;

static GLuint compile_simple_prog(const char *vs_src, const char *fs_src, const char *tag) {
    GLuint vs = glCreateShader(GL_VERTEX_SHADER);
    glShaderSource(vs, 1, &vs_src, NULL);
    glCompileShader(vs);
    GLint ok = 0;
    glGetShaderiv(vs, GL_COMPILE_STATUS, &ok);
    if (!ok) {
        char buf[512];
        glGetShaderInfoLog(vs, sizeof buf, NULL, buf);
        fprintf(stderr, "%s VS err: %s\n", tag, buf);
        glDeleteShader(vs);
        return 0;
    }
    GLuint fs = glCreateShader(GL_FRAGMENT_SHADER);
    glShaderSource(fs, 1, &fs_src, NULL);
    glCompileShader(fs);
    glGetShaderiv(fs, GL_COMPILE_STATUS, &ok);
    if (!ok) {
        char buf[512];
        glGetShaderInfoLog(fs, sizeof buf, NULL, buf);
        fprintf(stderr, "%s FS err: %s\n", tag, buf);
        glDeleteShader(vs);
        glDeleteShader(fs);
        return 0;
    }
    GLuint p = glCreateProgram();
    glAttachShader(p, vs);
    glAttachShader(p, fs);
    glLinkProgram(p);
    glGetProgramiv(p, GL_LINK_STATUS, &ok);
    glDeleteShader(vs);
    glDeleteShader(fs);
    if (!ok) {
        char buf[512];
        glGetProgramInfoLog(p, sizeof buf, NULL, buf);
        fprintf(stderr, "%s LINK err: %s\n", tag, buf);
        return 0;
    }
    return p;
}

static void res_tex_size(const Res *s, uint32_t *w, uint32_t *h) {
    const Res *t = s->parent ? s->parent : s;
    *w = t->tw >> s->level ? t->tw >> s->level : 1;
    *h = t->th >> s->level ? t->th >> s->level : 1;
}

static int shad_ensure_fbo(uint32_t w, uint32_t h, GLuint dtex, int dlevel) {
    if (w < 64 || h < 64 || !dtex) {
        static int logged_skip;
        if (!logged_skip) {
            logged_skip = 1;
            fprintf(stderr, "ps2_shad: skip w=%u h=%u dtex=%u\n", w, h, dtex);
        }
        return 0;
    }
    if (!shad_init_done) {
        shad_init_done = 1;
        static const char *vs_src =
            "#version 300 es\n"
            "layout(location = 0) in vec2 a_pos;\n"
            "out vec2 v_uv;\n"
            "void main() {\n"
            "  v_uv = a_pos * 0.5 + 0.5;\n"
            "  gl_Position = vec4(a_pos, 0.0, 1.0);\n"
            "}\n";
        static const char *fs_mask =
            "#version 300 es\n"
            "precision mediump float;\n"
            "out vec4 frag_color;\n"
            "void main() { frag_color = vec4(1.0); }\n";
        static const char *fs_blur =
            "#version 300 es\n"
            "precision mediump float;\n"
            "in vec2 v_uv;\n"
            "uniform sampler2D u_tex;\n"
            "uniform float u_alpha;\n"
            "out vec4 frag_color;\n"
            "void main() {\n"
            "  float s = texture(u_tex, v_uv).r;\n"
            "  frag_color = vec4(0.0, 0.0, 0.0, s * u_alpha);\n"
            "}\n";
        shad_mask_prog = compile_simple_prog(vs_src, fs_mask, "shad_mask");
        shad_blur_prog = compile_simple_prog(vs_src, fs_blur, "shad_blur");
        if (!shad_mask_prog || !shad_blur_prog) return 0;
        gls_use_program(shad_blur_prog);
        glUniform1i(glGetUniformLocation(shad_blur_prog, "u_tex"), 0);
        shad_loc_alpha = glGetUniformLocation(shad_blur_prog, "u_alpha");

        glGenTextures(1, &shad_tex);
        glGenFramebuffers(1, &shad_fbo);
        glGenTextures(1, &shad_half_tex);
        glGenFramebuffers(1, &shad_half_fbo);

        static const float quad[8] = {-1.0f, -1.0f, 1.0f, -1.0f, -1.0f, 1.0f, 1.0f, 1.0f};
        glGenVertexArrays(1, &shad_vao);
        glBindVertexArray(shad_vao);
        glGenBuffers(1, &shad_vbo);
        glBindBuffer(GL_ARRAY_BUFFER, shad_vbo);
        glBufferData(GL_ARRAY_BUFFER, sizeof quad, quad, GL_STATIC_DRAW);
        glEnableVertexAttribArray(0);
        glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 0, 0);
        glBindVertexArray(dev->vao);
        gls.array_buf = UNSET;
    }
    if (!shad_mask_prog || !shad_blur_prog) return 0;

    static GLuint shad_last_dtex;
    static int shad_last_dlevel = -1;
    if (shad_w != w || shad_h != h) {
        shad_w = w;
        shad_h = h;
        shad_hw = w / 2u ? w / 2u : 1u;
        shad_hh = h / 2u ? h / 2u : 1u;
        shad_last_dtex = 0;
        shad_last_dlevel = -1;
        gls_bind_texture(0, GL_TEXTURE_2D, shad_tex);
        if (dev) dev->tex_dirty_mask |= 1u;
        glTexImage2D(GL_TEXTURE_2D, 0, GL_R8, (GLsizei)shad_w, (GLsizei)shad_h, 0, GL_RED, GL_UNSIGNED_BYTE, NULL);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);

        gls_bind_texture(0, GL_TEXTURE_2D, shad_half_tex);
        glTexImage2D(GL_TEXTURE_2D, 0, GL_R8, (GLsizei)shad_hw, (GLsizei)shad_hh, 0, GL_RED, GL_UNSIGNED_BYTE, NULL);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
        gls_bind_framebuffer(GL_DRAW_FRAMEBUFFER, shad_half_fbo);
        glFramebufferTexture2D(GL_DRAW_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, shad_half_tex, 0);
    }

    gls_bind_framebuffer(GL_FRAMEBUFFER, shad_fbo);
    if (shad_last_dtex == dtex && shad_last_dlevel == dlevel) return 1;
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, shad_tex, 0);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_DEPTH_STENCIL_ATTACHMENT, GL_TEXTURE_2D, dtex, dlevel);
    GLenum fbo_st = glCheckFramebufferStatus(GL_FRAMEBUFFER);
    if (fbo_st != GL_FRAMEBUFFER_COMPLETE) {
        static int logged_fbo;
        if (!logged_fbo) {
            logged_fbo = 1;
            fprintf(stderr, "ps2_shad: fbo incomplete %04X (%ux%u dtex=%u lvl=%d)\n", fbo_st, shad_w, shad_h, dtex, dlevel);
        }
        gls_bind_framebuffer(GL_FRAMEBUFFER, dev->fbo);
        return 0;
    }
    shad_last_dtex = dtex;
    shad_last_dlevel = dlevel;
    {
        static int logged_ok;
        if (!logged_ok) {
            logged_ok = 1;
            fprintf(stderr, "ps2_shad: ready %ux%u dtex=%u lvl=%d\n", shad_w, shad_h, dtex, dlevel);
        }
    }
    return 1;
}

static void shad_downsample_half(void) {
    gls_bind_framebuffer(GL_READ_FRAMEBUFFER, shad_fbo);
    gls_bind_framebuffer(GL_DRAW_FRAMEBUFFER, shad_half_fbo);
#ifdef SH2_GLES
    if (p_glInvalidateFramebuffer) {
        static const GLenum c0 = GL_COLOR_ATTACHMENT0;
        glInvalidateFramebuffer(GL_DRAW_FRAMEBUFFER, 1, &c0);
    }
#endif
    glBlitFramebuffer(0, 0, (GLint)shad_w, (GLint)shad_h, 0, 0, (GLint)shad_hw, (GLint)shad_hh,
                      GL_COLOR_BUFFER_BIT, GL_LINEAR);
}

static int ps2_soft_shadow_draw_ref(float alpha, GLint ref) {
    (void)ref;
    Res *rt = res_of(dev->rt);
    Res *ds = res_of(dev->ds);
    GLuint dtex = ds ? (ds->parent ? ds->parent->tex : ds->tex) : 0;
    if (!rt || !ds || !dtex) return 0;
    uint32_t rw, rh, dw, dh;
    res_tex_size(rt, &rw, &rh);
    res_tex_size(ds, &dw, &dh);

    if (!shad_ensure_fbo(dw, dh, dtex, ds->level)) return 0;

    /* 1. Resolve stencil (!= 0) into shad_tex */
    gls_bind_framebuffer(GL_FRAMEBUFFER, shad_fbo);
    gls_enable(GL_SCISSOR_TEST, 0);
    gls_enable(GL_DEPTH_TEST, 0);
    gls_enable(GL_CULL_FACE, 0);
    gls_depth_mask(0);
    gls_color_mask(1, 1, 1, 1);

    gls_viewport(0, 0, (GLint)shad_w, (GLint)shad_h);
    glClearColor(0.0f, 0.0f, 0.0f, 0.0f);
    glClear(GL_COLOR_BUFFER_BIT);
    gls.clear_set = 0;

    gls_enable(GL_BLEND, 0);
    gls_enable(GL_STENCIL_TEST, 1);
    glStencilFunc(GL_NOTEQUAL, 0, 0xFF);
    glStencilOpSeparate(GL_FRONT_AND_BACK, GL_KEEP, GL_KEEP, GL_KEEP);
    gls_stencil_mask(0);

    gls_use_program(shad_mask_prog);
    glBindVertexArray(shad_vao);
    glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);

    /* 2. Clear stencil so hard darkening quad re-drawing is avoided */
    gls_stencil_mask(0xFF);
    glClearStencil(0);
    glClear(GL_STENCIL_BUFFER_BIT);

    /* 3. Downsample to half-res and composite softened mask back onto main FBO with 1 bilinear tap */
    shad_downsample_half();
    gls_bind_framebuffer(GL_FRAMEBUFFER, dev->fbo);
    gls_viewport(0, 0, (GLint)rw, (GLint)rh);
    gls_enable(GL_STENCIL_TEST, 0);
    gls_enable(GL_BLEND, 1);
    glBlendFuncSeparate(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA, GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
    glBlendEquation(GL_FUNC_ADD);
    gls.blend_src = gls.blend_dst = gls.blend_eq = UNSET;
    gls.sfunc = gls.sref = gls.smask = gls.sop[0] = gls.sop[1] = gls.sop[2] = UNSET;

    gls_use_program(shad_blur_prog);
    glUniform1f(shad_loc_alpha, alpha);
    gls_bind_texture(0, GL_TEXTURE_2D, shad_half_tex);
    if (dev) dev->tex_dirty_mask |= 1u;
    glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);

    glBindVertexArray(dev->vao);
    dev->vp_gen++;
    dev->rs_gen++;
    dev->shader_key_gen++;
    gls.program = UNSET;
    return 1;
}

int d3d8_soft_shadow_resolve(void) {
    if (!ps2_shadows_enabled() || !dev) return 0;
    return ps2_soft_shadow_draw_ref(0.60f, 0);
}

void d3d8_ambient_shadow_begin(void) {
    static int logged_ab;
    Res *rt = dev ? res_of(dev->rt) : NULL;
    Res *ds = dev ? res_of(dev->ds) : NULL;
    GLuint dtex = ds ? (ds->parent ? ds->parent->tex : ds->tex) : 0;
    if (!logged_ab) {
        logged_ab = 1;
        fprintf(stderr, "ps2_shad: ambient_begin on=%d rt=%p ds=%p dtex=%u\n",
                ps2_shadows_enabled(), (void *)rt, (void *)ds, dtex);
    }
    in_ambient_shadow = 0;
    if (!ps2_shadows_enabled() || !rt || !ds || !dtex) return;
    uint32_t dw, dh;
    res_tex_size(ds, &dw, &dh);
    if (!shad_ensure_fbo(dw, dh, dtex, ds->level)) return;

    gls_enable(GL_SCISSOR_TEST, 0);
    gls_color_mask(1, 1, 1, 1);
    gls_viewport(0, 0, (GLint)shad_w, (GLint)shad_h);
    glClearColor(0.0f, 0.0f, 0.0f, 0.0f);
    glClear(GL_COLOR_BUFFER_BIT);
    gls.clear_set = 0;
    in_ambient_shadow = 1;
    dev->rs_gen++;
}

void d3d8_ambient_shadow_end(void) {
    if (!in_ambient_shadow) return;
    in_ambient_shadow = 0;
    Res *rt = res_of(dev->rt);
    if (!rt) {
        gls_bind_framebuffer(GL_FRAMEBUFFER, dev->fbo);
        dev->rs_gen++;
        return;
    }
    uint32_t rw, rh;
    res_tex_size(rt, &rw, &rh);

    shad_downsample_half();
    gls_bind_framebuffer(GL_FRAMEBUFFER, dev->fbo);
    gls_viewport(0, 0, (GLint)rw, (GLint)rh);
    gls_enable(GL_SCISSOR_TEST, 0);
    gls_enable(GL_DEPTH_TEST, 0);
    gls_enable(GL_CULL_FACE, 0);
    gls_enable(GL_STENCIL_TEST, 0);
    gls_depth_mask(0);
    gls_color_mask(1, 1, 1, 1);
    gls_enable(GL_BLEND, 1);
    glBlendFuncSeparate(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA, GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
    glBlendEquation(GL_FUNC_ADD);
    gls.blend_src = gls.blend_dst = gls.blend_eq = UNSET;
    gls.sfunc = gls.sref = gls.smask = gls.sop[0] = gls.sop[1] = gls.sop[2] = UNSET;

    gls_use_program(shad_blur_prog);
    glUniform1f(shad_loc_alpha, 0.65f);
    gls_bind_texture(0, GL_TEXTURE_2D, shad_half_tex);
    if (dev) dev->tex_dirty_mask |= 1u;
    glBindVertexArray(shad_vao);
    glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);

    glBindVertexArray(dev->vao);
    dev->vp_gen++;
    dev->rs_gen++;
}

static void gamma_init_default(void) {
    if (gamma_inited) return;
    gamma_inited = 1;
    for (int c = 0; c < 3; c++)
        for (int i = 0; i < 256; i++) gamma_ramp[c][i] = (uint16_t)(i * 257);
}

static int present_with_gamma(GLuint tex, int dx, int dy, int dw, int dh, uint32_t src_w, uint32_t src_h) {
    static const char *vs_src =
        "#version 300 es\n"
        "layout(location = 0) in vec2 a_pos;\n"
        "out vec2 v_uv;\n"
        "void main() {\n"
        "  v_uv = vec2(a_pos.x * 0.5 + 0.5, 0.5 - a_pos.y * 0.5);\n"
        "  gl_Position = vec4(a_pos, 0.0, 1.0);\n"
        "}\n";
    static const char *vs_fxaa_src =
        "#version 300 es\n"
        "layout(location = 0) in vec2 a_pos;\n"
        "uniform highp vec2 u_rcp_res;\n"
        "out highp vec2 v_uv;\n"
        "out highp vec4 v_uv01;\n"
        "out highp vec4 v_uv23;\n"
        "void main() {\n"
        "  highp vec2 uv = vec2(a_pos.x * 0.5 + 0.5, 0.5 - a_pos.y * 0.5);\n"
        "  highp vec2 h = u_rcp_res * 0.5;\n"
        "  v_uv = uv;\n"
        "  v_uv01 = vec4(uv - h, uv + h);\n"
        "  v_uv23 = vec4(uv + vec2(h.x, -h.y), uv + vec2(-h.x, h.y));\n"
        "  gl_Position = vec4(a_pos, 0.0, 1.0);\n"
        "}\n";

    if (!gamma_vao) {
        static const float quad[8] = {-1.0f, -1.0f, 1.0f, -1.0f, -1.0f, 1.0f, 1.0f, 1.0f};
        glGenVertexArrays(1, &gamma_vao);
        glBindVertexArray(gamma_vao);
        glGenBuffers(1, &gamma_vbo);
        glBindBuffer(GL_ARRAY_BUFFER, gamma_vbo);
        glBufferData(GL_ARRAY_BUFFER, sizeof quad, quad, GL_STATIC_DRAW);
        glEnableVertexAttribArray(0);
        glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 0, 0);
        glBindVertexArray(dev->vao);
        gls.array_buf = UNSET;
    }

    if (gamma_active && gamma_dirty) {
        gamma_dirty = 0;
        for (int c = 0; c < 3; c++) {
            float mid = (float)gamma_ramp[c][128] / 65535.0f;
            if (mid < 0.30f) mid = 0.30f;
            if (mid > 0.70f) mid = 0.70f;
            float e = log2f(mid) / log2f(128.0f / 255.0f);
            if (e < 0.75f) e = 0.75f;
            if (e > 1.30f) e = 1.30f;
            gamma_exp[c] = e;
        }
    }
    int eff_gamma = gamma_active &&
        (fabsf(gamma_exp[0] - 1.0f) >= 0.01f || fabsf(gamma_exp[1] - 1.0f) >= 0.01f || fabsf(gamma_exp[2] - 1.0f) >= 0.01f);

    int use_fxaa = fxaa_enabled();
    GLuint prog = 0;
    GLint loc_tint = -1, loc_rcp = -1, loc_u = -1;
    static struct { uint32_t w, h; int tint, valid; float g[3]; } present_ucache[4];
    int uidx = (eff_gamma ? 2 : 0) | (use_fxaa ? 1 : 0);

    if (!eff_gamma) {
        prog = use_fxaa ? gamma_fast_fxaa_prog : gamma_fast_prog;
        if (!prog) {
            static const char *fs_fast_src =
                "#version 300 es\n"
                "precision mediump float;\n"
                "in highp vec2 v_uv;\n"
                "uniform sampler2D u_tex;\n"
                "uniform vec4 u_tint;\n"
                "out vec4 frag_color;\n"
                "void main() {\n"
                "  vec3 c = texture(u_tex, v_uv).rgb;\n"
                "  frag_color = vec4(clamp(c * u_tint.rgb, 0.0, 1.0), 1.0);\n"
                "}\n";

            static const char *fs_fast_fxaa_src =
                "#version 300 es\n"
                "precision mediump float;\n"
                "in highp vec2 v_uv;\n"
                "in highp vec4 v_uv01;\n"
                "in highp vec4 v_uv23;\n"
                "uniform sampler2D u_tex;\n"
                "uniform vec4 u_tint;\n"
                "uniform highp vec2 u_rcp_res;\n"
                "out vec4 frag_color;\n"
                "float luma(vec3 c) {\n"
                "  return dot(c, vec3(0.299, 0.587, 0.114));\n"
                "}\n"
                "vec3 apply_fxaa(sampler2D tex, highp vec2 uv, highp vec4 uv01, highp vec4 uv23) {\n"
                "  vec3 rgbM = texture(tex, uv).rgb;\n"
                "  vec3 rgbNW = texture(tex, uv01.xy).rgb;\n"
                "  vec3 rgbNE = texture(tex, uv23.xy).rgb;\n"
                "  vec3 rgbSW = texture(tex, uv23.zw).rgb;\n"
                "  vec3 rgbSE = texture(tex, uv01.zw).rgb;\n"
                "  float lumaM  = luma(rgbM);\n"
                "  float lumaNW = luma(rgbNW);\n"
                "  float lumaNE = luma(rgbNE);\n"
                "  float lumaSW = luma(rgbSW);\n"
                "  float lumaSE = luma(rgbSE);\n"
                "  float lumaMin = min(lumaM, min(min(lumaNW, lumaNE), min(lumaSW, lumaSE)));\n"
                "  float lumaMax = max(lumaM, max(max(lumaNW, lumaNE), max(lumaSW, lumaSE)));\n"
                "  float lumaRange = lumaMax - lumaMin;\n"
                "  if (lumaRange < max(0.055, lumaMax * 0.125)) return rgbM;\n"
                "  vec3 avg = 0.25 * (rgbNW + rgbNE + rgbSW + rgbSE);\n"
                "  float k = clamp((lumaRange - 0.055) / max(lumaMax, 0.125), 0.0, 0.5);\n"
                "  return mix(rgbM, avg, k);\n"
                "}\n"
                "void main() {\n"
                "  vec3 c = apply_fxaa(u_tex, v_uv, v_uv01, v_uv23);\n"
                "  frag_color = vec4(clamp(c * u_tint.rgb, 0.0, 1.0), 1.0);\n"
                "}\n";

            GLuint p = compile_simple_prog(use_fxaa ? vs_fxaa_src : vs_src, use_fxaa ? fs_fast_fxaa_src : fs_fast_src, use_fxaa ? "gamma_fast_fxaa" : "gamma_fast");
            if (!p) return 0;
            if (use_fxaa) {
                gamma_fast_fxaa_prog = prog = p;
                fxaa_fast_loc_tint = glGetUniformLocation(prog, "u_tint");
                fxaa_fast_loc_rcp = glGetUniformLocation(prog, "u_rcp_res");
            } else {
                gamma_fast_prog = prog = p;
                gamma_fast_loc_tint = glGetUniformLocation(prog, "u_tint");
            }
            gls_use_program(prog);
            glUniform1i(glGetUniformLocation(prog, "u_tex"), 0);
            present_ucache[uidx].valid = 0;
        }
        loc_tint = use_fxaa ? fxaa_fast_loc_tint : gamma_fast_loc_tint;
        loc_rcp = use_fxaa ? fxaa_fast_loc_rcp : -1;
    } else {
        prog = use_fxaa ? gamma_fxaa_prog : gamma_prog;
        if (!prog) {
            static const char *fs_src =
                "#version 300 es\n"
                "precision mediump float;\n"
                "in highp vec2 v_uv;\n"
                "uniform sampler2D u_tex;\n"
                "uniform vec4 u_gamma;\n"
                "uniform vec4 u_tint;\n"
                "out vec4 frag_color;\n"
                "void main() {\n"
                "  vec3 c = max(texture(u_tex, v_uv).rgb, vec3(0.0));\n"
                "  frag_color = vec4(clamp(pow(c, u_gamma.rgb) * u_tint.rgb, 0.0, 1.0), 1.0);\n"
                "}\n";

            static const char *fs_fxaa_src =
                "#version 300 es\n"
                "precision mediump float;\n"
                "in highp vec2 v_uv;\n"
                "in highp vec4 v_uv01;\n"
                "in highp vec4 v_uv23;\n"
                "uniform sampler2D u_tex;\n"
                "uniform vec4 u_gamma;\n"
                "uniform vec4 u_tint;\n"
                "uniform highp vec2 u_rcp_res;\n"
                "out vec4 frag_color;\n"
                "float luma(vec3 c) {\n"
                "  return dot(c, vec3(0.299, 0.587, 0.114));\n"
                "}\n"
                "vec3 apply_fxaa(sampler2D tex, highp vec2 uv, highp vec4 uv01, highp vec4 uv23) {\n"
                "  vec3 rgbM = texture(tex, uv).rgb;\n"
                "  vec3 rgbNW = texture(tex, uv01.xy).rgb;\n"
                "  vec3 rgbNE = texture(tex, uv23.xy).rgb;\n"
                "  vec3 rgbSW = texture(tex, uv23.zw).rgb;\n"
                "  vec3 rgbSE = texture(tex, uv01.zw).rgb;\n"
                "  float lumaM  = luma(rgbM);\n"
                "  float lumaNW = luma(rgbNW);\n"
                "  float lumaNE = luma(rgbNE);\n"
                "  float lumaSW = luma(rgbSW);\n"
                "  float lumaSE = luma(rgbSE);\n"
                "  float lumaMin = min(lumaM, min(min(lumaNW, lumaNE), min(lumaSW, lumaSE)));\n"
                "  float lumaMax = max(lumaM, max(max(lumaNW, lumaNE), max(lumaSW, lumaSE)));\n"
                "  float lumaRange = lumaMax - lumaMin;\n"
                "  if (lumaRange < max(0.055, lumaMax * 0.125)) return rgbM;\n"
                "  vec3 avg = 0.25 * (rgbNW + rgbNE + rgbSW + rgbSE);\n"
                "  float k = clamp((lumaRange - 0.055) / max(lumaMax, 0.125), 0.0, 0.5);\n"
                "  return mix(rgbM, avg, k);\n"
                "}\n"
                "void main() {\n"
                "  vec3 c = max(apply_fxaa(u_tex, v_uv, v_uv01, v_uv23), vec3(0.0));\n"
                "  frag_color = vec4(clamp(pow(c, u_gamma.rgb) * u_tint.rgb, 0.0, 1.0), 1.0);\n"
                "}\n";

            GLuint p = compile_simple_prog(use_fxaa ? vs_fxaa_src : vs_src, use_fxaa ? fs_fxaa_src : fs_src, use_fxaa ? "gamma_fxaa" : "gamma");
            if (!p) return 0;
            if (use_fxaa) {
                gamma_fxaa_prog = prog = p;
                fxaa_loc_u = glGetUniformLocation(prog, "u_gamma");
                fxaa_loc_tint = glGetUniformLocation(prog, "u_tint");
                fxaa_loc_rcp = glGetUniformLocation(prog, "u_rcp_res");
            } else {
                gamma_prog = prog = p;
                gamma_loc_u = glGetUniformLocation(prog, "u_gamma");
                gamma_loc_tint = glGetUniformLocation(prog, "u_tint");
            }
            gls_use_program(prog);
            glUniform1i(glGetUniformLocation(prog, "u_tex"), 0);
            present_ucache[uidx].valid = 0;
        }
        loc_tint = use_fxaa ? fxaa_loc_tint : gamma_loc_tint;
        loc_rcp = use_fxaa ? fxaa_loc_rcp : -1;
        loc_u = use_fxaa ? fxaa_loc_u : gamma_loc_u;
    }

    gls_use_program(prog);
    int tint_on = ps2_tint_enabled();
    uint32_t rw_u = src_w ? src_w : 640u, rh_u = src_h ? src_h : 480u;
    if (use_fxaa && loc_rcp >= 0 && (!present_ucache[uidx].valid || present_ucache[uidx].w != rw_u || present_ucache[uidx].h != rh_u)) {
        glUniform2f(loc_rcp, 1.0f / (float)rw_u, 1.0f / (float)rh_u);
        present_ucache[uidx].w = rw_u;
        present_ucache[uidx].h = rh_u;
    }
    if (eff_gamma && loc_u >= 0 && (!present_ucache[uidx].valid ||
        present_ucache[uidx].g[0] != gamma_exp[0] || present_ucache[uidx].g[1] != gamma_exp[1] || present_ucache[uidx].g[2] != gamma_exp[2])) {
        const float ug[4] = {gamma_exp[0], gamma_exp[1], gamma_exp[2], 1.0f};
        glUniform4fv(loc_u, 1, ug);
        present_ucache[uidx].g[0] = gamma_exp[0];
        present_ucache[uidx].g[1] = gamma_exp[1];
        present_ucache[uidx].g[2] = gamma_exp[2];
    }
    if (loc_tint >= 0 && (!present_ucache[uidx].valid || present_ucache[uidx].tint != tint_on)) {
        const float ug0[4] = {1.0f, 1.0f, 1.0f, 1.0f};
        const float ut0[4] = {0.92f, 0.98f, 1.06f, 1.0f};
        glUniform4fv(loc_tint, 1, tint_on ? ut0 : ug0);
        present_ucache[uidx].tint = tint_on;
    }
    present_ucache[uidx].valid = 1;

    static GLuint present_sampler;
    if (!present_sampler) {
        glGenSamplers(1, &present_sampler);
        glSamplerParameteri(present_sampler, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
        glSamplerParameteri(present_sampler, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
        glSamplerParameteri(present_sampler, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
        glSamplerParameteri(present_sampler, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    }

    gls_enable(GL_BLEND, 0);
    gls_enable(GL_DEPTH_TEST, 0);
    gls_enable(GL_CULL_FACE, 0);
    gls_enable(GL_STENCIL_TEST, 0);
    gls_color_mask(1, 1, 1, 1);
    gls_viewport(dx, dy, dw, dh);
    glActiveTexture(GL_TEXTURE0);
    glBindTexture(GL_TEXTURE_2D, tex);
    gls.active_unit = 0;
    gls.tex[0][0] = tex;
    glBindSampler(0, present_sampler);
    glBindVertexArray(gamma_vao);
    cur_fmt_vao = NULL;
    gls.elem_buf = UNSET;
    glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
    shader_restore_sampler0();
    glBindVertexArray(dev->vao);
    dev->tex_dirty_mask |= 1u;
    return 1;
}

extern volatile int g_sh2_take_shot;

static void save_hotkey_screenshot(int w, int h) {
    if (w <= 0 || h <= 0) return;
    mkdir("../screenshots", 0755);
    static int next_idx = 1;
    char path[512];
    for (; next_idx < 10000; next_idx++) {
        snprintf(path, sizeof path, "../screenshots/shot_%04d.bmp", next_idx);
        FILE *chk = fopen(path, "rb");
        if (!chk) break;
        fclose(chk);
    }
    uint8_t *rgba = malloc((size_t)w * (size_t)h * 4);
    if (!rgba) return;
    gls_bind_framebuffer(GL_READ_FRAMEBUFFER, 0);
    glPixelStorei(GL_PACK_ALIGNMENT, 1);
    glReadPixels(0, 0, w, h, GL_RGBA, GL_UNSIGNED_BYTE, rgba);
    uint32_t row_stride = ((uint32_t)w * 3u + 3u) & ~3u;
    uint32_t img_size = row_stride * (uint32_t)h;
    uint8_t *bgr = calloc(1, img_size);
    if (bgr) {
        for (int y = 0; y < h; y++) {
            const uint8_t *src = rgba + (size_t)y * (size_t)w * 4;
            uint8_t *dst = bgr + (size_t)y * row_stride;
            for (int x = 0; x < w; x++) {
                dst[x * 3 + 0] = src[x * 4 + 2];
                dst[x * 3 + 1] = src[x * 4 + 1];
                dst[x * 3 + 2] = src[x * 4 + 0];
            }
        }
        FILE *f = fopen(path, "wb");
        if (f) {
            uint32_t file_size = 54u + img_size;
            uint8_t hdr[54] = {
                'B', 'M',
                (uint8_t)file_size, (uint8_t)(file_size >> 8), (uint8_t)(file_size >> 16), (uint8_t)(file_size >> 24),
                0, 0, 0, 0,
                54, 0, 0, 0,
                40, 0, 0, 0,
                (uint8_t)w, (uint8_t)(w >> 8), (uint8_t)(w >> 16), (uint8_t)(w >> 24),
                (uint8_t)h, (uint8_t)(h >> 8), (uint8_t)(h >> 16), (uint8_t)(h >> 24),
                1, 0, 24, 0,
                0, 0, 0, 0,
                (uint8_t)img_size, (uint8_t)(img_size >> 8), (uint8_t)(img_size >> 16), (uint8_t)(img_size >> 24),
            };
            fwrite(hdr, 1, 54, f);
            fwrite(bgr, 1, img_size, f);
            fclose(f);
            rt_log("screenshot saved: %s (%dx%d)", path, w, h);
            next_idx++;
        }
        free(bgr);
    }
    free(rgba);
}

static void present_do_gl(int take_shot) {
    Uint64 dt0 = stats_on ? SDL_GetPerformanceCounter() : 0;
    int ww, wh;
    SDL_GL_GetDrawableSize(rt_window, &ww, &wh);
    Res *bb = res_of(dev->backbuffer);
#ifdef SH2_GLES
    if (p_glInvalidateFramebuffer && dev->ds && dev->fbo) {
        static const GLenum ds_att[2] = {GL_DEPTH_ATTACHMENT, GL_STENCIL_ATTACHMENT};
        gls_bind_framebuffer(GL_DRAW_FRAMEBUFFER, dev->fbo);
        glInvalidateFramebuffer(GL_DRAW_FRAMEBUFFER, 2, ds_att);
    }
#endif
    GLuint tex = res_swap_front();
    gls_bind_framebuffer(GL_DRAW_FRAMEBUFFER, 0);
    gls_enable(GL_SCISSOR_TEST, 0);
    /* Keep the game's aspect ratio inside the window; rows flip because the window's row 0 is its bottom. */
    float s = fminf((float)ww / bb->w, (float)wh / bb->h);
    int dw = bb->w * s, dh = bb->h * s, dx = (ww - dw) / 2, dy = (wh - dh) / 2;
    if (dx > 0 || dy > 0 || dw < ww || dh < wh) {
#ifdef SH2_GLES
        if (p_glInvalidateFramebuffer) {
            static const GLenum ds0[2] = {GL_DEPTH, GL_STENCIL};
            glInvalidateFramebuffer(GL_DRAW_FRAMEBUFFER, 2, ds0);
        }
#endif
        gls_clear_color(0, 0, 0, 1);
        glClear(GL_COLOR_BUFFER_BIT);
    }
#ifdef SH2_GLES
    else if (p_glInvalidateFramebuffer) {
        static const GLenum all0[3] = {GL_COLOR, GL_DEPTH, GL_STENCIL};
        glInvalidateFramebuffer(GL_DRAW_FRAMEBUFFER, 3, all0);
    }
#endif
    if ((!gamma_active && !ps2_tint_enabled() && !fxaa_enabled()) || !present_with_gamma(tex, dx, dy, dw, dh, bb->tw, bb->th)) {
        if (!present_fbo) glGenFramebuffers(1, &present_fbo);
        gls_bind_framebuffer(GL_READ_FRAMEBUFFER, present_fbo);
        if (present_tex != tex) {
            glFramebufferTexture2D(GL_READ_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, tex, 0);
            present_tex = tex;
        }
        gls_bind_framebuffer(GL_DRAW_FRAMEBUFFER, 0);
        glBlitFramebuffer(0, 0, bb->tw, bb->th, dx, dy + dh, dx + dw, dy, GL_COLOR_BUFFER_BIT, GL_LINEAR);
    }
    static int frame;
    /* debugging: SH2_SHOT=dir writes frames 0-9, then every SH2_SHOT_EVERY-th (30), as PPM */
    static const char *shot, *every;
    static int env_read;
    if (!env_read) { env_read = 1; shot = getenv("SH2_SHOT"); every = getenv("SH2_SHOT_EVERY"); }
    if (shot && (frame++ < 10 || frame % (every ? atoi(every) : 30) == 1)) {
        char path[512];
        snprintf(path, sizeof path, "%s/frame%05d.ppm", shot, frame - 1);
#ifdef SH2_GLES
        uint8_t *px = malloc(bb->tw * bb->th * 4);
        glPixelStorei(GL_PACK_ALIGNMENT, 1);
        glReadPixels(0, 0, bb->tw, bb->th, GL_RGBA, GL_UNSIGNED_BYTE, px);
        for (uint32_t i = 0, j = 0; i < bb->tw * bb->th; i++, j += 4) { px[i * 3] = px[j]; px[i * 3 + 1] = px[j + 1]; px[i * 3 + 2] = px[j + 2]; }
        FILE *f = fopen(path, "wb");
        if (f) { fprintf(f, "P6 %u %u 255\n", bb->tw, bb->th); fwrite(px, 3, bb->tw * bb->th, f); fclose(f); }
        free(px);
#else
        uint8_t *px = malloc(bb->tw * bb->th * 3);
        glPixelStorei(GL_PACK_ALIGNMENT, 1);
        glReadPixels(0, 0, bb->tw, bb->th, GL_RGB, GL_UNSIGNED_BYTE, px);
        FILE *f = fopen(path, "wb");
        if (f) { fprintf(f, "P6 %u %u 255\n", bb->tw, bb->th); fwrite(px, 3, bb->tw * bb->th, f); fclose(f); }
        free(px);
#endif
    }
    if (take_shot) save_hotkey_screenshot(ww, wh);
    if (dt0) draw_ticks += SDL_GetPerformanceCounter() - dt0;
    Uint64 t_pre = stats_on ? SDL_GetPerformanceCounter() : 0;
    SDL_GL_SwapWindow(rt_window);
    if (stats_on) {
        Uint64 dt = SDL_GetPerformanceCounter() - t_pre;
        mt_r_swap_ticks += dt;
        static Uint64 freq;
        if (!freq) freq = SDL_GetPerformanceFrequency();
        double sms = (double)dt * 1000.0 / freq;
        if (sms > mt_r_worst_swap) mt_r_worst_swap = sms;
    }
    render_scale_update();
    res_bind_targets();
}

METHOD(dev_Present, 5) {
    up_batch_sync();
    static Uint64 perf_freq, perf_prev, stat_t0;
    static int env_stats_read, stats, sync_frame, stat_frames;
    static double sum_cpu, sum_wait, worst_ms, worst_cpu, worst_wait;
    if (!env_stats_read) { env_stats_read = 1; stats = getenv("SH2_STATS") != NULL; sync_frame = getenv("SH2_MT_SYNC_FRAME") != NULL; stats_on = stats; sh2_stats_on = stats; }
    if (!perf_freq) perf_freq = SDL_GetPerformanceFrequency();
    stats_on = stats;
    sh2_stats_on = stats;
    Uint64 ee_t0 = stats ? sh2_fast_ticks() : 0;
    ee_frame();
    if (ee_t0) c0_ee_ticks += sh2_fast_ticks() - ee_t0;
    rt_frame++;
    int take_shot = g_sh2_take_shot;
    if (take_shot) g_sh2_take_shot = 0;

    if (mt_active) {
        uint32_t *p = cmd_alloc(CMD_PRESENT, 4);
        *p = (uint32_t)take_shot;
        int sync_stats = sync_frame || (stats && (stat_frames + 1 == 120));
        Uint64 t_pre = stats ? SDL_GetPerformanceCounter() : 0;
        mt_submit(sync_stats);
        if (sync_frame) {
            static int logged_diff;
            if (!logged_diff) {
                if (memcmp(gdev->rs, r_dev.rs, sizeof gdev->rs)) { logged_diff = 1; rt_log("MT DIFF: rs"); }
                else if (memcmp(gdev->world, r_dev.world, sizeof gdev->world)) { logged_diff = 1; rt_log("MT DIFF: world"); }
                else if (memcmp(gdev->view, r_dev.view, sizeof gdev->view)) { logged_diff = 1; rt_log("MT DIFF: view"); }
                else if (memcmp(gdev->proj, r_dev.proj, sizeof gdev->proj)) { logged_diff = 1; rt_log("MT DIFF: proj"); }
                else if (memcmp(gdev->vsc, r_dev.vsc, sizeof gdev->vsc)) { logged_diff = 1; rt_log("MT DIFF: vsc"); }
                else if (memcmp(gdev->psc, r_dev.psc, sizeof gdev->psc)) { logged_diff = 1; rt_log("MT DIFF: psc"); }
                else if (gdev->vs != r_dev.vs || gdev->ps != r_dev.ps) { logged_diff = 1; rt_log("MT DIFF: vs/ps"); }
                else if (memcmp(gdev->stream, r_dev.stream, sizeof gdev->stream) || gdev->stream_mask != r_dev.stream_mask) { logged_diff = 1; rt_log("MT DIFF: stream"); }
                else if (gdev->ib != r_dev.ib || gdev->base_vertex != r_dev.base_vertex) { logged_diff = 1; rt_log("MT DIFF: ib"); }
                else if (memcmp(gdev->tss, r_dev.tss, sizeof gdev->tss)) { logged_diff = 1; rt_log("MT DIFF: tss"); }
                else if (memcmp(gdev->light, r_dev.light, sizeof gdev->light) || memcmp(gdev->light_on, r_dev.light_on, sizeof gdev->light_on)) { logged_diff = 1; rt_log("MT DIFF: light"); }
                else if (gdev->rt != r_dev.rt || gdev->ds != r_dev.ds) { logged_diff = 1; rt_log("MT DIFF: rt/ds"); }
            }
        }
        if (stats) {
            Uint64 t_post = SDL_GetPerformanceCounter();
            double wait_ms = (double)(t_post - t_pre) * 1000.0 / perf_freq;
            double frame_ms = perf_prev ? (double)(t_post - perf_prev) * 1000.0 / perf_freq : wait_ms;
            double cpu_ms = frame_ms > wait_ms ? frame_ms - wait_ms : 0.0;
            perf_prev = t_post;
            sum_cpu += cpu_ms;
            sum_wait += wait_ms;
            if (frame_ms > worst_ms) { worst_ms = frame_ms; worst_cpu = cpu_ms; worst_wait = wait_ms; }
            if (++stat_frames == 120) {
                extern uint64_t sh2_main_sleep_ns;
                Uint64 now = SDL_GetTicks64();
                if (stat_t0) {
                    double ws = (now - stat_t0) / 1000.0;
                    double avg_cpu = sum_cpu / 120.0;
                    double avg_draw = perf_freq ? (double)draw_ticks * 1000.0 / (perf_freq * 120.0) : 0.0;
                    double avg_swap = perf_freq ? (double)mt_r_swap_ticks * 1000.0 / (perf_freq * 120.0) : 0.0;
                    double avg_sleep = sh2_main_sleep_ns / (1e6 * 120.0);
                    double avg_game = avg_cpu > avg_sleep ? avg_cpu - avg_sleep : 0.0;
                    rt_log("stats: %.1f fps, guest heap %u MB, tex %.1f MB/s, vb %.1f MB/s, draws %.0f/frame",
                           120000.0 / (now - stat_t0), rt_heap_used() >> 20,
                           ws > 0 ? up_tex_bytes / (ws * 1e6) : 0, ws > 0 ? up_vb_bytes / (ws * 1e6) : 0,
                           up_draws / 120.0);
                    rt_log("perf: worst %.1f ms (cpu %.1f, wait %.1f, rswap %.1f), avg cpu %.1f (game %.1f, sleep %.1f, wait %.1f), render (draw %.1f, swap %.1f), draws %.0f, vb_buf %.1f, vb_up %.1f MB/s, syncs %u (%u/%u/%u/%u/%u/%u)",
                           worst_ms, worst_cpu, worst_wait, mt_r_worst_swap, avg_cpu, avg_game, avg_sleep, sum_wait / 120.0,
                           avg_draw, avg_swap, up_draws / 120.0,
                           ws > 0 ? up_vb_buf_bytes / (ws * 1e6) : 0, ws > 0 ? up_vb_ring_bytes / (ws * 1e6) : 0,
                           mt_sync_count, mt_sync_why[0], mt_sync_why[1], mt_sync_why[2], mt_sync_why[3], mt_sync_why[4], mt_sync_why[5]);
                    {
                        double fdiv = (double)sh2_fast_freq() * 120.0 / 1000.0;
                        double ee_ms = (double)c0_ee_ticks / fdiv;
                        double lk_ms = (double)sh2_c0_lock_ticks / fdiv;
                        double sn_ms = (double)c0_snap_ticks / fdiv;
                        double dr_ms = (double)c0_draw_rec_ticks / fdiv;
                        double st_ms = (double)c0_set_ticks / fdiv;
                        double bu_ms = (double)c1_buf_up_ticks / fdiv;
                        double known = ee_ms + lk_ms + dr_ms + st_ms;
                        double code_ms = avg_game > known ? avg_game - known : 0.0;
                        rt_log("perf: c0(ee %.1f, lock %.1f/%u, drawrec %.1f [snap %.1f/%u], set %.1f/%u, code %.1f) | c1(bufup %.1f/%u, idx %u->%u, prim %u->%u, up %u)",
                               ee_ms, lk_ms, sh2_c0_lock_count / 120u,
                               dr_ms, sn_ms, c0_snap_count / 120u,
                               st_ms, c0_set_count / 120u, code_ms,
                               bu_ms, c1_buf_up_count / 120u,
                               c1_idx_in / 120u, c1_idx_out / 120u,
                               c1_prim_in / 120u, c1_prim_out / 120u,
                               c1_up_out / 120u);
                    }
                }
                up_tex_bytes = up_vb_bytes = up_vb_buf_bytes = up_vb_ring_bytes = draw_ticks = sh2_main_sleep_ns = mt_r_swap_ticks = 0;
                c0_ee_ticks = c0_snap_ticks = c0_draw_rec_ticks = c0_set_ticks = sh2_c0_lock_ticks = c1_buf_up_ticks = 0;
                up_draws = mt_sync_count = c0_snap_count = c0_set_count = sh2_c0_lock_count = c1_buf_up_count = 0;
                c1_idx_in = c1_idx_out = c1_prim_in = c1_prim_out = c1_up_out = 0;
                memset(mt_sync_why, 0, sizeof mt_sync_why);
                sum_cpu = sum_wait = worst_ms = worst_cpu = worst_wait = mt_r_worst_swap = 0.0;
                stat_t0 = now;
                stat_frames = 0;
            }
        }
        rt_pump_events();
        return 0;
    }

    Uint64 t_pre = stats ? SDL_GetPerformanceCounter() : 0;
    present_do_gl(take_shot);
    if (stats) {
        Uint64 t_post = SDL_GetPerformanceCounter();
        double swap_ms = perf_freq ? (double)mt_r_swap_ticks * 1000.0 / perf_freq : 0.0;
        mt_r_swap_ticks = 0;
        double frame_ms = perf_prev ? (double)(t_post - perf_prev) * 1000.0 / perf_freq : swap_ms;
        double cpu_ms = frame_ms > swap_ms ? frame_ms - swap_ms : 0.0;
        perf_prev = t_post;
        sum_cpu += cpu_ms;
        sum_wait += swap_ms;
        if (frame_ms > worst_ms) { worst_ms = frame_ms; worst_cpu = cpu_ms; worst_wait = swap_ms; }
        if (++stat_frames == 120) {  /* debugging: FPS, guest heap and upload pressure */
            extern uint64_t sh2_main_sleep_ns;
            Uint64 now = SDL_GetTicks64();
            if (stat_t0) {
                double ws = (now - stat_t0) / 1000.0;
                double avg_cpu = sum_cpu / 120.0;
                double avg_draw = perf_freq ? (double)draw_ticks * 1000.0 / (perf_freq * 120.0) : 0.0;
                double avg_sleep = sh2_main_sleep_ns / (1e6 * 120.0);
                double avg_game = avg_cpu > avg_draw + avg_sleep ? avg_cpu - avg_draw - avg_sleep : 0.0;
                rt_log("stats: %.1f fps, guest heap %u MB, tex %.1f MB/s, vb %.1f MB/s, draws %.0f/frame", 120000.0 / (now - stat_t0), rt_heap_used() >> 20, ws > 0 ? up_tex_bytes / (ws * 1e6) : 0, ws > 0 ? up_vb_bytes / (ws * 1e6) : 0, up_draws / 120.0);
                rt_log("perf: worst %.1f ms (cpu %.1f, swap %.1f), avg cpu %.1f (draw %.1f, game %.1f, sleep %.1f), draws %.0f, vb_buf %.1f, vb_up %.1f MB/s, swap %.1f ms", worst_ms, worst_cpu, worst_wait, avg_cpu, avg_draw, avg_game, avg_sleep, up_draws / 120.0, ws > 0 ? up_vb_buf_bytes / (ws * 1e6) : 0, ws > 0 ? up_vb_ring_bytes / (ws * 1e6) : 0, sum_wait / 120.0);
                {
                    double fdiv = (double)sh2_fast_freq() * 120.0 / 1000.0;
                    double ee_ms = (double)c0_ee_ticks / fdiv;
                    double lk_ms = (double)sh2_c0_lock_ticks / fdiv;
                    double sn_ms = (double)c0_snap_ticks / fdiv;
                    double dr_ms = (double)c0_draw_rec_ticks / fdiv;
                    double st_ms = (double)c0_set_ticks / fdiv;
                    double bu_ms = (double)c1_buf_up_ticks / fdiv;
                    double known = ee_ms + lk_ms + dr_ms + st_ms;
                    double code_ms = avg_game > known ? avg_game - known : 0.0;
                    rt_log("perf: c0(ee %.1f, lock %.1f/%u, drawrec %.1f [snap %.1f/%u], set %.1f/%u, code %.1f) | c1(bufup %.1f/%u, idx %u->%u, prim %u->%u, up %u)",
                           ee_ms, lk_ms, sh2_c0_lock_count / 120u,
                           dr_ms, sn_ms, c0_snap_count / 120u,
                           st_ms, c0_set_count / 120u, code_ms,
                           bu_ms, c1_buf_up_count / 120u,
                           c1_idx_in / 120u, c1_idx_out / 120u,
                           c1_prim_in / 120u, c1_prim_out / 120u,
                           c1_up_out / 120u);
                }
            }
            up_tex_bytes = up_vb_bytes = up_vb_buf_bytes = up_vb_ring_bytes = draw_ticks = sh2_main_sleep_ns = 0;
            c0_ee_ticks = c0_snap_ticks = c0_draw_rec_ticks = c0_set_ticks = sh2_c0_lock_ticks = c1_buf_up_ticks = 0;
            up_draws = c0_snap_count = c0_set_count = sh2_c0_lock_count = c1_buf_up_count = 0;
            c1_idx_in = c1_idx_out = c1_prim_in = c1_prim_out = c1_up_out = 0;
            sum_cpu = sum_wait = worst_ms = worst_cpu = worst_wait = mt_r_worst_swap = 0.0;
            stat_t0 = now;
            stat_frames = 0;
        }
    }
    rt_pump_events();
    return 0;
}
METHOD(dev_GetBackBuffer, 4) { res_addref(gdev->backbuffer); MEM32(ARG(3)) = gdev->backbuffer; return 0; }
METHOD(dev_GetRasterStatus, 2) { MEM32(ARG(1)) = 1; MEM32(ARG(1) + 4) = 0; return 0; }
METHOD(dev_SetGammaRamp, 3) {
    gamma_init_default();
    if (!ARG(2)) return 0;
    int diff = 0;
    for (int c = 0; c < 3; c++) {
        const uint16_t *src = (const uint16_t *)GPTR(ARG(2) + (uint32_t)c * 512u);
        for (int i = 0; i < 256; i++) {
            gamma_ramp[c][i] = src[i];
            if ((uint8_t)(src[i] >> 8) != (uint8_t)i) diff = 1;
        }
    }
    if (mt_active) {
        uint8_t *p = cmd_alloc(CMD_SET_GAMMA, 4 + sizeof gamma_ramp);
        *(uint32_t *)p = (uint32_t)diff;
        memcpy(p + 4, gamma_ramp, sizeof gamma_ramp);
    } else {
        gamma_active = diff;
        gamma_dirty = 1;
    }
    return 0;
}
METHOD(dev_GetGammaRamp, 2) {
    gamma_init_default();
    if (!ARG(1)) return 0;
    for (int c = 0; c < 3; c++)
        memcpy(GPTR(ARG(1) + (uint32_t)c * 512u), gamma_ramp[c], 512);
    return 0;
}
METHOD(dev_CreateTexture, 8) {
    if (ARG(1) > 1024 || ARG(2) > 1024)
        rt_log("CreateTexture %ux%u levels %u usage %X fmt %X pool %u", ARG(1), ARG(2), ARG(3), ARG(4), ARG(5), ARG(6));
    MEM32(ARG(7)) = res_texture(ARG(1), ARG(2), ARG(3), ARG(4), ARG(5), ARG(6), 0);
    return MEM32(ARG(7)) ? 0 : D3DERR_INVALIDCALL;
}
METHOD(dev_CreateCubeTexture, 7) {
    MEM32(ARG(6)) = res_texture(ARG(1), ARG(1), ARG(2), ARG(3), ARG(4), ARG(5), 1);
    return MEM32(ARG(6)) ? 0 : D3DERR_INVALIDCALL;
}
METHOD(dev_CreateVertexBuffer, 6) { MEM32(ARG(5)) = res_buffer(RES_VB, ARG(1), ARG(2), ARG(3), ARG(4)); return 0; }
METHOD(dev_CreateIndexBuffer, 6) { MEM32(ARG(5)) = res_buffer(RES_IB, ARG(1), ARG(2), ARG(3), ARG(4)); return 0; }
METHOD(dev_CreateRenderTarget, 7) { MEM32(ARG(6)) = res_surface(ARG(1), ARG(2), ARG(3), 1, 0); return 0; }
METHOD(dev_CreateDepthStencilSurface, 6) { MEM32(ARG(5)) = res_surface(ARG(1), ARG(2), ARG(3), 0, 1); return 0; }
METHOD(dev_CreateImageSurface, 5) { MEM32(ARG(4)) = res_surface(ARG(1), ARG(2), ARG(3), 0, 0); return 0; }
METHOD(dev_SetRenderTarget, 3) {
    uint32_t new_rt = ARG(1) ? ARG(1) : gdev->rt;
    uint32_t new_ds = ARG(2);
    if (new_rt == gdev->rt && new_ds == gdev->ds) {
        Res *r = res_of(gdev->rt);
        if (gdev->vp_x == 0 && gdev->vp_y == 0 && gdev->vp_w == r->w && gdev->vp_h == r->h)
            return 0;
        up_batch_sync();
        gdev->vp_x = gdev->vp_y = 0;
        gdev->vp_w = r->w;
        gdev->vp_h = r->h;
        gdev->vp_gen++;
        if (mt_active) {
            float *p = cmd_alloc(CMD_SET_VP, 24);
            p[0] = 0; p[1] = 0; p[2] = (float)r->w; p[3] = (float)r->h;
            p[4] = gdev->vp_minz; p[5] = gdev->vp_maxz;
        }
        return 0;
    }
    up_batch_sync();
    if (ARG(1)) { res_addref(ARG(1)); if (gdev->rt) res_release(gdev->rt); gdev->rt = ARG(1); }
    if (ARG(2)) res_addref(ARG(2));
    if (gdev->ds) res_release(gdev->ds);
    gdev->ds = ARG(2);
    Res *r = res_of(gdev->rt);  /* D3D8 resets the viewport to the new target */
    gdev->vp_x = gdev->vp_y = 0;
    gdev->vp_w = r->w;
    gdev->vp_h = r->h;
    gdev->rs_gen++;
    gdev->vp_gen++;
    if (mt_active) {
        uint32_t *p = cmd_alloc(CMD_SET_RT, 8);
        p[0] = gdev->rt;
        p[1] = gdev->ds;
    } else {
        res_bind_targets();
    }
    return 0;
}
METHOD(dev_GetRenderTarget, 2) { res_addref(gdev->rt); MEM32(ARG(1)) = gdev->rt; return 0; }
METHOD(dev_GetDepthStencilSurface, 2) {
    if (gdev->ds) res_addref(gdev->ds);
    MEM32(ARG(1)) = gdev->ds;
    return gdev->ds ? 0 : 0x88760870u;  /* D3DERR_NOTFOUND */
}
METHOD(dev_BeginScene, 1) { return 0; }
METHOD(dev_EndScene, 1) { return 0; }

static void apply_viewport_scissor(int scissor);

/* Game pixels to GL texels of the bound render target (1, 1 unless it is render-scaled). */
static void rt_factors(float *sx, float *sy) {
    Res *r = res_of(dev->rt);
    if (r) res_scale_factors(r, sx, sy);
    else *sx = *sy = 1;
}

static void gl_clear(uint32_t count, const int32_t *rects, uint32_t flags, uint32_t c, float z, uint32_t stencil) {
    Uint64 dt0 = stats_on ? SDL_GetPerformanceCounter() : 0;
    GLbitfield mask = 0;
    if (flags & 1) {
        gls_clear_color((c >> 16 & 255) / 255.f, (c >> 8 & 255) / 255.f, (c & 255) / 255.f, (c >> 24) / 255.f);
        gls_color_mask(1, 1, 1, 1);
        mask |= GL_COLOR_BUFFER_BIT;
    }
    if ((flags & 2) && dev->ds) {
#ifdef SH2_GLES
        glClearDepthf(z); /* GLES has only the float version */
#else
        glClearDepth(z);
#endif
        gls_depth_mask(1); mask |= GL_DEPTH_BUFFER_BIT;
    }
    if ((flags & 4) && dev->ds) { glClearStencil(stencil); gls_stencil_mask(0xFF); mask |= GL_STENCIL_BUFFER_BIT; }
    apply_viewport_scissor(1);
    if (count && rects) {
        float sx, sy;
        rt_factors(&sx, &sy);
        for (uint32_t i = 0; i < count; i++) {
            const int32_t *r = rects + 4 * i;  /* D3DRECT x1 y1 x2 y2 */
            int x0 = scaled_px(r[0], sx), y0 = scaled_px(r[1], sy);
            gls_scissor(x0, y0, scaled_px(r[2], sx) - x0, scaled_px(r[3], sy) - y0);
            glClear(mask);
        }
        dev->vp_gen++;
    } else {
#ifdef SH2_GLES
        if (p_glInvalidateFramebuffer && mask && dev->vp_x == 0 && dev->vp_y == 0) {
            Res *rt = res_of(dev->rt);
            if (!rt || (dev->vp_w >= (float)rt->w && dev->vp_h >= (float)rt->h)) {
                GLenum att[3];
                GLsizei n = 0;
                if (mask & GL_COLOR_BUFFER_BIT) att[n++] = GL_COLOR_ATTACHMENT0;
                if (mask & GL_DEPTH_BUFFER_BIT) att[n++] = GL_DEPTH_ATTACHMENT;
                if (mask & GL_STENCIL_BUFFER_BIT) att[n++] = GL_STENCIL_ATTACHMENT;
                if (n) glInvalidateFramebuffer(GL_FRAMEBUFFER, n, att);
            }
        }
#endif
        glClear(mask);
    }
    if (dt0) draw_ticks += SDL_GetPerformanceCounter() - dt0;
}

METHOD(dev_Clear, 7) {
    up_batch_sync();
    uint32_t count = ARG(1), rects_ptr = ARG(2), flags = ARG(3), c = ARG(4), stencil = ARG(6);
    float z = f32(ARG(5));
    if (mt_active) {
        uint32_t n = (count && rects_ptr) ? count : 0;
        uint8_t *p = cmd_alloc(CMD_CLEAR, 20 + n * 16u);
        uint32_t *u = (uint32_t *)p;
        u[0] = n; u[1] = flags; u[2] = c; u[3] = stencil;
        memcpy(p + 16, &z, 4);
        if (n) memcpy(p + 20, GPTR(rects_ptr), n * 16u);
        return 0;
    }
    gl_clear((count && rects_ptr) ? count : 0, rects_ptr ? (const int32_t *)GPTR(rects_ptr) : NULL, flags, c, z, stencil);
    return 0;
}

static float *transform_slot_d(Dev *d, uint32_t t) {
    if (t == 2) return d->view;
    if (t == 3) return d->proj;
    if (t >= 16 && t < 24) return d->texm[t - 16];
    if (t >= 256 && t < 260) return d->world[t - 256];
    return NULL;
}
static void transform_changed_d(Dev *d, uint32_t t) {
    if (t >= 16 && t < 24) d->texm_gen++;
    else {
        if (t == 2) d->view_gen++;
        else if (t == 3) d->proj_gen++;
        d->xform_gen++;
    }
}
static float *transform_slot(uint32_t t) { return transform_slot_d(dev, t); }
static void transform_changed(uint32_t t) { transform_changed_d(dev, t); }
METHOD(dev_SetTransform, 3) {
    Uint64 st0 = __builtin_expect(stats_on, 0) ? sh2_fast_ticks() : 0;
    float *m = transform_slot_d(gdev, ARG(1));
    if (m) {
        const void *b = GPTR(ARG(2));
        if (mem_diff64(m, b)) {
            up_batch_sync();
            memcpy(m, b, 64);
            transform_changed_d(gdev, ARG(1));
            if (mt_active) {
                uint8_t *p = cmd_alloc(CMD_SET_XFORM, 4 + 64);
                *(uint32_t *)p = ARG(1);
                memcpy(p + 4, b, 64);
            }
        }
    }
    if (st0) { c0_set_ticks += sh2_fast_ticks() - st0; c0_set_count++; }
    return 0;
}
METHOD(dev_GetTransform, 3) {
    float *m = transform_slot_d(gdev, ARG(1));
    memcpy(GPTR(ARG(2)), m ? m : identity, 64);
    return 0;
}
METHOD(dev_MultiplyTransform, 3) {
    float *m = transform_slot_d(gdev, ARG(1));
    if (!m) return 0;
    up_batch_sync();
    d3d8_mat4_mul(m, m, GPTR(ARG(2)));
    transform_changed_d(gdev, ARG(1));
    if (mt_active) {
        uint8_t *p = cmd_alloc(CMD_MUL_XFORM, 4 + 64);
        *(uint32_t *)p = ARG(1);
        memcpy(p + 4, GPTR(ARG(2)), 64);
    }
    return 0;
}
METHOD(dev_SetViewport, 2) {
    uint32_t v = ARG(1);
    float x = (float)MEM32(v), y = (float)MEM32(v + 4), w = (float)MEM32(v + 8), h = (float)MEM32(v + 12);
    float mn = MEMF(v + 16), mx = MEMF(v + 20);
    if (gdev->vp_x != x || gdev->vp_y != y || gdev->vp_w != w || gdev->vp_h != h || gdev->vp_minz != mn || gdev->vp_maxz != mx) {
        up_batch_sync();
        gdev->vp_x = x; gdev->vp_y = y; gdev->vp_w = w; gdev->vp_h = h;
        gdev->vp_minz = mn; gdev->vp_maxz = mx;
        gdev->vp_gen++;
        if (mt_active) {
            float *p = cmd_alloc(CMD_SET_VP, 24);
            p[0] = x; p[1] = y; p[2] = w; p[3] = h; p[4] = mn; p[5] = mx;
        }
    }
    return 0;
}
METHOD(dev_GetViewport, 2) {
    uint32_t v = ARG(1);
    MEM32(v) = gdev->vp_x; MEM32(v + 4) = gdev->vp_y; MEM32(v + 8) = gdev->vp_w; MEM32(v + 12) = gdev->vp_h;
    MEMF(v + 16) = gdev->vp_minz; MEMF(v + 20) = gdev->vp_maxz;
    return 0;
}
METHOD(dev_SetMaterial, 2) {
    const void *b = GPTR(ARG(1));
    if (mem_diff64(gdev->material, b) ||
        ((const uint32_t *)gdev->material)[16] != ((const uint32_t *)b)[16]) {
        up_batch_sync();
        memcpy(gdev->material, b, 68);
        gdev->mat_gen++;
        if (mt_active) memcpy(cmd_alloc(CMD_SET_MAT, 68), b, 68);
    }
    return 0;
}
METHOD(dev_GetMaterial, 2) { memcpy(GPTR(ARG(1)), gdev->material, 68); return 0; }
/* D3DLIGHT8: Type, Diffuse, Specular, Ambient, Position, Direction, Range, Falloff, Att0-2, Theta, Phi. */
METHOD(dev_SetLight, 3) {
    if (ARG(1) < 8) {
        Light *l = &gdev->light[ARG(1)];
        const uint64_t *a = (const uint64_t *)l;
        const uint64_t *b = (const uint64_t *)GPTR(ARG(2));
        if ((a[0] ^ b[0]) | (a[1] ^ b[1]) | (a[2] ^ b[2]) | (a[3] ^ b[3]) |
            (a[4] ^ b[4]) | (a[5] ^ b[5]) | (a[6] ^ b[6]) | (a[7] ^ b[7]) |
            (a[8] ^ b[8]) | (a[9] ^ b[9]) | (a[10] ^ b[10]) | (a[11] ^ b[11]) |
            (a[12] ^ b[12])) {
            up_batch_sync();
            uint32_t old_type = l->type;
            float old_theta = l->theta, old_phi = l->phi;
            memcpy(l, b, 104);
            if (l->theta != old_theta) l->cos_half_theta = cosf(l->theta * 0.5f);
            if (l->phi != old_phi) l->cos_half_phi = cosf(l->phi * 0.5f);
            gdev->mat_gen++;
            if (l->type != old_type) gdev->shader_key_gen++;
            if (mt_active) {
                uint8_t *p = cmd_alloc(CMD_SET_LIGHT, 4 + 104);
                *(uint32_t *)p = ARG(1);
                memcpy(p + 4, b, 104);
            }
        }
    }
    return 0;
}
METHOD(dev_LightEnable, 3) {
    if (ARG(1) < 8) {
        int on = ARG(2) != 0;
        if (gdev->light_on[ARG(1)] != on) {
            up_batch_sync();
            gdev->light_on[ARG(1)] = on;
            gdev->mat_gen++;
            gdev->shader_key_gen++;
            if (mt_active) {
                uint32_t *p = cmd_alloc(CMD_LIGHT_EN, 8);
                p[0] = ARG(1); p[1] = (uint32_t)on;
            }
        }
    }
    return 0;
}
METHOD(dev_GetLightEnable, 3) { MEM32(ARG(2)) = ARG(1) < 8 && gdev->light_on[ARG(1)]; return 0; }
METHOD(dev_SetClipPlane, 3) { return 0; }
METHOD(dev_SetRenderState, 3) {
    Uint64 st0 = __builtin_expect(stats_on, 0) ? sh2_fast_ticks() : 0;
    static const uint8_t rs_affects_gl[RS_COUNT] = {
        [7] = 1, [8] = 1, [14] = 1, [19] = 1, [20] = 1, [22] = 1, [23] = 1, [27] = 1,
        [47] = 1, [52] = 1, [53] = 1, [54] = 1, [55] = 1, [56] = 1, [57] = 1, [58] = 1, [59] = 1,
        [168] = 1, [171] = 1,
    };
    static const uint8_t rs_affects_key[RS_COUNT] = {
        [15] = 1, [25] = 1, [28] = 1, [29] = 1, [35] = 1, [52] = 1, [137] = 1, [140] = 1, [141] = 1,
        [142] = 1, [143] = 1, [145] = 1, [146] = 1, [147] = 1, [148] = 1, [151] = 1, [168] = 1,
    };
    uint32_t r = ARG(1), v = ARG(2);
    if (r < RS_COUNT && gdev->rs[r] != v) {
        uint32_t old_v = gdev->rs[r];
        up_batch_sync();
        gdev->rs[r] = v;
        if (r == 139) gdev->mat_gen++;  /* AMBIENT */
        if (rs_affects_gl[r]) gdev->rs_gen++;
        if (rs_affects_key[r] || (r == 24 && ((old_v & 255u) == 0) != ((v & 255u) == 0))) gdev->shader_key_gen++;
        if (mt_active) {
            uint32_t *p = cmd_alloc(CMD_SET_RS, 8);
            p[0] = r; p[1] = v;
        }
    }
    if (st0) { c0_set_ticks += sh2_fast_ticks() - st0; c0_set_count++; }
    return 0;
}
METHOD(dev_GetRenderState, 3) { MEM32(ARG(2)) = ARG(1) < RS_COUNT ? gdev->rs[ARG(1)] : 0; return 0; }

/* ---- state blocks: snapshots of everything a state block can hold ---- */
typedef struct { uint32_t rs[RS_COUNT], tss[MAX_STAGES][TSS_COUNT]; float world[4][16], view[16], proj[16],
                 texm[MAX_STAGES][16], vsc[96][4], psc[8][4], material[17]; Light light[8]; int light_on[8];
                 uint32_t tex[MAX_STAGES], stream[16], stride[16], ib, base_vertex, vs, ps;
                 float vp[6]; } Block;
static Block *blocks[1024];
static void block_capture(Block *b) {
    memcpy(b->rs, gdev->rs, sizeof b->rs); memcpy(b->tss, gdev->tss, sizeof b->tss);
    memcpy(b->world, gdev->world, sizeof b->world); memcpy(b->view, gdev->view, 64); memcpy(b->proj, gdev->proj, 64);
    memcpy(b->texm, gdev->texm, sizeof b->texm); memcpy(b->vsc, gdev->vsc, sizeof b->vsc);
    memcpy(b->psc, gdev->psc, sizeof b->psc); memcpy(b->material, gdev->material, sizeof b->material);
    memcpy(b->light, gdev->light, sizeof b->light); memcpy(b->light_on, gdev->light_on, sizeof b->light_on);
    memcpy(b->tex, gdev->tex, sizeof b->tex); memcpy(b->stream, gdev->stream, sizeof b->stream);
    memcpy(b->stride, gdev->stride, sizeof b->stride);
    b->ib = gdev->ib; b->base_vertex = gdev->base_vertex; b->vs = gdev->vs; b->ps = gdev->ps;
    float vp[6] = {gdev->vp_x, gdev->vp_y, gdev->vp_w, gdev->vp_h, gdev->vp_minz, gdev->vp_maxz};
    memcpy(b->vp, vp, sizeof vp);
}
static void block_apply_d(Dev *d, const Block *b, int is_render) {
    memcpy(d->rs, b->rs, sizeof b->rs); memcpy(d->tss, b->tss, sizeof b->tss);
    memcpy(d->world, b->world, sizeof b->world); memcpy(d->view, b->view, 64); memcpy(d->proj, b->proj, 64);
    memcpy(d->texm, b->texm, sizeof b->texm); memcpy(d->vsc, b->vsc, sizeof b->vsc);
    memcpy(d->psc, b->psc, sizeof b->psc); memcpy(d->material, b->material, sizeof b->material);
    memcpy(d->light, b->light, sizeof b->light); memcpy(d->light_on, b->light_on, sizeof b->light_on);
    memcpy(d->tex, b->tex, sizeof b->tex); memcpy(d->stream, b->stream, sizeof b->stream);
    memcpy(d->stride, b->stride, sizeof b->stride);
    d->ib = b->ib; d->base_vertex = b->base_vertex; d->vs = b->vs; d->ps = b->ps;
    d->vp_x = b->vp[0]; d->vp_y = b->vp[1]; d->vp_w = b->vp[2]; d->vp_h = b->vp[3];
    d->vp_minz = b->vp[4]; d->vp_maxz = b->vp[5];
    uint16_t smask = 0;
    for (int s = 0; s < 16; s++) if (d->stream[s]) smask |= (uint16_t)(1u << s);
    d->stream_mask = smask;
    d->vsc_gen++; d->psc_gen++; d->xform_gen++; d->view_gen++; d->proj_gen++; d->texm_gen++; d->mat_gen++;
    d->rs_gen++; d->shader_key_gen++; d->tss_gen++; d->vp_gen++;
    d->vsc_dirty_lo = 0; d->vsc_dirty_hi = 96;
    d->tex_dirty_mask = 0xFF;
    if (is_render) { sa_cache_ok = 0; g_tex_dirty_gen++; }
}
static void block_apply(const Block *b) {
    block_apply_d(gdev, b, !mt_active);
    g_tex_mt_gen++;
    g_buf_mod_gen++;
    if (mt_active) memcpy(cmd_alloc(CMD_APPLY_BLOCK, sizeof *b), b, sizeof *b);
}
static uint32_t block_new(void) {
    for (uint32_t i = 1; i < 1024; i++)
        if (!blocks[i]) { blocks[i] = calloc(1, sizeof(Block)); block_capture(blocks[i]); return i; }
    rt_fatal("too many state blocks");
}
/* ponytail: a recorded block (Begin/EndStateBlock) snapshots the whole state at EndStateBlock instead
 * of only what was set in between. Track set states per block if a scene shows stale state. */
METHOD(dev_BeginStateBlock, 1) { return 0; }
METHOD(dev_EndStateBlock, 2) { MEM32(ARG(1)) = block_new(); return 0; }
METHOD(dev_CreateStateBlock, 3) { MEM32(ARG(2)) = block_new(); return 0; }
METHOD(dev_ApplyStateBlock, 2) { if (ARG(1) < 1024 && blocks[ARG(1)]) { up_batch_sync(); block_apply(blocks[ARG(1)]); } return 0; }
METHOD(dev_CaptureStateBlock, 2) { if (ARG(1) < 1024 && blocks[ARG(1)]) block_capture(blocks[ARG(1)]); return 0; }
METHOD(dev_DeleteStateBlock, 2) { if (ARG(1) < 1024) { free(blocks[ARG(1)]); blocks[ARG(1)] = NULL; } return 0; }

METHOD(dev_SetClipStatus, 2) { return 0; }
METHOD(dev_GetClipStatus, 2) { memset(GPTR(ARG(1)), 0, 8); return 0; }
METHOD(dev_GetTexture, 3) {
    uint32_t t = ARG(1) < MAX_STAGES ? gdev->tex[ARG(1)] : 0;
    if (t) res_addref(t);
    MEM32(ARG(2)) = t;
    return 0;
}
METHOD(dev_SetTexture, 3) {
    Uint64 st0 = __builtin_expect(stats_on, 0) ? sh2_fast_ticks() : 0;
    uint32_t s = ARG(1), t = ARG(2);
    if (s < MAX_STAGES && gdev->tex[s] != t) {
        up_batch_sync();
        Res *old_r = res_of(gdev->tex[s]);
        Res *new_r = res_of(t);
        int old_tt = old_r ? (old_r->kind == RES_CUBE ? 2 : 1) : 0;
        int new_tt = new_r ? (new_r->kind == RES_CUBE ? 2 : 1) : 0;
        if (t) res_addref(t);
        if (gdev->tex[s]) res_release(gdev->tex[s]);
        gdev->tex[s] = t;
        gdev->tex_dirty_mask |= (uint8_t)(1u << s);
        g_tex_mt_gen++;
        if (old_tt != new_tt) gdev->shader_key_gen++;
        if (mt_active) {
            uint32_t *p = cmd_alloc(CMD_SET_TEX, 8);
            p[0] = s; p[1] = t;
        } else {
            g_tex_dirty_gen++;
        }
    }
    if (st0) { c0_set_ticks += sh2_fast_ticks() - st0; c0_set_count++; }
    return 0;
}
METHOD(dev_GetTextureStageState, 4) {
    MEM32(ARG(3)) = ARG(1) < MAX_STAGES && ARG(2) < TSS_COUNT ? gdev->tss[ARG(1)][ARG(2)] : 0;
    return 0;
}
METHOD(dev_SetTextureStageState, 4) {
    Uint64 st0 = __builtin_expect(stats_on, 0) ? sh2_fast_ticks() : 0;
    static const uint8_t tss_affects_key[TSS_COUNT] = {
        [1] = 1, [2] = 1, [3] = 1, [4] = 1, [5] = 1, [6] = 1,
        [11] = 1, [24] = 1, [26] = 1, [27] = 1, [28] = 1,
    };
    static const uint8_t tss_affects_samp[TSS_COUNT] = {
        [13] = 1, [14] = 1, [15] = 1, [16] = 1, [17] = 1, [18] = 1, [25] = 1,
    };
    uint32_t s = ARG(1), st = ARG(2), v = ARG(3);
    if (s < MAX_STAGES && st < TSS_COUNT && gdev->tss[s][st] != v) {
        up_batch_sync();
        gdev->tss[s][st] = v;
        if (tss_affects_samp[st]) gdev->tss_gen++;
        if (tss_affects_key[st]) gdev->shader_key_gen++;
        if (mt_active) {
            uint32_t *p = cmd_alloc(CMD_SET_TSS, 12);
            p[0] = s; p[1] = st; p[2] = v;
        }
    }
    if (st0) { c0_set_ticks += sh2_fast_ticks() - st0; c0_set_count++; }
    return 0;
}
METHOD(dev_ValidateDevice, 2) { MEM32(ARG(1)) = 1; return 0; }
METHOD(dev_SetPaletteEntries, 3) {
    if (ARG(1) < 256) {
        memcpy(gdev->palette[ARG(1)], GPTR(ARG(2)), 1024);
        if (mt_active) {
            uint8_t *p = cmd_alloc(CMD_SET_PAL, 4 + 1024);
            *(uint32_t *)p = ARG(1);
            memcpy(p + 4, gdev->palette[ARG(1)], 1024);
            mt_pal_dirty = 1;
        } else {
            g_tex_dirty_gen++;
            g_tex_content_gen++;
        }
    }
    return 0;
}
METHOD(dev_GetPaletteEntries, 3) { if (ARG(1) < 256) memcpy(GPTR(ARG(2)), gdev->palette[ARG(1)], 1024); return 0; }
METHOD(dev_SetCurrentTexturePalette, 2) {
    uint32_t p = ARG(1) & 255;
    if (gdev->cur_palette != p) {
        gdev->cur_palette = p;
        if (mt_active) {
            *(uint32_t *)cmd_alloc(CMD_SET_CUR_PAL, 4) = p;
            mt_pal_dirty = 1;
        } else {
            g_tex_dirty_gen++;
            g_tex_content_gen++;
        }
    }
    return 0;
}
METHOD(dev_GetCurrentTexturePalette, 2) { MEM32(ARG(1)) = gdev->cur_palette; return 0; }

/* ---- drawing ---- */

static GLenum blend_factor(uint32_t b) {
    static const GLenum t[] = {GL_ONE, GL_ZERO, GL_ONE, GL_SRC_COLOR, GL_ONE_MINUS_SRC_COLOR, GL_SRC_ALPHA,
                               GL_ONE_MINUS_SRC_ALPHA, GL_DST_ALPHA, GL_ONE_MINUS_DST_ALPHA, GL_DST_COLOR,
                               GL_ONE_MINUS_DST_COLOR, GL_SRC_ALPHA_SATURATE};
    return b < 12 ? t[b] : GL_ONE;
}
static GLenum stencil_op(uint32_t o) {
    static const GLenum t[] = {GL_KEEP, GL_KEEP, GL_ZERO, GL_REPLACE, GL_INCR, GL_DECR, GL_INVERT, GL_INCR_WRAP, GL_DECR_WRAP};
    return o < 9 ? t[o] : GL_KEEP;
}
static GLenum cmp_func(uint32_t c) { return c >= 1 && c <= 8 ? GL_NEVER + c - 1 : GL_ALWAYS; }

static void apply_viewport_scissor(int scissor) {
    float sx, sy;
    rt_factors(&sx, &sy);
    int x = scaled_px(dev->vp_x, sx), y = scaled_px(dev->vp_y, sy);
    int w = scaled_px(dev->vp_x + dev->vp_w, sx) - x, h = scaled_px(dev->vp_y + dev->vp_h, sy) - y;
    gls_viewport(x, y, w, h);
    gls_depth_range(dev->vp_minz, dev->vp_maxz);
    gls_enable(GL_SCISSOR_TEST, scissor);
    if (scissor) gls_scissor(x, y, w, h);
}

static void apply_render_states(void) {
    static uint32_t applied_vp_gen, applied_rs_gen;
    if (applied_vp_gen != dev->vp_gen) {
        applied_vp_gen = dev->vp_gen;
        apply_viewport_scissor(0);
    }
    if (applied_rs_gen == dev->rs_gen) return;
    applied_rs_gen = dev->rs_gen;
    uint32_t *rs = dev->rs;
    if (rs[7] && dev->ds) { gls_enable(GL_DEPTH_TEST, 1); GLS_SET(depth_func, cmp_func(rs[23]), glDepthFunc(gls.depth_func)); }
    else gls_enable(GL_DEPTH_TEST, 0);
    gls_depth_mask(rs[14] && dev->ds);
    if (rs[27]) {
        gls_enable(GL_BLEND, 1);
        uint32_t s = rs[19], d = rs[20];
        if (s == 12) { s = 5; d = 6; }        /* BOTHSRCALPHA */
        else if (s == 13) { s = 6; d = 5; }   /* BOTHINVSRCALPHA */
        GLenum bs = blend_factor(s), bd = blend_factor(d);
        if (gls.blend_src != bs || gls.blend_dst != bd) {
            gls.blend_src = bs;
            gls.blend_dst = bd;
            glBlendFuncSeparate(bs, bd, bs, bd);
        }
        static const GLenum op[] = {GL_FUNC_ADD, GL_FUNC_ADD, GL_FUNC_SUBTRACT, GL_FUNC_REVERSE_SUBTRACT, GL_MIN, GL_MAX};
        GLS_SET(blend_eq, rs[171] < 6 ? op[rs[171]] : GL_FUNC_ADD, glBlendEquation(gls.blend_eq));
    } else gls_enable(GL_BLEND, 0);
    if (rs[22] == 1) gls_enable(GL_CULL_FACE, 0);
    else {
        gls_enable(GL_CULL_FACE, 1);
#ifdef SH2_GLES
        /* The vertex shader flips Y (patch 0004), which reverses winding, so the front face is CCW. */
        GLS_SET(front_face, GL_CCW, glFrontFace(GL_CCW));
#else
        GLS_SET(front_face, GL_CW, glFrontFace(GL_CW));
#endif
        GLS_SET(cull_face, rs[22] == 2 ? GL_FRONT : GL_BACK, glCullFace(gls.cull_face));  /* CULL_CW drops clockwise (front) faces */
    }
    if (rs[52] && dev->ds) {
        gls_enable(GL_STENCIL_TEST, 1);
        GLenum f = cmp_func(rs[56]);
        if (gls.sfunc != f || gls.sref != rs[57] || gls.smask != rs[58]) {
            gls.sfunc = f; gls.sref = rs[57]; gls.smask = rs[58];
            glStencilFunc(f, rs[57], rs[58]);
        }
        GLenum o[3] = {stencil_op(rs[53]), stencil_op(rs[54]), stencil_op(rs[55])};
        if (memcmp(gls.sop, o, sizeof o)) {
            memcpy(gls.sop, o, sizeof o);
            glStencilOpSeparate(GL_FRONT_AND_BACK, o[0], o[1], o[2]);
        }
        gls_stencil_mask(rs[59]);
    } else gls_enable(GL_STENCIL_TEST, 0);
    uint32_t cw = rs[168];
    gls_color_mask(cw & 1, (cw >> 1) & 1, (cw >> 2) & 1, (cw >> 3) & 1);
#ifdef SH2_GLES
    /* GLES has no glPolygonMode: keep the cached mode but never call it. FILL is the expected
     * case (default rs[8] = 3 solid); anything else is logged once so the real-hardware test
     * can say what the game actually requests. */
    {
        uint32_t m = rs[8] == 1 ? GL_POINT : rs[8] == 2 ? GL_LINE : GL_FILL;
        if (gls.poly != m) {
            gls.poly = m;
            if (m != GL_FILL) {
                static int warned;
                if (!warned) { warned = 1; rt_log("GLES: polygon mode %u (not FILL) requested, rendering as FILL", rs[8]); }
            }
        }
    }
#else
    GLS_SET(poly, rs[8] == 1 ? GL_POINT : rs[8] == 2 ? GL_LINE : GL_FILL, glPolygonMode(GL_FRONT_AND_BACK, gls.poly));
#endif
    if (rs[47]) {  /* ZBIAS */
        gls_enable(GL_POLYGON_OFFSET_FILL, 1);
        float off = -(float)rs[47];
        if (!gls.poff_set || gls.poff != off) { gls.poff_set = 1; gls.poff = off; glPolygonOffset(0, off); }
    } else gls_enable(GL_POLYGON_OFFSET_FILL, 0);
}

static GLenum prim_mode(uint32_t t) {
    static const GLenum m[] = {GL_POINTS, GL_POINTS, GL_LINES, GL_LINE_STRIP, GL_TRIANGLES, GL_TRIANGLE_STRIP, GL_TRIANGLE_FAN};
    return t < 7 ? m[t] : GL_TRIANGLES;
}
static uint32_t prim_verts(uint32_t t, uint32_t n) {
    switch (t) {
    case 1: return n;
    case 2: return n * 2;
    case 3: return n + 1;
    case 4: return n * 3;
    default: return n + 2;
    }
}

/* Vertex attribute locations: D3DVSDE numbering for the fixed pipeline (0 position, 1 blend weights,
 * 2 blend indices, 3 normal, 4 point size, 5 diffuse, 6 specular, 7-14 texcoords); v# for shaders. */
static void attrib(int loc, int type, GLsizei stride, uintptr_t off) {
    if (!(gls.attr_on & (1u << loc))) { gls.attr_on |= 1u << loc; glEnableVertexAttribArray(loc); }
    Attr a;
    memset(&a, 0, sizeof a);
    a.buf = gls.array_buf; a.size = 4; a.type = GL_FLOAT; a.stride = stride; a.off = off;
    switch (type) {
    case 0: case 1: case 2: case 3: a.size = type + 1; break;
#ifdef SH2_GLES
    case 4: a.size = 4; a.type = GL_UNSIGNED_BYTE; a.norm = 1; break;  /* D3DCOLOR: plain RGBA bytes, channels swapped in the shader (patch 0004) */
#else
    case 4: a.size = GL_BGRA; a.type = GL_UNSIGNED_BYTE; a.norm = 1; break;  /* D3DCOLOR */
#endif
    case 5: a.type = GL_UNSIGNED_BYTE; break;                                /* UBYTE4 */
    case 6: a.size = 2; a.type = GL_SHORT; break;
    case 7: a.type = GL_SHORT; break;
    }
    if (a.buf != UNSET && !memcmp(&gls.attr[loc], &a, sizeof a)) return;
    gls.attr[loc] = a;
    glVertexAttribPointer(loc, a.size, a.type, (GLboolean)a.norm, a.stride, (void *)a.off);
}

/* Sets up attributes for stream 0 (FVF) or the declaration's streams. base: GL buffer offsets of each
 * stream's vertex 0; up_stride: stride for DrawPrimitiveUP. Returns 1 when vertices are pretransformed. */
static void attrib_fmt_desc(int type, GLint *sz, GLenum *gt, GLboolean *norm) {
    *sz = 4; *gt = GL_FLOAT; *norm = GL_FALSE;
    switch (type) {
    case 0: case 1: case 2: case 3: *sz = type + 1; break;
#ifdef SH2_GLES
    case 4: *sz = 4; *gt = GL_UNSIGNED_BYTE; *norm = GL_TRUE; break;
#else
    case 4: *sz = GL_BGRA; *gt = GL_UNSIGNED_BYTE; *norm = GL_TRUE; break;
#endif
    case 5: *gt = GL_UNSIGNED_BYTE; break;
    case 6: *sz = 2; *gt = GL_SHORT; break;
    case 7: *gt = GL_SHORT; break;
    }
}

static void fmt_vao_set(int loc, int type, int stream, uint32_t rel_off) {
    GLint sz; GLenum gt; GLboolean norm;
    attrib_fmt_desc(type, &sz, &gt, &norm);
    glEnableVertexAttribArray((GLuint)loc);
    glVertexAttribFormat((GLuint)loc, sz, gt, norm, rel_off);
    glVertexAttribBinding((GLuint)loc, (GLuint)stream);
}

static int setup_attribs(const uintptr_t *base, const GLuint *bufs, uint16_t smask,
                         uint32_t up_stride, uint32_t *present_mask_out) {
    if (p_glVertexAttribFormat && p_glVertexAttribBinding && p_glBindVertexBuffer) {
        uint16_t key_smask = dev->vs < 0xF0000000u ? (uint16_t)(smask & 1u) : smask;
        FmtVao *fv = NULL;
        if (cur_fmt_vao && cur_fmt_vao->valid && cur_fmt_vao->vs == dev->vs && cur_fmt_vao->smask == key_smask) {
            fv = cur_fmt_vao;
        } else {
            for (int i = 0; i < n_fmt_vaos; i++) {
                if (fmt_vaos[i].valid && fmt_vaos[i].vs == dev->vs && fmt_vaos[i].smask == key_smask) {
                    fv = &fmt_vaos[i];
                    break;
                }
            }
            if (!fv) {
                for (int i = 0; i < n_fmt_vaos; i++) {
                    if (!fmt_vaos[i].valid) { fv = &fmt_vaos[i]; break; }
                }
                if (!fv && n_fmt_vaos < MAX_FMT_VAOS) fv = &fmt_vaos[n_fmt_vaos++];
                if (fv) {
                    if (fv->vao) glDeleteVertexArrays(1, &fv->vao);
                    memset(fv, 0, sizeof *fv);
                    glGenVertexArrays(1, &fv->vao);
                    glBindVertexArray(fv->vao);
                    fv->vs = dev->vs;
                    fv->smask = key_smask;
                    fv->valid = 1;
                    for (int s = 0; s < 16; s++) fv->vbuf[s] = UNSET;
                    uint32_t want_mask = 0;
                    int rhw = 0;
                    if (dev->vs < 0xF0000000u) {
                        uint32_t fvf = dev->vs, off = 0;
                        if (key_smask & 1u) {
                            uint32_t pos = fvf & 0xE;
                            rhw = pos == 4;
                            fmt_vao_set(0, rhw ? 3 : 2, 0, 0);
                            want_mask |= 1u << 0;
                            off = rhw ? 16 : 12;
                            if (pos >= 6 && pos <= 0xE) {
                                int nb = (pos - 4) / 2;
                                if (fvf & 0x1000) nb--;
                                if (nb > 0) { fmt_vao_set(1, nb - 1, 0, off); want_mask |= 1u << 1; off += 4 * (uint32_t)nb; }
                                if (fvf & 0x1000) { fmt_vao_set(2, 5, 0, off); want_mask |= 1u << 2; off += 4; }
                            }
                            if (fvf & 0x10) { fmt_vao_set(3, 2, 0, off); want_mask |= 1u << 3; off += 12; }
                            if (fvf & 0x20) { fmt_vao_set(4, 0, 0, off); want_mask |= 1u << 4; off += 4; }
                            if (fvf & 0x40) { fmt_vao_set(5, 4, 0, off); want_mask |= 1u << 5; off += 4; }
                            if (fvf & 0x80) { fmt_vao_set(6, 4, 0, off); want_mask |= 1u << 6; off += 4; }
                            int ntex = (fvf >> 8) & 0xF;
                            for (int t = 0; t < ntex && t < 8; t++) {
                                static const int size[4] = {2, 3, 4, 1};
                                int n = size[(fvf >> (16 + 2 * t)) & 3];
                                fmt_vao_set(7 + t, n - 1, 0, off);
                                want_mask |= 1u << (7 + t);
                                off += 4 * (uint32_t)n;
                            }
                        }
                    } else {
                        const VsInput *in = shader_vs_inputs(dev->vs);
                        for (int r = 0; r < 16; r++) {
                            int s = in[r].stream;
                            if (s < 0 || !(key_smask & (1u << s))) continue;
                            fmt_vao_set(r, in[r].type, s, (uint32_t)in[r].offset);
                            want_mask |= 1u << r;
                        }
                    }
                    fv->rhw = rhw;
                    fv->present_mask = want_mask;
                    cur_fmt_vao = fv;
                    gls.elem_buf = 0;
                }
            } else if (cur_fmt_vao != fv) {
                glBindVertexArray(fv->vao);
                cur_fmt_vao = fv;
                gls.elem_buf = fv->elem_buf;
            }
        }
        if (fv) {
            uint16_t m = smask;
            while (m) {
                int s = __builtin_ctz(m);
                m &= (uint16_t)(m - 1u);
                if (!bufs[s]) continue;
                uint32_t st = up_stride ? up_stride : dev->stride[s];
                if (fv->vbuf[s] != bufs[s] || fv->voff[s] != base[s] || fv->vstride[s] != st) {
                    fv->vbuf[s] = bufs[s];
                    fv->voff[s] = base[s];
                    fv->vstride[s] = st;
                    glBindVertexBuffer((GLuint)s, bufs[s], (GLintptr)base[s], (GLsizei)st);
                }
            }
            *present_mask_out = fv->present_mask;
            return fv->rhw;
        }
        if (cur_fmt_vao) {
            glBindVertexArray(dev->vao);
            cur_fmt_vao = NULL;
            gls.elem_buf = UNSET;
        }
    }

    static uint32_t last_vs, last_pmask, last_up_stride, last_stride[16];
    static GLuint last_buf[16];
    static uintptr_t last_base[16];
    static uint16_t last_smask;
    static int last_rhw;

    if (sa_cache_ok && last_vs == dev->vs && last_smask == smask &&
        (!smask || (up_stride ? last_up_stride == up_stride : last_up_stride == 0))) {
        int match = 1;
        uint16_t m = smask;
        while (m) {
            int s = __builtin_ctz(m);
            m &= (uint16_t)(m - 1u);
            uint32_t st = up_stride ? up_stride : dev->stride[s];
            if (last_buf[s] != bufs[s] || last_base[s] != base[s] || last_stride[s] != st) {
                match = 0;
                break;
            }
        }
        if (match) {
            *present_mask_out = last_pmask;
            return last_rhw;
        }
    }

    uint32_t want_mask = 0;
    int rhw = 0;
    if (dev->vs < 0xF0000000u) {
        uint32_t fvf = dev->vs, stride = up_stride ? up_stride : dev->stride[0], off = 0;
        if ((smask & 1u) && bufs[0]) {
            gls_bind_buffer(GL_ARRAY_BUFFER, bufs[0]);
            uint32_t pos = fvf & 0xE;
            rhw = pos == 4;
            attrib(0, rhw ? 3 : 2, stride, base[0]);
            want_mask |= 1u << 0;
            off = rhw ? 16 : 12;
            if (pos >= 6 && pos <= 0xE) {
                int nb = (pos - 4) / 2;  /* XYZB1..B5 */
                if (fvf & 0x1000) nb--;  /* last beta is UBYTE4 indices */
                if (nb > 0) { attrib(1, nb - 1, stride, base[0] + off); want_mask |= 1u << 1; off += 4 * nb; }
                if (fvf & 0x1000) { attrib(2, 5, stride, base[0] + off); want_mask |= 1u << 2; off += 4; }
            }
            if (fvf & 0x10) { attrib(3, 2, stride, base[0] + off); want_mask |= 1u << 3; off += 12; }
            if (fvf & 0x20) { attrib(4, 0, stride, base[0] + off); want_mask |= 1u << 4; off += 4; }
            if (fvf & 0x40) { attrib(5, 4, stride, base[0] + off); want_mask |= 1u << 5; off += 4; }
            if (fvf & 0x80) { attrib(6, 4, stride, base[0] + off); want_mask |= 1u << 6; off += 4; }
            int ntex = (fvf >> 8) & 0xF;
            for (int t = 0; t < ntex && t < 8; t++) {
                static const int size[4] = {2, 3, 4, 1};
                int n = size[(fvf >> (16 + 2 * t)) & 3];
                attrib(7 + t, n - 1, stride, base[0] + off);
                want_mask |= 1u << (7 + t);
                off += 4 * n;
            }
        }
    } else {
        const VsInput *in = shader_vs_inputs(dev->vs);
        for (int r = 0; r < 16; r++) {
            int s = in[r].stream;
            if (s < 0 || !(smask & (1u << s)) || !bufs[s]) continue;
            gls_bind_buffer(GL_ARRAY_BUFFER, bufs[s]);
            attrib(r, in[r].type, up_stride ? up_stride : dev->stride[s], base[s] + in[r].offset);
            want_mask |= 1u << r;
        }
    }
    uint32_t drop = gls.attr_on & ~want_mask;
    while (drop) {
        int i = __builtin_ctz(drop);
        drop &= drop - 1;
        gls.attr_on &= ~(1u << i);
        glDisableVertexAttribArray(i);
    }
    last_vs = dev->vs;
    last_smask = smask;
    last_up_stride = up_stride;
    last_rhw = rhw;
    last_pmask = want_mask;
    uint16_t m = smask;
    while (m) {
        int s = __builtin_ctz(m);
        m &= (uint16_t)(m - 1u);
        last_buf[s] = bufs[s];
        last_base[s] = base[s];
        last_stride[s] = up_stride ? up_stride : dev->stride[s];
    }
    sa_cache_ok = 1;
    *present_mask_out = want_mask;
    return rhw;
}

static void bind_textures(void) {
    static uint32_t s_content_gen;
    uint8_t mask = dev->tex_dirty_mask;
    if (s_content_gen != g_tex_content_gen) {
        s_content_gen = g_tex_content_gen;
        mask = 0xFF;
    }
    if (!mask) return;
    dev->tex_dirty_mask = 0;
    while (mask) {
        int s = __builtin_ctz(mask);
        mask &= (uint8_t)(mask - 1u);
        if (!dev->tex[s]) {
            if (gls.tex[s][0]) gls_bind_texture(s, GL_TEXTURE_2D, 0);
            if (gls.tex[s][1] && gls.tex[s][1] != UNSET) gls_bind_texture(s, GL_TEXTURE_CUBE_MAP, 0);
            continue;
        }
        Res *t = res_of(dev->tex[s]);
        if (t && (t->dirty || !t->tex)) res_upload_dirty(t);
        gls_bind_texture(s, t && t->kind == RES_CUBE ? GL_TEXTURE_CUBE_MAP : GL_TEXTURE_2D, t ? t->tex : 0);
    }
    if (dev->tex_dirty_mask & 1u) {
        dev->tex_dirty_mask &= (uint8_t)~1u;
        if (!dev->tex[0]) {
            if (gls.tex[0][0]) gls_bind_texture(0, GL_TEXTURE_2D, 0);
            if (gls.tex[0][1] && gls.tex[0][1] != UNSET) gls_bind_texture(0, GL_TEXTURE_CUBE_MAP, 0);
        } else {
            Res *t0 = res_of(dev->tex[0]);
            if (t0 && (t0->dirty || !t0->tex)) res_upload_dirty(t0);
            gls_bind_texture(0, t0 && t0->kind == RES_CUBE ? GL_TEXTURE_CUBE_MAP : GL_TEXTURE_2D, t0 ? t0->tex : 0);
        }
    }
}

static void draw_setup(const uintptr_t *base, const GLuint *bufs, uint16_t smask, uint32_t up_stride) {
    uint32_t present_mask = 0;
    apply_render_states();
    bind_textures();
    int rhw = setup_attribs(base, bufs, smask, up_stride, &present_mask);
    /* Screen-space vertices are never clipped by depth in D3D; UI quads sit at z = 0 or 1 exactly,
     * which nouveau's rounding pushes just outside the clip volume. */
#ifndef SH2_GLES
    /* GLES has no GL_DEPTH_CLAMP; with the z remap in the vertex shader (patch 0004) rhw quads
     * at z = 0/1 land exactly on the near/far clip planes (inclusive), so losing the clamp
     * should be safe. */
    gls_enable(GL_DEPTH_CLAMP, rhw);
#endif
    shader_bind_for_draw(rhw, dev->vs, present_mask);
}

/* Upload diagnostic: bytes pushed to GL per stats window (render thread only; printed by
 * Present when SH2_STATS is on, so the log shows whether fps dips are upload-bound).
 * The counters themselves live at the top of this file (Present uses them too). */
void sh2_up_tex(uint64_t bytes) { up_tex_bytes += bytes; }
void sh2_up_vb(uint64_t bytes) { up_vb_bytes += bytes; }
void sh2_up_draw(void) { up_draws++; }

/* SH2_FULLVB=1: always upload whole buffers (v0.5.1 behavior) -- the A/B control for
 * the partial-upload patch (0015). Read once; the mode is logged once, at the first
 * upload decision that consults it. */
static int vb_full_mode(void) {
    static int mode = -1;
    if (mode < 0) {
        const char *e = getenv("SH2_FULLVB");
        mode = e && atoi(e) ? 1 : 0;
        rt_log(mode ? "d3d8: full VB uploads (SH2_FULLVB=1)" : "d3d8: partial VB uploads (lock ranges)");
    }
    return mode;
}

/* SH2_NOORPHAN=1: hold the v0.5.3 upload behavior (no storage rename) -- the A/B
 * control for the orphaning experiment (0017). Read once; the mode is logged once,
 * at the first upload decision that consults it. */
static int vb_orphan_mode(void) {
    static int mode = -1;
    if (mode < 0) {
        const char *e = getenv("SH2_NOORPHAN");
        mode = e && atoi(e) ? 0 : 1;
        rt_log(mode ? "d3d8: VB orphaning on" : "d3d8: VB orphaning off (SH2_NOORPHAN=1)");
    }
    return mode;
}

/* The GL buffer of a vertex or index buffer, created and refreshed from the guest copy on the render
 * thread. Uploads only the lock-range the game wrote since the last refresh (patch 0015);
 * a whole-buffer glBufferData is required on the first upload (storage not yet allocated),
 * after D3DLOCK_DISCARD / unlock-without-lock (range unknown), or under SH2_FULLVB.
 * Orphaning (patch 0017): before rewriting existing storage, rename it with a NULL
 * glBufferData so the driver never waits on GPU reads of the old contents (mirrors
 * ring_put) -- same bytes uploaded, no implicit-sync stall. SH2_NOORPHAN=1 reverts
 * to the v0.5.3 upload calls. */
static void vb_upload_unsync(GLenum target, uint32_t off, uint32_t len, const void *src) {
    void *p = len ? glMapBufferRange(target, off, len,
        GL_MAP_WRITE_BIT | GL_MAP_UNSYNCHRONIZED_BIT | GL_MAP_INVALIDATE_RANGE_BIT) : NULL;
    if (p) { memcpy(p, src, len); glUnmapBuffer(target); }
    else if (len) glBufferSubData(target, off, len, src);
}

static GLuint gl_buffer(Res *b, GLenum target, uint32_t need_end) {
    if (mt_active) {
        static int no_snap = -1;
        if (no_snap < 0) no_snap = getenv("SH2_MT_NO_BUFSNAP") != NULL;
        if (!no_snap) {
            if (!b->buf) glGenBuffers(1, &b->buf);
            return b->buf;
        }
    }
    if (!b->buf) { glGenBuffers(1, &b->buf); b->gl_valid = 0; b->dirty = 1; b->up_full = 1; }
    if (b->dirty) {
        gls_bind_buffer(target, b->buf);
        if (!b->gl_valid || vb_full_mode() || (b->up_full && !b->up_len) ||
            (!b->up_to_end && b->up_off == 0 && b->up_len >= b->size && vb_orphan_mode())) {
            glBufferData(target, b->size, GPTR(b->mem), GL_DYNAMIC_DRAW);
            sh2_up_vb(b->size); up_vb_buf_bytes += b->size;
            b->gl_valid = 1;
            b->dirty = 0; b->up_off = b->up_len = 0; b->up_full = 0; b->up_to_end = 0; b->up_nooverwrite = 0; b->up_drawn_end = 0;
        } else if (b->up_to_end) {
            uint32_t full_end = b->up_off + b->up_len;
            uint32_t limit = (need_end && need_end < full_end) ? need_end : full_end;
            if ((b->up_full || (b->up_off == 0 && b->up_drawn_end == 0 && !b->up_nooverwrite)) && vb_orphan_mode()) {
                glBufferData(target, b->size, NULL, GL_DYNAMIC_DRAW);
                b->up_drawn_end = 0;
                b->up_full = 0;
                b->up_nooverwrite = 1;
            }
            if (limit > b->up_drawn_end) {
                uint32_t u_off = b->up_drawn_end, u_len = limit - u_off;
                if (b->up_nooverwrite) vb_upload_unsync(target, u_off, u_len, GPTR(b->mem + u_off));
                else glBufferSubData(target, u_off, u_len, GPTR(b->mem + u_off));
                sh2_up_vb(u_len); up_vb_buf_bytes += u_len;
                b->up_drawn_end = limit;
            }
            if (limit >= full_end) {
                b->dirty = 0; b->up_off = b->up_len = 0; b->up_full = 0; b->up_to_end = 0; b->up_nooverwrite = 0; b->up_drawn_end = 0;
            }
        } else if (b->up_len) {
            if (b->up_nooverwrite) {
                vb_upload_unsync(target, b->up_off, b->up_len, GPTR(b->mem + b->up_off));
                sh2_up_vb(b->up_len); up_vb_buf_bytes += b->up_len;
                b->dirty = 0; b->up_off = b->up_len = 0; b->up_full = 0; b->up_to_end = 0; b->up_nooverwrite = 0; b->up_drawn_end = 0;
            } else if (b->up_full && vb_orphan_mode()) {
                glBufferData(target, b->size, NULL, GL_DYNAMIC_DRAW);
                vb_upload_unsync(target, b->up_off, b->up_len, GPTR(b->mem + b->up_off));
                sh2_up_vb(b->up_len); up_vb_buf_bytes += b->up_len;
                b->dirty = 0; b->up_off = b->up_len = 0; b->up_full = 0; b->up_to_end = 0; b->up_nooverwrite = 0; b->up_drawn_end = 0;
            } else {
                glBufferSubData(target, b->up_off, b->up_len, GPTR(b->mem + b->up_off));
                sh2_up_vb(b->up_len); up_vb_buf_bytes += b->up_len;
                b->dirty = 0; b->up_off = b->up_len = 0; b->up_full = 0; b->up_to_end = 0; b->up_nooverwrite = 0; b->up_drawn_end = 0;
            }
        } else {
            b->dirty = 0; b->up_off = b->up_len = 0; b->up_full = 0; b->up_to_end = 0; b->up_nooverwrite = 0; b->up_drawn_end = 0;
        }
    }
    return b->buf;
}

static uint16_t stream_bases(uintptr_t *base, GLuint *bufs, uint32_t v_end) {
    if (dev->vs < 0xF0000000u) {
        if (!(dev->stream_mask & 1u)) return 0;
        Res *vb = res_of(dev->stream[0]);
        if (!vb) return 0;
        base[0] = 0;
        uint32_t need_end = v_end && dev->stride[0] ? v_end * dev->stride[0] : 0;
        bufs[0] = gl_buffer(vb, GL_ARRAY_BUFFER, need_end);
        return bufs[0] ? 1u : 0u;
    }
    uint16_t m = dev->stream_mask, active = 0;
    while (m) {
        int s = __builtin_ctz(m);
        m &= (uint16_t)(m - 1u);
        Res *vb = res_of(dev->stream[s]);
        if (!vb) continue;
        base[s] = 0;
        uint32_t need_end = v_end && dev->stride[s] ? v_end * dev->stride[s] : 0;
        bufs[s] = gl_buffer(vb, GL_ARRAY_BUFFER, need_end);
        if (bufs[s]) active |= (uint16_t)(1u << s);
    }
    return active;
}

typedef struct {
    Res *b;
    GLenum target;
    uint32_t off, len, flags; /* flags: 1=full, 2=orphan, 4=unsync */
} BufUpHdr;

static void gl_buf_exec_upload(const BufUpHdr *h, const void *data) {
    Uint64 bt0 = __builtin_expect(stats_on, 0) ? sh2_fast_ticks() : 0;
    Res *b = h->b;
    if (!b->buf) {
        glGenBuffers(1, &b->buf);
        gls_bind_buffer(h->target, b->buf);
        if (!(h->flags & 1u)) glBufferData(h->target, b->size, NULL, GL_DYNAMIC_DRAW);
    } else {
        gls_bind_buffer(h->target, b->buf);
    }
    if (h->flags & 1u) {
        glBufferData(h->target, b->size, data, GL_DYNAMIC_DRAW);
    } else {
        if (h->flags & 2u) glBufferData(h->target, b->size, NULL, GL_DYNAMIC_DRAW);
        if (h->len) {
            if ((h->flags & 4u) && h->len > 16384u) vb_upload_unsync(h->target, h->off, h->len, data);
            else glBufferSubData(h->target, h->off, h->len, data);
        }
    }
    if (h->target == GL_ELEMENT_ARRAY_BUFFER) {
        if (b->r_shadow_size < b->size) {
            uint8_t *ns = realloc(b->r_shadow, b->size);
            if (ns) { b->r_shadow = ns; b->r_shadow_size = b->size; }
        }
        if (b->r_shadow && data) {
            if (h->flags & 1u) memcpy(b->r_shadow, data, b->size);
            else if (h->len && h->off + h->len <= b->r_shadow_size) memcpy(b->r_shadow + h->off, data, h->len);
        }
    }
    sh2_up_vb(h->len);
    up_vb_buf_bytes += h->len;
    if (bt0) { c1_buf_up_ticks += sh2_fast_ticks() - bt0; c1_buf_up_count++; }
}

static void mt_prepare_buf(Res *b, GLenum target, uint32_t need_end) {
    static int no_snap = -1;
    if (no_snap < 0) no_snap = getenv("SH2_MT_NO_BUFSNAP") != NULL;
    if (no_snap) return;
    if (!b->gl_valid) { b->dirty = 1; b->up_full = 1; }
    if (!b->dirty) return;
    Uint64 st0 = __builtin_expect(stats_on, 0) ? sh2_fast_ticks() : 0;
    uint32_t off = 0, len = 0, flags = 0;
    if (!b->gl_valid || vb_full_mode() || (b->up_full && !b->up_len) ||
        (!b->up_to_end && b->up_off == 0 && b->up_len >= b->size && vb_orphan_mode())) {
        off = 0; len = b->size; flags = 1u;
        b->gl_valid = 1;
        b->dirty = 0; b->up_off = b->up_len = 0; b->up_full = 0; b->up_to_end = 0; b->up_nooverwrite = 0; b->up_drawn_end = 0;
    } else if (b->up_to_end) {
        uint32_t full_end = b->up_off + b->up_len;
        uint32_t limit = (need_end && need_end < full_end) ? need_end : full_end;
        if ((b->up_full || (b->up_off == 0 && b->up_drawn_end == 0 && !b->up_nooverwrite)) && vb_orphan_mode()) {
            flags |= 2u;
            b->up_drawn_end = 0;
            b->up_full = 0;
            b->up_nooverwrite = 1;
        }
        if (limit > b->up_drawn_end) {
            off = b->up_drawn_end;
            len = limit - off;
            if (b->up_nooverwrite) flags |= 4u;
            b->up_drawn_end = limit;
        }
        if (limit >= full_end) {
            b->dirty = 0; b->up_off = b->up_len = 0; b->up_full = 0; b->up_to_end = 0; b->up_nooverwrite = 0; b->up_drawn_end = 0;
        }
    } else if (b->up_len) {
        off = b->up_off; len = b->up_len;
        if (b->up_nooverwrite) flags |= 4u;
        else if (b->up_full && vb_orphan_mode()) flags |= 2u | 4u;
        b->dirty = 0; b->up_off = b->up_len = 0; b->up_full = 0; b->up_to_end = 0; b->up_nooverwrite = 0; b->up_drawn_end = 0;
    } else {
        b->dirty = 0; b->up_off = b->up_len = 0; b->up_full = 0; b->up_to_end = 0; b->up_nooverwrite = 0; b->up_drawn_end = 0;
        if (st0) c0_snap_ticks += sh2_fast_ticks() - st0;
        return;
    }
    if (!flags && !len) {
        if (st0) c0_snap_ticks += sh2_fast_ticks() - st0;
        return;
    }
    uint8_t *p = cmd_alloc(CMD_BUF_UPLOAD, sizeof(BufUpHdr) + len);
    BufUpHdr hdr = { b, target, off, len, flags };
    memcpy(p, &hdr, sizeof hdr);
    if (len) memcpy_nt_arm64(p + sizeof hdr, GPTR(b->mem + off), len);
    if (st0) { c0_snap_ticks += sh2_fast_ticks() - st0; c0_snap_count++; }
}

static void mt_prepare_streams(uint32_t v_end) {
    static uint32_t c0_stream_clean_gen;
    if (__builtin_expect(c0_stream_clean_gen == g_buf_mod_gen, 1)) return;
    int all_clean = 1;
    if (gdev->vs < 0xF0000000u) {
        if (gdev->stream_mask & 1u) {
            Res *vb = res_of(gdev->stream[0]);
            if (vb) {
                mt_prepare_buf(vb, GL_ARRAY_BUFFER, v_end * gdev->stride[0]);
                if (vb->dirty || !vb->gl_valid) all_clean = 0;
            }
        }
    } else {
        const VsInput *in = shader_vs_inputs(gdev->vs);
        uint16_t smask = 0;
        for (int r = 0; r < 16; r++) {
            int s = in[r].stream;
            if (s >= 0 && (gdev->stream_mask & (1u << s))) smask |= (uint16_t)(1u << s);
        }
        while (smask) {
            int s = __builtin_ctz(smask);
            smask &= (uint16_t)(smask - 1u);
            Res *vb = res_of(gdev->stream[s]);
            if (vb) {
                mt_prepare_buf(vb, GL_ARRAY_BUFFER, v_end * gdev->stride[s]);
                if (vb->dirty || !vb->gl_valid) all_clean = 0;
            }
        }
    }
    if (all_clean) c0_stream_clean_gen = g_buf_mod_gen;
}

typedef struct { Res *t, *s; uint32_t size; } TexLvlHdr;

static void mt_ensure_textures(void) {
    static uint32_t c0_tex_clean_gen;
    if (__builtin_expect(c0_tex_clean_gen == g_tex_mt_gen, 1)) return;
    int need_sync = 0;
    for (int stage = 0; stage < MAX_STAGES; stage++) {
        if (!gdev->tex[stage]) continue;
        Res *t = res_of(gdev->tex[stage]);
        if (!t) continue;
        if (t->dirty) {
            int faces = t->kind == RES_CUBE ? 6 : 1;
            int all_copied = 1;
            for (int f = 0; f < faces; f++) {
                for (uint32_t l = 0; l < t->levels; l++) {
                    Res *s = res_of(t->surf[f][l]);
                    if (!s || !s->dirty) continue;
                    if (s->mem && s->size) {
                        uint8_t *p = cmd_alloc(CMD_TEX_LEVEL, sizeof(TexLvlHdr) + s->size);
                        TexLvlHdr hdr = { t, s, s->size };
                        memcpy(p, &hdr, sizeof hdr);
                        memcpy(p + sizeof hdr, GPTR(s->mem), s->size);
                        s->dirty = 0;
                    } else {
                        all_copied = 0;
                    }
                }
            }
            if (all_copied) {
                t->dirty = 0;
                t->gl_queued = 1;
                continue;
            }
            *(Res **)cmd_alloc(CMD_UPLOAD_TEX, sizeof(Res *)) = t;
            need_sync = 1;
        } else if (!t->tex && !t->gl_queued) {
            *(Res **)cmd_alloc(CMD_ENSURE_TEX, sizeof(Res *)) = t;
            t->gl_queued = 1;
        }
    }
    if (need_sync) {
        d3d8_mt_note_sync(0);
        d3d8_mt_sync();
    } else {
        c0_tex_clean_gen = g_tex_mt_gen;
    }
}

static void render_draw_prim(uint32_t pt, uint32_t start_v, uint32_t prim_c) {
    Uint64 dt0 = stats_on ? SDL_GetPerformanceCounter() : 0;
    uint32_t nverts = prim_verts(pt, prim_c);
    uintptr_t base[16];
    GLuint bufs[16];
    uint16_t smask = stream_bases(base, bufs, start_v + nverts);
    draw_setup(base, bufs, smask, 0);
    sh2_up_draw();
    c1_prim_out++;
    glDrawArrays(prim_mode(pt), start_v, nverts);
    if (dt0) draw_ticks += SDL_GetPerformanceCounter() - dt0;
}

METHOD(dev_DrawPrimitive, 4) {
    Uint64 rt0 = __builtin_expect(stats_on, 0) ? sh2_fast_ticks() : 0;
    up_batch_sync();
    if (mt_active) {
        uint32_t nverts = prim_verts(ARG(1), ARG(3));
        mt_prepare_streams(ARG(2) + nverts);
        mt_ensure_textures();
        uint32_t *p = cmd_alloc(CMD_DRAW_PRIM, 12);
        p[0] = ARG(1); p[1] = ARG(2); p[2] = ARG(3);
        if (rt0) c0_draw_rec_ticks += sh2_fast_ticks() - rt0;
        return 0;
    }
    render_draw_prim(ARG(1), ARG(2), ARG(3));
    if (rt0) c0_draw_rec_ticks += sh2_fast_ticks() - rt0;
    return 0;
}

static uint32_t render_draw_idx(uint32_t pt, uint32_t min_v, uint32_t num_v, uint32_t start_i, uint32_t prim_c) {
    Uint64 dt0 = stats_on ? SDL_GetPerformanceCounter() : 0;
    Res *ib = res_of(dev->ib);
    if (!ib) return D3DERR_INVALIDCALL;
    uint32_t nidx = prim_verts(pt, prim_c);
    int32_t vend_i = dev->base_vertex + (int32_t)min_v + (int32_t)num_v;
    uint32_t v_end = num_v && vend_i > 0 ? (uint32_t)vend_i : 0;
    uintptr_t base[16];
    GLuint bufs[16];
    uint16_t smask = stream_bases(base, bufs, v_end);
    draw_setup(base, bufs, smask, 0);
#ifdef SH2_GLES
    if (!p_glDrawElementsBaseVertex && dev->base_vertex) {
        /* ES < 3.2 has no BaseVertex: add it to the indices on CPU and stream them through a
         * dedicated buffer (not the UP ring, to keep its bookkeeping intact). */
        static int logged;
        if (!logged) { logged = 1; rt_log("GLES: no glDrawElementsBaseVertex (ES %d.%d), offsetting indices on CPU", sh2_gl_es / 10, sh2_gl_es % 10); }
        typedef struct { GLuint buf; uint32_t cap, at; } BvRing;
        static BvRing bv_ring;
        static uint8_t *bv_tmp;
        static uint32_t bv_tmp_cap;
        if (!bv_ring.buf) glGenBuffers(1, &bv_ring.buf);
        int is32 = ib->fmt == FMT_INDEX32;
        uint32_t isz = is32 ? 4 : 2;
        uint32_t bytes = nidx * isz;
        const uint8_t *src = (const uint8_t *)GPTR(ib->mem) + (uintptr_t)start_i * isz;
        if (bytes > bv_tmp_cap) { bv_tmp_cap = bytes < 65536 ? 65536 : bytes; bv_tmp = realloc(bv_tmp, bv_tmp_cap); }
        if (is32) {
            const uint32_t *s = (const uint32_t *)src;
            uint32_t *d = (uint32_t *)bv_tmp;
            uint32_t i = 0;
#if defined(__aarch64__) || defined(_M_ARM64)
            uint32x4_t vbv = vdupq_n_u32((uint32_t)dev->base_vertex);
            for (; i + 4 <= nidx; i += 4)
                vst1q_u32(d + i, vaddq_u32(vld1q_u32(s + i), vbv));
#endif
            for (; i < nidx; i++) d[i] = s[i] + dev->base_vertex;
        } else {
            const uint16_t *s = (const uint16_t *)src;
            uint16_t *d = (uint16_t *)bv_tmp;
            uint32_t maxidx = 0;
            uint32_t i = 0;
#if defined(__aarch64__) || defined(_M_ARM64)
            if (dev->base_vertex >= 0 && dev->base_vertex <= 0xFFFF) {
                uint16x8_t vbv16 = vdupq_n_u16((uint16_t)dev->base_vertex);
                uint32x4_t vbv32 = vdupq_n_u32((uint32_t)dev->base_vertex);
                uint32x4_t vmax32 = vdupq_n_u32(0);
                for (; i + 8 <= nidx; i += 8) {
                    uint16x8_t sv = vld1q_u16(s + i);
                    uint32x4_t lo = vaddq_u32(vmovl_u16(vget_low_u16(sv)), vbv32);
                    uint32x4_t hi = vaddq_u32(vmovl_u16(vget_high_u16(sv)), vbv32);
                    vmax32 = vmaxq_u32(vmax32, vmaxq_u32(lo, hi));
                    vst1q_u16(d + i, vaddq_u16(sv, vbv16));
                }
                maxidx = vmaxvq_u32(vmax32);
            }
#endif
            for (; i < nidx; i++) { uint32_t v = s[i] + dev->base_vertex; d[i] = (uint16_t)v; if (v > maxidx) maxidx = v; }
            if (maxidx > 0xFFFF) {
                /* Promote to 32-bit indices: the sum does not fit in 16 bits. */
                bytes = nidx * 4;
                if (bytes > bv_tmp_cap) { bv_tmp_cap = bytes; bv_tmp = realloc(bv_tmp, bv_tmp_cap); }
                uint32_t *d32 = (uint32_t *)bv_tmp;
                uint32_t j = 0;
#if defined(__aarch64__) || defined(_M_ARM64)
                uint32x4_t vbv32 = vdupq_n_u32((uint32_t)dev->base_vertex);
                for (; j + 4 <= nidx; j += 4)
                    vst1q_u32(d32 + j, vaddq_u32(vmovl_u16(vld1_u16(s + j)), vbv32));
#endif
                for (; j < nidx; j++) d32[j] = s[j] + dev->base_vertex;
                is32 = 1;
            }
        }
        gls_bind_buffer(GL_ELEMENT_ARRAY_BUFFER, bv_ring.buf);
        uint32_t need = bytes > (2u << 20) ? bytes : (2u << 20);
        if (bv_ring.cap < need || bv_ring.at + bytes > bv_ring.cap) {
            if (bv_ring.cap < need) bv_ring.cap = need;
            glBufferData(GL_ELEMENT_ARRAY_BUFFER, bv_ring.cap, NULL, GL_STREAM_DRAW);
            bv_ring.at = 0;
        }
        uintptr_t ioff = bv_ring.at;
        void *p = bytes ? glMapBufferRange(GL_ELEMENT_ARRAY_BUFFER, ioff, bytes, GL_MAP_WRITE_BIT | GL_MAP_UNSYNCHRONIZED_BIT | GL_MAP_INVALIDATE_RANGE_BIT) : NULL;
        if (p) { memcpy(p, bv_tmp, bytes); glUnmapBuffer(GL_ELEMENT_ARRAY_BUFFER); }
        else if (bytes) glBufferSubData(GL_ELEMENT_ARRAY_BUFFER, ioff, bytes, bv_tmp);
        bv_ring.at = (ioff + bytes + 63) & ~63u;
        sh2_up_vb(bytes); up_vb_ring_bytes += bytes;
        sh2_up_draw();
        c1_idx_out++;
        glDrawElements(prim_mode(pt), nidx, is32 ? GL_UNSIGNED_INT : GL_UNSIGNED_SHORT, (void *)ioff);
        if (dt0) draw_ticks += SDL_GetPerformanceCounter() - dt0;
        return 0;
    }
#endif
    int is32 = ib->fmt == FMT_INDEX32;
    uint32_t ib_end = (start_i + nidx) * (is32 ? 4u : 2u);
    gls_bind_buffer(GL_ELEMENT_ARRAY_BUFFER, gl_buffer(ib, GL_ELEMENT_ARRAY_BUFFER, ib_end));
    sh2_up_draw();
    c1_idx_out++;
    glDrawElementsBaseVertex(prim_mode(pt), nidx, is32 ? GL_UNSIGNED_INT : GL_UNSIGNED_SHORT,
                             (void *)(uintptr_t)(start_i * (is32 ? 4 : 2)), dev->base_vertex);
    if (dt0) draw_ticks += SDL_GetPerformanceCounter() - dt0;
    return 0;
}

METHOD(dev_DrawIndexedPrimitive, 6) {
    Uint64 rt0 = __builtin_expect(stats_on, 0) ? sh2_fast_ticks() : 0;
    up_batch_sync();
    if (mt_active) {
        Res *ib = res_of(gdev->ib);
        if (!ib) { if (rt0) c0_draw_rec_ticks += sh2_fast_ticks() - rt0; return D3DERR_INVALIDCALL; }
        uint32_t nidx = prim_verts(ARG(1), ARG(5));
        int32_t vend_i = gdev->base_vertex + (int32_t)ARG(2) + (int32_t)ARG(3);
        uint32_t v_end = ARG(3) && vend_i > 0 ? (uint32_t)vend_i : 0;
        int is32 = ib->fmt == FMT_INDEX32;
        uint32_t ib_end = (ARG(4) + nidx) * (is32 ? 4u : 2u);
        mt_prepare_streams(v_end);
        mt_prepare_buf(ib, GL_ELEMENT_ARRAY_BUFFER, ib_end);
        mt_ensure_textures();
        uint32_t *p = cmd_alloc(CMD_DRAW_IDX, 20);
        p[0] = ARG(1); p[1] = ARG(2); p[2] = ARG(3); p[3] = ARG(4); p[4] = ARG(5);
        if (rt0) c0_draw_rec_ticks += sh2_fast_ticks() - rt0;
        return 0;
    }
    uint32_t rc = render_draw_idx(ARG(1), ARG(2), ARG(3), ARG(4), ARG(5));
    if (rt0) c0_draw_rec_ticks += sh2_fast_ticks() - rt0;
    return rc;
}

/* The UP draws stream vertices straight from guest memory; D3D8 then unbinds stream 0 and the indices.
 * The data goes into a ring buffer, written through an unsynchronized map (no allocation and no wait per
 * draw); when the ring is full it is orphaned and started over. Returns the offset of the data. */
typedef struct { GLuint buf; uint32_t cap, at; } Ring;
#define RING_BYTES (2u << 20)
static uintptr_t ring_put(Ring *r, GLenum target, const void *data, uint32_t bytes) {
    gls_bind_buffer(target, r->buf);
    uint32_t need = bytes > RING_BYTES ? bytes : RING_BYTES;
    if (r->cap < need || r->at + bytes > r->cap) {
        if (r->cap < need) r->cap = need;
        glBufferData(target, r->cap, NULL, GL_STREAM_DRAW);
        r->at = 0;
    }
    uintptr_t off = r->at;
    if (bytes) {
        void *p = glMapBufferRange(target, off, bytes, GL_MAP_WRITE_BIT | GL_MAP_UNSYNCHRONIZED_BIT | GL_MAP_INVALIDATE_RANGE_BIT);
        if (p) { memcpy(p, data, bytes); glUnmapBuffer(target); }
        else glBufferSubData(target, off, bytes, data);
        sh2_up_vb(bytes); up_vb_ring_bytes += bytes;  /* map writes upload too */
    }
    r->at = (off + bytes + 63) & ~63u;
    return off;
}
static Ring vring, iring;
static uintptr_t ring_put_aligned(Ring *r, GLenum target, const void *data, uint32_t bytes, uint32_t stride) {
    gls_bind_buffer(target, r->buf);
    uint32_t need = bytes > RING_BYTES ? bytes : RING_BYTES;
    uint32_t off = stride ? ((r->at + stride - 1u) / stride) * stride : r->at;
    if (r->cap < need || off + bytes > r->cap) {
        if (r->cap < need) r->cap = need;
        glBufferData(target, r->cap, NULL, GL_STREAM_DRAW);
        r->at = 0;
        off = 0;
    }
    if (bytes) {
        void *p = glMapBufferRange(target, off, bytes, GL_MAP_WRITE_BIT | GL_MAP_UNSYNCHRONIZED_BIT | GL_MAP_INVALIDATE_RANGE_BIT);
        if (p) { memcpy(p, data, bytes); glUnmapBuffer(target); }
        else glBufferSubData(target, off, bytes, data);
        sh2_up_vb(bytes); up_vb_ring_bytes += bytes;
    }
    r->at = (off + bytes + 63u) & ~63u;
    return off;
}
static uintptr_t up_upload(uint32_t data, uint32_t bytes) {
    vring.buf = dev->stream_buf;
    return ring_put(&vring, GL_ARRAY_BUFFER, GPTR(data), bytes);
}
#define UP_BATCH_BYTES (64u << 10)
static uint8_t up_batch_buf[UP_BATCH_BYTES];
static uint32_t up_batch_stride, up_batch_vs, up_batch_tex_gen;

static void render_draw_up_raw(uint32_t ptype, uint32_t stride, uint32_t n, uint32_t unbind, const void *data) {
    Uint64 dt0 = stats_on ? SDL_GetPerformanceCounter() : 0;
    vring.buf = dev->stream_buf;
    uintptr_t off = ring_put_aligned(&vring, GL_ARRAY_BUFFER, data, n * stride, stride);
    uintptr_t base[16] = { 0 };
    GLuint bufs[16] = { dev->stream_buf };
    draw_setup(base, bufs, 1u, stride);
    sh2_up_draw();
    c1_up_out++;
    glDrawArrays(prim_mode(ptype), stride ? (GLint)(off / stride) : 0, (GLsizei)n);
    if (unbind) {
        if (!mt_active && dev->stream[0]) res_release(dev->stream[0]);
        dev->stream[0] = 0;
        dev->stream_mask &= (uint16_t)~1u;
    }
    if (dt0) draw_ticks += SDL_GetPerformanceCounter() - dt0;
}

static void up_batch_flush(void) {
    uint32_t n = up_batch_verts;
    uint32_t stride = up_batch_stride;
    if (!n) return;
    up_batch_verts = 0;
    if (mt_active) {
        mt_ensure_textures();
        uint32_t bytes = n * stride;
        uint8_t *p = cmd_alloc(CMD_DRAW_UP_RAW, 16 + bytes);
        uint32_t *u = (uint32_t *)p;
        u[0] = 4; u[1] = stride; u[2] = n; u[3] = 0;
        memcpy_nt_arm64(p + 16, up_batch_buf, bytes);
        return;
    }
    render_draw_up_raw(4, stride, n, 0, up_batch_buf);
}

METHOD(dev_DrawPrimitiveUP, 5) {
    Uint64 rt0 = __builtin_expect(stats_on, 0) ? sh2_fast_ticks() : 0;
    Uint64 dt0 = (!mt_active && stats_on) ? SDL_GetPerformanceCounter() : 0;
    uint32_t ptype = ARG(1), pcnt = ARG(2), stride = ARG(4);
    uint32_t n = prim_verts(ptype, pcnt);
    uint32_t *rs = gdev->rs;
    if ((ptype == 4 || ptype == 5 || ptype == 6) && n > 0 && n <= 64 && !gdev->ps &&
        rs[27] && rs[19] == 5 && (rs[20] == 6 || rs[20] == 2) && !rs[14] &&
        gdev->vs < 0xF0000000u && (gdev->vs & 0x40u)) {
        uint32_t aop = gdev->tss[0][4], aa1 = gdev->tss[0][5] & 0x3Fu, aa2 = gdev->tss[0][6] & 0x3Fu;
        if ((aop == 2 && aa1 <= 1u) || (aop == 3 && aa2 <= 1u) || (aop == 4 && (aa1 <= 1u || aa2 <= 1u))) {
            uint32_t pos = gdev->vs & 0xEu;
            uint32_t off = (pos == 4 ? 16u : 12u);
            if (pos >= 6 && pos <= 0xEu) off += 4u * ((pos - 4u) / 2u);
            if (gdev->vs & 0x10u) off += 12u;
            if (gdev->vs & 0x20u) off += 4u;
            if (off + 4u <= stride) {
                const uint8_t *v = (const uint8_t *)GPTR(ARG(3));
                uint32_t any_alpha = 0;
                for (uint32_t i = 0; i < n; i++) {
                    uint32_t col;
                    memcpy(&col, v + i * stride + off, 4);
                    any_alpha |= col & 0xFF000000u;
                }
                if (!any_alpha) {
                    if (gdev->stream[0]) { res_release(gdev->stream[0]); g_buf_mod_gen++; }
                    gdev->stream[0] = 0;
                    gdev->stream_mask &= (uint16_t)~1u;
                    if (mt_active) { uint32_t *p = cmd_alloc(CMD_SET_STREAM, 12); p[0] = 0; p[1] = 0; p[2] = gdev->stride[0]; }
                    if (dt0) draw_ticks += SDL_GetPerformanceCounter() - dt0;
                    if (rt0) c0_draw_rec_ticks += sh2_fast_ticks() - rt0;
                    return 0;
                }
            }
        }
    }

    /* Auto-batch consecutive D3DPT_TRIANGLELIST (4), D3DPT_TRIANGLESTRIP (5), and D3DPT_TRIANGLEFAN (6). */
    uint32_t add_verts = (ptype == 4) ? n : ((ptype == 5 || ptype == 6) && n >= 3 ? (n - 2u) * 3u : 0u);
    if (add_verts && stride > 0 && add_verts * stride <= UP_BATCH_BYTES) {
        if (up_batch_verts &&
            (up_batch_stride != stride || up_batch_vs != gdev->vs ||
             up_batch_tex_gen != g_tex_content_gen ||
             (up_batch_verts + add_verts) * stride > UP_BATCH_BYTES)) {
            up_batch_flush();
        }
        if (!up_batch_verts) {
            up_batch_stride = stride;
            up_batch_vs = gdev->vs;
            up_batch_tex_gen = g_tex_content_gen;
        }
        const uint8_t *src = (const uint8_t *)GPTR(ARG(3));
        __builtin_prefetch(src, 0, 1);
        uint8_t *dst = up_batch_buf + up_batch_verts * stride;
        if (ptype == 4) {
            memcpy(dst, src, n * stride);
        } else if (ptype == 5) {
            for (uint32_t i = 0; i < n - 2u; i++) {
                uint32_t i0 = (i & 1u) ? (i + 1u) : i;
                uint32_t i1 = (i & 1u) ? i : (i + 1u);
                memcpy(dst, src + i0 * stride, stride);
                memcpy(dst + stride, src + i1 * stride, stride);
                memcpy(dst + 2u * stride, src + (i + 2u) * stride, stride);
                dst += 3u * stride;
            }
        } else {
            for (uint32_t i = 0; i < n - 2u; i++) {
                memcpy(dst, src, stride);
                memcpy(dst + stride, src + (i + 1u) * stride, stride);
                memcpy(dst + 2u * stride, src + (i + 2u) * stride, stride);
                dst += 3u * stride;
            }
        }
        up_batch_verts += add_verts;
        if (gdev->stream[0]) {
            res_release(gdev->stream[0]);
            g_buf_mod_gen++;
            if (mt_active) { uint32_t *p = cmd_alloc(CMD_SET_STREAM, 12); p[0] = 0; p[1] = 0; p[2] = gdev->stride[0]; }
        }
        gdev->stream[0] = 0;
        gdev->stream_mask &= (uint16_t)~1u;
        if (dt0) draw_ticks += SDL_GetPerformanceCounter() - dt0;
        if (rt0) c0_draw_rec_ticks += sh2_fast_ticks() - rt0;
        return 0;
    }

    up_batch_sync();
    if (mt_active) {
        mt_ensure_textures();
        uint32_t bytes = n * stride;
        uint8_t *p = cmd_alloc(CMD_DRAW_UP_RAW, 16 + bytes);
        uint32_t *u = (uint32_t *)p;
        u[0] = ptype; u[1] = stride; u[2] = n; u[3] = 1;
        memcpy_nt_arm64(p + 16, GPTR(ARG(3)), bytes);
        if (gdev->stream[0]) { res_release(gdev->stream[0]); g_buf_mod_gen++; }
        gdev->stream[0] = 0;
        gdev->stream_mask &= (uint16_t)~1u;
        if (rt0) c0_draw_rec_ticks += sh2_fast_ticks() - rt0;
        return 0;
    }
    render_draw_up_raw(ptype, stride, n, 1, GPTR(ARG(3)));
    if (rt0) c0_draw_rec_ticks += sh2_fast_ticks() - rt0;
    return 0;
}

static void render_draw_idx_up_raw(uint32_t pt, uint32_t min_v, uint32_t num_v, uint32_t prim_c, uint32_t idx_fmt, uint32_t stride, const void *vdata, const void *idata) {
    Uint64 dt0 = stats_on ? SDL_GetPerformanceCounter() : 0;
    uint32_t nidx = prim_verts(pt, prim_c), isz = idx_fmt == FMT_INDEX32 ? 4 : 2;
    uintptr_t base[16] = {0};
    GLuint bufs[16] = {dev->stream_buf};
    vring.buf = dev->stream_buf;
    base[0] = ring_put(&vring, GL_ARRAY_BUFFER, vdata, (min_v + num_v) * stride);
    draw_setup(base, bufs, 1u, stride);
    iring.buf = dev->index_buf;
    uintptr_t ioff = ring_put(&iring, GL_ELEMENT_ARRAY_BUFFER, idata, nidx * isz);
    sh2_up_draw();
    c1_up_out++;
    glDrawElements(prim_mode(pt), nidx, isz == 4 ? GL_UNSIGNED_INT : GL_UNSIGNED_SHORT, (void *)ioff);
    if (!mt_active && dev->stream[0]) res_release(dev->stream[0]);
    dev->stream[0] = 0;
    dev->stream_mask &= (uint16_t)~1u;
    if (!mt_active && dev->ib) res_release(dev->ib);
    dev->ib = 0;
    if (dt0) draw_ticks += SDL_GetPerformanceCounter() - dt0;
}

METHOD(dev_DrawIndexedPrimitiveUP, 9) {
    Uint64 rt0 = __builtin_expect(stats_on, 0) ? sh2_fast_ticks() : 0;
    up_batch_sync();
    if (mt_active) {
        mt_ensure_textures();
        uint32_t nidx = prim_verts(ARG(1), ARG(4)), isz = ARG(6) == FMT_INDEX32 ? 4 : 2, stride = ARG(8);
        uint32_t vbytes = (ARG(2) + ARG(3)) * stride, ibytes = nidx * isz;
        uint8_t *p = cmd_alloc(CMD_DRAW_IDX_UP_RAW, 28 + vbytes + ibytes);
        uint32_t *u = (uint32_t *)p;
        u[0] = ARG(1); u[1] = ARG(2); u[2] = ARG(3); u[3] = ARG(4);
        u[4] = ARG(6); u[5] = stride; u[6] = vbytes;
        if (vbytes) memcpy(p + 28, GPTR(ARG(7)), vbytes);
        if (ibytes) memcpy(p + 28 + vbytes, GPTR(ARG(5)), ibytes);
        if (gdev->stream[0]) { res_release(gdev->stream[0]); g_buf_mod_gen++; }
        gdev->stream[0] = 0;
        gdev->stream_mask &= (uint16_t)~1u;
        if (gdev->ib) res_release(gdev->ib);
        gdev->ib = 0;
        if (rt0) c0_draw_rec_ticks += sh2_fast_ticks() - rt0;
        return 0;
    }
    render_draw_idx_up_raw(ARG(1), ARG(2), ARG(3), ARG(4), ARG(6), ARG(8), GPTR(ARG(7)), GPTR(ARG(5)));
    if (rt0) c0_draw_rec_ticks += sh2_fast_ticks() - rt0;
    return 0;
}

METHOD(dev_CreateVertexShader, 5) { MEM32(ARG(3)) = shader_create_vs(ARG(1), ARG(2)); return 0; }
METHOD(dev_SetVertexShader, 2) {
    if (gdev->vs != ARG(1)) {
        up_batch_sync();
        gdev->vs = ARG(1);
        gdev->shader_key_gen++;
        g_buf_mod_gen++;
        if (mt_active) {
            shader_apply_vs_consts(gdev, ARG(1));
            *(uint32_t *)cmd_alloc(CMD_SET_VS, 4) = ARG(1);
        }
    }
    return 0;
}
METHOD(dev_GetVertexShader, 2) { MEM32(ARG(1)) = gdev->vs; return 0; }
static void delete_vs_gl(void *arg) {
    uint32_t h = *(uint32_t *)arg;
    shader_delete_vs(h);
    for (int i = 0; i < n_fmt_vaos; i++) {
        if (fmt_vaos[i].valid && fmt_vaos[i].vs == h) {
            fmt_vaos[i].valid = 0;
            if (cur_fmt_vao == &fmt_vaos[i]) cur_fmt_vao = NULL;
        }
    }
    sa_cache_ok = 0;
    dev->shader_key_gen++;
}
METHOD(dev_DeleteVertexShader, 2) {
    uint32_t h = ARG(1);
    d3d8_mt_note_sync(5);
    d3d8_mt_run(delete_vs_gl, &h);
    gdev->shader_key_gen++;
    return 0;
}
METHOD(dev_SetVertexShaderConstant, 4) {
    Uint64 st0 = __builtin_expect(stats_on, 0) ? sh2_fast_ticks() : 0;
    uint32_t r = ARG(1), n = ARG(3);
    if (r < 96) {
        if (r + n > 96) n = 96 - r;
        const void *src = n ? GPTR(ARG(2)) : NULL;
        if (n) {
            int diff;
            if (n == 1) {
                const uint64_t *a = (const uint64_t *)gdev->vsc[r], *b = (const uint64_t *)src;
                diff = ((a[0] ^ b[0]) | (a[1] ^ b[1])) != 0;
            } else if (n == 4) {
                diff = mem_diff64(gdev->vsc[r], src);
            } else {
                diff = memcmp(gdev->vsc[r], src, 16u * n) != 0;
            }
            if (diff) {
                up_batch_sync();
                memcpy(gdev->vsc[r], src, 16u * n);
                if (r < gdev->vsc_dirty_lo) gdev->vsc_dirty_lo = r;
                if (r + n > gdev->vsc_dirty_hi) gdev->vsc_dirty_hi = r + n;
                gdev->vsc_gen++;
                if (mt_active) {
                    uint8_t *p = cmd_alloc(CMD_SET_VSC, 8 + 16u * n);
                    uint32_t *u = (uint32_t *)p;
                    u[0] = r; u[1] = n;
                    memcpy(p + 8, src, 16u * n);
                }
            }
        }
    }
    if (st0) { c0_set_ticks += sh2_fast_ticks() - st0; c0_set_count++; }
    return 0;
}
METHOD(dev_GetVertexShaderConstant, 4) {
    uint32_t r = ARG(1), n = ARG(3);
    if (r < 96) memcpy(GPTR(ARG(2)), gdev->vsc[r], 16 * (r + n > 96 ? 96 - r : n));
    return 0;
}
METHOD(dev_SetStreamSource, 4) {
    uint32_t s = ARG(1);
    if (s >= 16) return D3DERR_INVALIDCALL;
    if (gdev->stream[s] == ARG(2) && gdev->stride[s] == ARG(3)) return 0;
    if (ARG(2)) res_addref(ARG(2));
    if (gdev->stream[s]) res_release(gdev->stream[s]);
    gdev->stream[s] = ARG(2);
    gdev->stride[s] = ARG(3);
    if (ARG(2)) gdev->stream_mask |= (uint16_t)(1u << s);
    else gdev->stream_mask &= (uint16_t)~(1u << s);
    g_buf_mod_gen++;
    if (mt_active) {
        uint32_t *p = cmd_alloc(CMD_SET_STREAM, 12);
        p[0] = s; p[1] = ARG(2); p[2] = ARG(3);
    }
    return 0;
}
METHOD(dev_GetStreamSource, 4) {
    uint32_t s = ARG(1) & 15;
    if (gdev->stream[s]) res_addref(gdev->stream[s]);
    MEM32(ARG(2)) = gdev->stream[s];
    MEM32(ARG(3)) = gdev->stride[s];
    return 0;
}
METHOD(dev_SetIndices, 3) {
    if (gdev->ib == ARG(1) && gdev->base_vertex == ARG(2)) return 0;
    if (ARG(1)) res_addref(ARG(1));
    if (gdev->ib) res_release(gdev->ib);
    gdev->ib = ARG(1);
    gdev->base_vertex = ARG(2);
    if (mt_active) {
        uint32_t *p = cmd_alloc(CMD_SET_INDICES, 8);
        p[0] = ARG(1); p[1] = ARG(2);
    }
    return 0;
}
METHOD(dev_GetIndices, 3) {
    if (gdev->ib) res_addref(gdev->ib);
    MEM32(ARG(1)) = gdev->ib;
    MEM32(ARG(2)) = gdev->base_vertex;
    return 0;
}
METHOD(dev_CreatePixelShader, 3) { MEM32(ARG(2)) = shader_create_ps(ARG(1)); return 0; }
METHOD(dev_SetPixelShader, 2) {
    if (gdev->ps != ARG(1)) {
        up_batch_sync();
        gdev->ps = ARG(1);
        gdev->shader_key_gen++;
        if (mt_active) *(uint32_t *)cmd_alloc(CMD_SET_PS, 4) = ARG(1);
    }
    return 0;
}
METHOD(dev_GetPixelShader, 2) { MEM32(ARG(1)) = gdev->ps; return 0; }
static void delete_ps_gl(void *arg) {
    shader_delete_ps(*(uint32_t *)arg);
    dev->shader_key_gen++;
}
METHOD(dev_DeletePixelShader, 2) {
    uint32_t h = ARG(1);
    d3d8_mt_note_sync(5);
    d3d8_mt_run(delete_ps_gl, &h);
    gdev->shader_key_gen++;
    return 0;
}
METHOD(dev_SetPixelShaderConstant, 4) {
    uint32_t r = ARG(1), n = ARG(3);
    if (r < 8) {
        if (r + n > 8) n = 8 - r;
        const void *src = n ? GPTR(ARG(2)) : NULL;
        if (n) {
            int diff;
            if (n == 1) {
                const uint64_t *a = (const uint64_t *)gdev->psc[r], *b = (const uint64_t *)src;
                diff = ((a[0] ^ b[0]) | (a[1] ^ b[1])) != 0;
            } else {
                diff = memcmp(gdev->psc[r], src, 16u * n) != 0;
            }
            if (diff) {
                up_batch_sync();
                memcpy(gdev->psc[r], src, 16u * n);
                gdev->psc_gen++;
                if (mt_active) {
                    uint8_t *p = cmd_alloc(CMD_SET_PSC, 8 + 16u * n);
                    uint32_t *u = (uint32_t *)p;
                    u[0] = r; u[1] = n;
                    memcpy(p + 8, src, 16u * n);
                }
            }
        }
    }
    return 0;
}
METHOD(dev_GetPixelShaderConstant, 4) {
    uint32_t r = ARG(1), n = ARG(3);
    if (r < 8) memcpy(GPTR(ARG(2)), gdev->psc[r], 16 * (r + n > 8 ? 8 - r : n));
    return 0;
}

METHOD(dev_GetFrontBuffer, 2) { up_batch_sync(); return res_read_front(ARG(1)); }
METHOD(dev_CopyRects, 6) { up_batch_sync(); return res_copy_rects(ARG(1), ARG(2), ARG(3), ARG(4), ARG(5)); }

static const ComEntry dev_vt[] = {
    {"IDirect3DDevice8::QueryInterface", dev_QueryInterface}, {"IDirect3DDevice8::AddRef", dev_AddRef},
    {"IDirect3DDevice8::Release", dev_Release}, {"IDirect3DDevice8::TestCooperativeLevel", dev_TestCooperativeLevel},
    {"IDirect3DDevice8::GetAvailableTextureMem", dev_GetAvailableTextureMem},
    {"IDirect3DDevice8::ResourceManagerDiscardBytes", dev_ResourceManagerDiscardBytes},
    {"IDirect3DDevice8::GetDirect3D", dev_GetDirect3D}, {"IDirect3DDevice8::GetDeviceCaps", dev_GetDeviceCaps},
    {"IDirect3DDevice8::GetDisplayMode", dev_GetDisplayMode},
    {"IDirect3DDevice8::GetCreationParameters", dev_GetCreationParameters},
    {"IDirect3DDevice8::SetCursorProperties", dev_SetCursorProperties},
    {"IDirect3DDevice8::SetCursorPosition", dev_SetCursorPosition}, {"IDirect3DDevice8::ShowCursor", dev_ShowCursor},
    {"IDirect3DDevice8::CreateAdditionalSwapChain", NULL}, {"IDirect3DDevice8::Reset", dev_Reset},
    {"IDirect3DDevice8::Present", dev_Present}, {"IDirect3DDevice8::GetBackBuffer", dev_GetBackBuffer},
    {"IDirect3DDevice8::GetRasterStatus", dev_GetRasterStatus}, {"IDirect3DDevice8::SetGammaRamp", dev_SetGammaRamp},
    {"IDirect3DDevice8::GetGammaRamp", dev_GetGammaRamp}, {"IDirect3DDevice8::CreateTexture", dev_CreateTexture},
    {"IDirect3DDevice8::CreateVolumeTexture", NULL}, {"IDirect3DDevice8::CreateCubeTexture", dev_CreateCubeTexture},
    {"IDirect3DDevice8::CreateVertexBuffer", dev_CreateVertexBuffer},
    {"IDirect3DDevice8::CreateIndexBuffer", dev_CreateIndexBuffer},
    {"IDirect3DDevice8::CreateRenderTarget", dev_CreateRenderTarget},
    {"IDirect3DDevice8::CreateDepthStencilSurface", dev_CreateDepthStencilSurface},
    {"IDirect3DDevice8::CreateImageSurface", dev_CreateImageSurface}, {"IDirect3DDevice8::CopyRects", dev_CopyRects},
    {"IDirect3DDevice8::UpdateTexture", NULL}, {"IDirect3DDevice8::GetFrontBuffer", dev_GetFrontBuffer},
    {"IDirect3DDevice8::SetRenderTarget", dev_SetRenderTarget}, {"IDirect3DDevice8::GetRenderTarget", dev_GetRenderTarget},
    {"IDirect3DDevice8::GetDepthStencilSurface", dev_GetDepthStencilSurface},
    {"IDirect3DDevice8::BeginScene", dev_BeginScene}, {"IDirect3DDevice8::EndScene", dev_EndScene},
    {"IDirect3DDevice8::Clear", dev_Clear}, {"IDirect3DDevice8::SetTransform", dev_SetTransform},
    {"IDirect3DDevice8::GetTransform", dev_GetTransform}, {"IDirect3DDevice8::MultiplyTransform", dev_MultiplyTransform},
    {"IDirect3DDevice8::SetViewport", dev_SetViewport}, {"IDirect3DDevice8::GetViewport", dev_GetViewport},
    {"IDirect3DDevice8::SetMaterial", dev_SetMaterial}, {"IDirect3DDevice8::GetMaterial", dev_GetMaterial},
    {"IDirect3DDevice8::SetLight", dev_SetLight}, {"IDirect3DDevice8::GetLight", NULL},
    {"IDirect3DDevice8::LightEnable", dev_LightEnable}, {"IDirect3DDevice8::GetLightEnable", dev_GetLightEnable},
    {"IDirect3DDevice8::SetClipPlane", dev_SetClipPlane}, {"IDirect3DDevice8::GetClipPlane", NULL},
    {"IDirect3DDevice8::SetRenderState", dev_SetRenderState}, {"IDirect3DDevice8::GetRenderState", dev_GetRenderState},
    {"IDirect3DDevice8::BeginStateBlock", dev_BeginStateBlock}, {"IDirect3DDevice8::EndStateBlock", dev_EndStateBlock},
    {"IDirect3DDevice8::ApplyStateBlock", dev_ApplyStateBlock},
    {"IDirect3DDevice8::CaptureStateBlock", dev_CaptureStateBlock},
    {"IDirect3DDevice8::DeleteStateBlock", dev_DeleteStateBlock},
    {"IDirect3DDevice8::CreateStateBlock", dev_CreateStateBlock},
    {"IDirect3DDevice8::SetClipStatus", dev_SetClipStatus}, {"IDirect3DDevice8::GetClipStatus", dev_GetClipStatus},
    {"IDirect3DDevice8::GetTexture", dev_GetTexture}, {"IDirect3DDevice8::SetTexture", dev_SetTexture},
    {"IDirect3DDevice8::GetTextureStageState", dev_GetTextureStageState},
    {"IDirect3DDevice8::SetTextureStageState", dev_SetTextureStageState},
    {"IDirect3DDevice8::ValidateDevice", dev_ValidateDevice}, {"IDirect3DDevice8::GetInfo", NULL},
    {"IDirect3DDevice8::SetPaletteEntries", dev_SetPaletteEntries},
    {"IDirect3DDevice8::GetPaletteEntries", dev_GetPaletteEntries},
    {"IDirect3DDevice8::SetCurrentTexturePalette", dev_SetCurrentTexturePalette},
    {"IDirect3DDevice8::GetCurrentTexturePalette", dev_GetCurrentTexturePalette},
    {"IDirect3DDevice8::DrawPrimitive", dev_DrawPrimitive},
    {"IDirect3DDevice8::DrawIndexedPrimitive", dev_DrawIndexedPrimitive},
    {"IDirect3DDevice8::DrawPrimitiveUP", dev_DrawPrimitiveUP},
    {"IDirect3DDevice8::DrawIndexedPrimitiveUP", dev_DrawIndexedPrimitiveUP},
    {"IDirect3DDevice8::ProcessVertices", NULL}, {"IDirect3DDevice8::CreateVertexShader", dev_CreateVertexShader},
    {"IDirect3DDevice8::SetVertexShader", dev_SetVertexShader}, {"IDirect3DDevice8::GetVertexShader", dev_GetVertexShader},
    {"IDirect3DDevice8::DeleteVertexShader", dev_DeleteVertexShader},
    {"IDirect3DDevice8::SetVertexShaderConstant", dev_SetVertexShaderConstant},
    {"IDirect3DDevice8::GetVertexShaderConstant", dev_GetVertexShaderConstant},
    {"IDirect3DDevice8::GetVertexShaderDeclaration", NULL}, {"IDirect3DDevice8::GetVertexShaderFunction", NULL},
    {"IDirect3DDevice8::SetStreamSource", dev_SetStreamSource}, {"IDirect3DDevice8::GetStreamSource", dev_GetStreamSource},
    {"IDirect3DDevice8::SetIndices", dev_SetIndices}, {"IDirect3DDevice8::GetIndices", dev_GetIndices},
    {"IDirect3DDevice8::CreatePixelShader", dev_CreatePixelShader},
    {"IDirect3DDevice8::SetPixelShader", dev_SetPixelShader}, {"IDirect3DDevice8::GetPixelShader", dev_GetPixelShader},
    {"IDirect3DDevice8::DeletePixelShader", dev_DeletePixelShader},
    {"IDirect3DDevice8::SetPixelShaderConstant", dev_SetPixelShaderConstant},
    {"IDirect3DDevice8::GetPixelShaderConstant", dev_GetPixelShaderConstant},
    {"IDirect3DDevice8::GetPixelShaderFunction", NULL}, {"IDirect3DDevice8::DrawRectPatch", NULL},
    {"IDirect3DDevice8::DrawTriPatch", NULL}, {"IDirect3DDevice8::DeletePatch", NULL},
};

static uint32_t device_vtable(void) { return com_vtable(dev_vt, sizeof dev_vt / sizeof *dev_vt); }

#define PRIM_BATCH_MAX 256u
#define PRIM_BATCH_IDX_CAP 32768u
static struct {
    uint32_t pt, count, max_v_end, idx_est;
    struct { uint32_t start_v, nverts; } items[PRIM_BATCH_MAX];
} pb;
static uint32_t pb_idx32[PRIM_BATCH_IDX_CAP];

static void prim_batch_flush(void) {
    uint32_t cnt = pb.count;
    if (!cnt) return;
    pb.count = 0;
    uint32_t pt = pb.pt;
    if (cnt == 1) {
        uint32_t n = pb.items[0].nverts;
        render_draw_prim(pt, pb.items[0].start_v, pt == 4 ? n / 3u : n - 2u);
        return;
    }
    if (pt == 4) {
        int contig = 1;
        uint32_t total_v = pb.items[0].nverts;
        for (uint32_t i = 1; i < cnt; i++) {
            if (pb.items[i].start_v != pb.items[i - 1].start_v + pb.items[i - 1].nverts) { contig = 0; break; }
            total_v += pb.items[i].nverts;
        }
        if (contig) {
            render_draw_prim(4, pb.items[0].start_v, total_v / 3u);
            return;
        }
    }
    Uint64 dt0 = stats_on ? SDL_GetPerformanceCounter() : 0;
    uintptr_t base[16];
    GLuint bufs[16];
    uint16_t smask = stream_bases(base, bufs, pb.max_v_end);
    draw_setup(base, bufs, smask, 0);
    int is32 = pb.max_v_end > 0x10000u;
    uint32_t total = 0;
    if (is32) {
        uint32_t *dst = pb_idx32;
        if (pt == 5) {
            for (uint32_t k = 0; k < cnt; k++) {
                uint32_t s = pb.items[k].start_v, n = pb.items[k].nverts;
                if (k > 0) {
                    uint32_t last_v = pb.items[k - 1].start_v + pb.items[k - 1].nverts - 1u;
                    if (total & 1u) dst[total++] = last_v;
                    dst[total++] = last_v;
                    dst[total++] = s;
                }
                for (uint32_t j = 0; j < n; j++) dst[total++] = s + j;
            }
        } else {
            for (uint32_t k = 0; k < cnt; k++) {
                uint32_t s = pb.items[k].start_v, n = pb.items[k].nverts;
                for (uint32_t j = 0; j < n; j++) dst[total++] = s + j;
            }
        }
    } else {
        uint16_t *dst = (uint16_t *)pb_idx32;
#if defined(__aarch64__) || defined(_M_ARM64)
        static const uint16_t ramp_data[8] = {0, 1, 2, 3, 4, 5, 6, 7};
        uint16x8_t vramp = vld1q_u16(ramp_data);
#endif
        if (pt == 5) {
            for (uint32_t k = 0; k < cnt; k++) {
                uint32_t s = pb.items[k].start_v, n = pb.items[k].nverts;
                if (k > 0) {
                    uint16_t last_v = (uint16_t)(pb.items[k - 1].start_v + pb.items[k - 1].nverts - 1u);
                    if (total & 1u) dst[total++] = last_v;
                    dst[total++] = last_v;
                    dst[total++] = (uint16_t)s;
                }
                uint32_t j = 0;
#if defined(__aarch64__) || defined(_M_ARM64)
                if (n >= 8) {
                    uint16x8_t vs = vaddq_u16(vdupq_n_u16((uint16_t)s), vramp);
                    uint16x8_t vstep = vdupq_n_u16(8);
                    for (; j + 8 <= n; j += 8) {
                        vst1q_u16(dst + total, vs);
                        total += 8;
                        vs = vaddq_u16(vs, vstep);
                    }
                }
#endif
                for (; j < n; j++) dst[total++] = (uint16_t)(s + j);
            }
        } else {
            for (uint32_t k = 0; k < cnt; k++) {
                uint32_t s = pb.items[k].start_v, n = pb.items[k].nverts;
                uint32_t j = 0;
#if defined(__aarch64__) || defined(_M_ARM64)
                if (n >= 8) {
                    uint16x8_t vs = vaddq_u16(vdupq_n_u16((uint16_t)s), vramp);
                    uint16x8_t vstep = vdupq_n_u16(8);
                    for (; j + 8 <= n; j += 8) {
                        vst1q_u16(dst + total, vs);
                        total += 8;
                        vs = vaddq_u16(vs, vstep);
                    }
                }
#endif
                for (; j < n; j++) dst[total++] = (uint16_t)(s + j);
            }
        }
    }
    iring.buf = dev->index_buf;
    uintptr_t ioff = ring_put(&iring, GL_ELEMENT_ARRAY_BUFFER, pb_idx32, total * (is32 ? 4u : 2u));
    sh2_up_draw();
    c1_prim_out++;
    glDrawElements(prim_mode(pt), (GLsizei)total, is32 ? GL_UNSIGNED_INT : GL_UNSIGNED_SHORT, (void *)ioff);
    if (dt0) draw_ticks += SDL_GetPerformanceCounter() - dt0;
}

static void prim_batch_add(uint32_t pt, uint32_t start_v, uint32_t prim_c) {
    c1_prim_in++;
    if ((pt != 4 && pt != 5) || !prim_c) {
        if (pb.count) prim_batch_flush();
        render_draw_prim(pt, start_v, prim_c);
        return;
    }
    uint32_t nverts = prim_verts(pt, prim_c);
    uint32_t need = nverts + (pb.count ? 3u : 0u);
    if (pb.count && (pb.pt != pt || pb.count >= PRIM_BATCH_MAX || pb.idx_est + need > PRIM_BATCH_IDX_CAP))
        prim_batch_flush();
    if (!pb.count) { pb.pt = pt; pb.max_v_end = 0; pb.idx_est = 0; }
    pb.items[pb.count].start_v = start_v;
    pb.items[pb.count].nverts = nverts;
    pb.count++;
    pb.idx_est += need;
    if (start_v + nverts > pb.max_v_end) pb.max_v_end = start_v + nverts;
}

#define IDX_BATCH_MAX 256u
#define IDX_BATCH_CAP 65536u
static struct {
    uint32_t pt, count, min_v_all, max_v_end, has_zero_nv, idx_est;
    struct { uint32_t min_v, num_v, start_i, prim_c, nidx; } items[IDX_BATCH_MAX];
} ib_b;
static uint32_t ib_batch_tmp[IDX_BATCH_CAP];

static void idx_batch_flush(void) {
    uint32_t cnt = ib_b.count;
    if (!cnt) return;
    ib_b.count = 0;
    uint32_t pt = ib_b.pt;
    if (cnt == 1) {
        render_draw_idx(pt, ib_b.items[0].min_v, ib_b.items[0].num_v, ib_b.items[0].start_i, ib_b.items[0].prim_c);
        return;
    }
    if (pt == 4) {
        int contig = 1;
        uint32_t total_prim = ib_b.items[0].prim_c;
        for (uint32_t i = 1; i < cnt; i++) {
            if (ib_b.items[i].start_i != ib_b.items[i - 1].start_i + ib_b.items[i - 1].nidx) { contig = 0; break; }
            total_prim += ib_b.items[i].prim_c;
        }
        if (contig) {
            uint32_t min_v = ib_b.has_zero_nv ? 0u : ib_b.min_v_all;
            uint32_t num_v = ib_b.has_zero_nv ? 0u : (ib_b.max_v_end > min_v ? ib_b.max_v_end - min_v : 0u);
            render_draw_idx(4, min_v, num_v, ib_b.items[0].start_i, total_prim);
            return;
        }
    }
    Res *ib = res_of(dev->ib);
    int is32 = ib ? (ib->fmt == FMT_INDEX32) : 0;
    uint32_t isz = is32 ? 4u : 2u;
    uint32_t max_end_bytes = 0;
    for (uint32_t i = 0; i < cnt; i++) {
        uint32_t end_b = (ib_b.items[i].start_i + ib_b.items[i].nidx) * isz;
        if (end_b > max_end_bytes) max_end_bytes = end_b;
    }
    if (!ib || !ib->r_shadow || max_end_bytes > ib->r_shadow_size || ib_b.idx_est > IDX_BATCH_CAP) {
        for (uint32_t i = 0; i < cnt; i++)
            render_draw_idx(pt, ib_b.items[i].min_v, ib_b.items[i].num_v, ib_b.items[i].start_i, ib_b.items[i].prim_c);
        return;
    }
    Uint64 dt0 = stats_on ? SDL_GetPerformanceCounter() : 0;
    int32_t vend_i = dev->base_vertex + (int32_t)ib_b.max_v_end;
    uint32_t v_end = (!ib_b.has_zero_nv && ib_b.max_v_end && vend_i > 0) ? (uint32_t)vend_i : 0u;
    uintptr_t base[16];
    GLuint bufs[16];
    uint16_t smask = stream_bases(base, bufs, v_end);
    draw_setup(base, bufs, smask, 0);
    uint32_t total = 0;
    if (is32) {
        const uint32_t *rsrc = (const uint32_t *)ib->r_shadow;
        uint32_t *dst = ib_batch_tmp;
        if (pt == 5) {
            for (uint32_t k = 0; k < cnt; k++) {
                const uint32_t *s = rsrc + ib_b.items[k].start_i;
                uint32_t n = ib_b.items[k].nidx;
                if (k > 0) {
                    uint32_t last_v = dst[total - 1u];
                    uint32_t first_v = s[0];
                    if (total & 1u) dst[total++] = last_v;
                    dst[total++] = last_v;
                    dst[total++] = first_v;
                }
                memcpy(dst + total, s, n * 4u);
                total += n;
            }
        } else {
            for (uint32_t k = 0; k < cnt; k++) {
                uint32_t n = ib_b.items[k].nidx;
                memcpy(dst + total, rsrc + ib_b.items[k].start_i, n * 4u);
                total += n;
            }
        }
    } else {
        const uint16_t *rsrc = (const uint16_t *)ib->r_shadow;
        uint16_t *dst = (uint16_t *)ib_batch_tmp;
        if (pt == 5) {
            for (uint32_t k = 0; k < cnt; k++) {
                const uint16_t *s = rsrc + ib_b.items[k].start_i;
                uint32_t n = ib_b.items[k].nidx;
                if (k > 0) {
                    uint16_t last_v = dst[total - 1u];
                    uint16_t first_v = s[0];
                    if (total & 1u) dst[total++] = last_v;
                    dst[total++] = last_v;
                    dst[total++] = first_v;
                }
                memcpy(dst + total, s, n * 2u);
                total += n;
            }
        } else {
            for (uint32_t k = 0; k < cnt; k++) {
                uint32_t n = ib_b.items[k].nidx;
                memcpy(dst + total, rsrc + ib_b.items[k].start_i, n * 2u);
                total += n;
            }
        }
    }
    iring.buf = dev->index_buf;
    uintptr_t ioff = ring_put(&iring, GL_ELEMENT_ARRAY_BUFFER, ib_batch_tmp, total * isz);
    sh2_up_draw();
    c1_idx_out++;
#ifdef SH2_GLES
    if (p_glDrawElementsBaseVertex)
        glDrawElementsBaseVertex(prim_mode(pt), (GLsizei)total, is32 ? GL_UNSIGNED_INT : GL_UNSIGNED_SHORT, (void *)ioff, dev->base_vertex);
    else
        glDrawElements(prim_mode(pt), (GLsizei)total, is32 ? GL_UNSIGNED_INT : GL_UNSIGNED_SHORT, (void *)ioff);
#else
    glDrawElementsBaseVertex(prim_mode(pt), (GLsizei)total, is32 ? GL_UNSIGNED_INT : GL_UNSIGNED_SHORT, (void *)ioff, dev->base_vertex);
#endif
    if (dt0) draw_ticks += SDL_GetPerformanceCounter() - dt0;
}

static void idx_batch_add(uint32_t pt, uint32_t min_v, uint32_t num_v, uint32_t start_i, uint32_t prim_c) {
    c1_idx_in++;
    if ((pt != 4 && pt != 5) || !prim_c
#ifdef SH2_GLES
        || (!p_glDrawElementsBaseVertex && dev->base_vertex)
#endif
    ) {
        if (ib_b.count) idx_batch_flush();
        render_draw_idx(pt, min_v, num_v, start_i, prim_c);
        return;
    }
    uint32_t nidx = prim_verts(pt, prim_c);
    uint32_t need = nidx + (ib_b.count && pt == 5 ? 3u : 0u);
    if (ib_b.count && (ib_b.pt != pt || ib_b.count >= IDX_BATCH_MAX || ib_b.idx_est + need > IDX_BATCH_CAP))
        idx_batch_flush();
    if (!ib_b.count) {
        ib_b.pt = pt;
        ib_b.min_v_all = min_v;
        ib_b.max_v_end = min_v + num_v;
        ib_b.has_zero_nv = (num_v == 0);
        ib_b.idx_est = 0;
    } else {
        if (!num_v) ib_b.has_zero_nv = 1;
        else {
            if (min_v < ib_b.min_v_all) ib_b.min_v_all = min_v;
            if (min_v + num_v > ib_b.max_v_end) ib_b.max_v_end = min_v + num_v;
        }
    }
    ib_b.items[ib_b.count].min_v = min_v;
    ib_b.items[ib_b.count].num_v = num_v;
    ib_b.items[ib_b.count].start_i = start_i;
    ib_b.items[ib_b.count].prim_c = prim_c;
    ib_b.items[ib_b.count].nidx = nidx;
    ib_b.count++;
    ib_b.idx_est += need;
}

/* Clean process exit (patch 0019): tear SDL down before exit() so the
 * KMSDRM display mode is restored and EmulationStation comes back
 * (bare exit() left the screen black). SDL_Quit destroys the window and
 * GL context and restores the display; runs on the guest thread at
 * ExitProcess time (the pragmatic fix -- the guest owns the main loop
 * during gameplay, so there is no main thread to defer to).
 * Hardware-verified by Brandon; headless cannot prove display restore. */
void cri_adx_shutdown(void);

/* ---- Fase 4B: GLES render thread executor ---- */
static void render_exec_cmdbuf(CmdBuf *cb) {
    static const uint8_t rs_affects_gl[RS_COUNT] = {
        [7] = 1, [8] = 1, [14] = 1, [19] = 1, [20] = 1, [22] = 1, [23] = 1, [27] = 1,
        [47] = 1, [52] = 1, [53] = 1, [54] = 1, [55] = 1, [56] = 1, [57] = 1, [58] = 1, [59] = 1,
        [168] = 1, [171] = 1,
    };
    static const uint8_t rs_affects_key[RS_COUNT] = {
        [15] = 1, [25] = 1, [28] = 1, [29] = 1, [35] = 1, [52] = 1, [137] = 1, [140] = 1, [141] = 1,
        [142] = 1, [143] = 1, [145] = 1, [146] = 1, [147] = 1, [148] = 1, [151] = 1, [168] = 1,
    };
    static const uint8_t tss_affects_key[TSS_COUNT] = {
        [1] = 1, [2] = 1, [3] = 1, [4] = 1, [5] = 1, [6] = 1,
        [11] = 1, [24] = 1, [26] = 1, [27] = 1, [28] = 1,
    };
    static const uint8_t tss_affects_samp[TSS_COUNT] = {
        [13] = 1, [14] = 1, [15] = 1, [16] = 1, [17] = 1, [18] = 1, [25] = 1,
    };
    uint32_t pos = 0;
    while (pos < cb->used) {
        const CmdHdr *h = (const CmdHdr *)(cb->data + pos);
        if (pos + h->size < cb->used) __builtin_prefetch(cb->data + pos + h->size, 0, 1);
        const uint8_t *pl = (const uint8_t *)(h + 1);
        const uint32_t *u = (const uint32_t *)pl;
        if (h->type != CMD_DRAW_PRIM && pb.count) prim_batch_flush();
        if (h->type != CMD_DRAW_IDX && ib_b.count) idx_batch_flush();
        switch (h->type) {
        case CMD_FREE_RES:
            res_free_gl(*(Res *const *)pl);
            break;
        case CMD_SET_RT: {
            dev->rt = u[0]; dev->ds = u[1];
            res_bind_targets();
            Res *r = res_of(dev->rt);
            dev->vp_x = dev->vp_y = 0;
            dev->vp_w = r->w; dev->vp_h = r->h;
            dev->rs_gen++; dev->vp_gen++;
            break;
        }
        case CMD_CLEAR: {
            float z;
            memcpy(&z, pl + 16, 4);
            gl_clear(u[0], u[0] ? (const int32_t *)(pl + 20) : NULL, u[1], u[2], z, u[3]);
            break;
        }
        case CMD_SET_XFORM: {
            float *m = transform_slot(u[0]);
            if (m) { memcpy(m, pl + 4, 64); transform_changed(u[0]); }
            break;
        }
        case CMD_MUL_XFORM: {
            float *m = transform_slot(u[0]);
            if (m) { d3d8_mat4_mul(m, m, (const float *)(pl + 4)); transform_changed(u[0]); }
            break;
        }
        case CMD_SET_VP: {
            const float *f = (const float *)pl;
            dev->vp_x = f[0]; dev->vp_y = f[1]; dev->vp_w = f[2]; dev->vp_h = f[3];
            dev->vp_minz = f[4]; dev->vp_maxz = f[5];
            dev->vp_gen++;
            break;
        }
        case CMD_SET_MAT:
            memcpy(dev->material, pl, 68);
            dev->mat_gen++;
            break;
        case CMD_SET_LIGHT: {
            Light *l = &dev->light[u[0]];
            uint32_t old_type = l->type;
            float old_theta = l->theta, old_phi = l->phi;
            memcpy(l, pl + 4, 104);
            if (l->theta != old_theta) l->cos_half_theta = cosf(l->theta * 0.5f);
            if (l->phi != old_phi) l->cos_half_phi = cosf(l->phi * 0.5f);
            dev->mat_gen++;
            if (l->type != old_type) dev->shader_key_gen++;
            break;
        }
        case CMD_LIGHT_EN:
            dev->light_on[u[0]] = (int)u[1];
            dev->mat_gen++; dev->shader_key_gen++;
            break;
        case CMD_SET_RS: {
            uint32_t old_v = dev->rs[u[0]];
            dev->rs[u[0]] = u[1];
            if (u[0] == 139) dev->mat_gen++;
            if (rs_affects_gl[u[0]]) dev->rs_gen++;
            if (rs_affects_key[u[0]] || (u[0] == 24 && ((old_v & 255u) == 0) != ((u[1] & 255u) == 0))) dev->shader_key_gen++;
            break;
        }
        case CMD_APPLY_BLOCK:
            block_apply_d(dev, (const Block *)pl, 1);
            break;
        case CMD_SET_TEX: {
            Res *old_r = res_of(dev->tex[u[0]]);
            Res *new_r = res_of(u[1]);
            int old_tt = old_r ? (old_r->kind == RES_CUBE ? 2 : 1) : 0;
            int new_tt = new_r ? (new_r->kind == RES_CUBE ? 2 : 1) : 0;
            dev->tex[u[0]] = u[1];
            dev->tex_dirty_mask |= (uint8_t)(1u << u[0]);
            if (old_tt != new_tt) dev->shader_key_gen++;
            g_tex_dirty_gen++;
            break;
        }
        case CMD_SET_TSS:
            dev->tss[u[0]][u[1]] = u[2];
            if (tss_affects_samp[u[1]]) dev->tss_gen++;
            if (tss_affects_key[u[1]]) dev->shader_key_gen++;
            break;
        case CMD_SET_PAL:
            memcpy(dev->palette[u[0]], pl + 4, 1024);
            g_tex_dirty_gen++; g_tex_content_gen++;
            break;
        case CMD_SET_CUR_PAL:
            dev->cur_palette = u[0];
            g_tex_dirty_gen++; g_tex_content_gen++;
            break;
        case CMD_SET_VS:
            dev->vs = u[0];
            dev->shader_key_gen++;
            break;
        case CMD_SET_VSC:
            memcpy(dev->vsc[u[0]], pl + 8, 16u * u[1]);
            if (u[0] < dev->vsc_dirty_lo) dev->vsc_dirty_lo = u[0];
            if (u[0] + u[1] > dev->vsc_dirty_hi) dev->vsc_dirty_hi = u[0] + u[1];
            dev->vsc_gen++;
            break;
        case CMD_SET_STREAM:
            dev->stream[u[0]] = u[1];
            dev->stride[u[0]] = u[2];
            if (u[1]) dev->stream_mask |= (uint16_t)(1u << u[0]);
            else dev->stream_mask &= (uint16_t)~(1u << u[0]);
            break;
        case CMD_SET_INDICES:
            dev->ib = u[0];
            dev->base_vertex = u[1];
            break;
        case CMD_SET_PS:
            dev->ps = u[0];
            dev->shader_key_gen++;
            break;
        case CMD_SET_PSC:
            memcpy(dev->psc[u[0]], pl + 8, 16u * u[1]);
            dev->psc_gen++;
            break;
        case CMD_SET_GAMMA:
            gamma_active = (int)u[0];
            memcpy(gamma_ramp, pl + 4, sizeof gamma_ramp);
            gamma_dirty = 1;
            break;
        case CMD_BUF_UPLOAD: {
            BufUpHdr hdr;
            memcpy(&hdr, pl, sizeof hdr);
            gl_buf_exec_upload(&hdr, pl + sizeof hdr);
            break;
        }
        case CMD_UPLOAD_TEX:
            res_upload_dirty(*(Res *const *)pl);
            break;
        case CMD_ENSURE_TEX:
            res_ensure_gl(*(Res *const *)pl);
            break;
        case CMD_TEX_LEVEL: {
            TexLvlHdr hdr;
            memcpy(&hdr, pl, sizeof hdr);
            res_upload_level_data(hdr.t, hdr.s, pl + sizeof hdr);
            break;
        }
        case CMD_DRAW_PRIM:
            prim_batch_add(u[0], u[1], u[2]);
            break;
        case CMD_DRAW_IDX:
            idx_batch_add(u[0], u[1], u[2], u[3], u[4]);
            break;
        case CMD_DRAW_UP_RAW:
            render_draw_up_raw(u[0], u[1], u[2], u[3], pl + 16);
            break;
        case CMD_DRAW_IDX_UP_RAW:
            render_draw_idx_up_raw(u[0], u[1], u[2], u[3], u[4], u[5], pl + 28, pl + 28 + u[6]);
            break;
        case CMD_COPY_RECTS_RT: {
            CopyRectsRtHdr hdr;
            memcpy(&hdr, pl, sizeof hdr);
            uint32_t cnt = hdr.n ? hdr.n : 1;
            const int32_t *rects = hdr.has_rects ? (const int32_t *)(pl + sizeof hdr) : NULL;
            const int32_t *points = hdr.has_points ? (const int32_t *)(pl + sizeof hdr + (hdr.has_rects ? cnt * 16u : 0)) : NULL;
            res_copy_rects_rt_gl(hdr.src, hdr.dst, hdr.n, rects, points);
            break;
        }
        case CMD_CALL: {
            MtCall c;
            memcpy(&c, pl, sizeof c);
            c.fn(c.arg);
            break;
        }
        case CMD_PRESENT:
            present_do_gl((int)u[0]);
            break;
        }
        pos += h->size;
    }
    if (pb.count) prim_batch_flush();
    if (ib_b.count) idx_batch_flush();
    cb->used = 0;
}

static void pin_self_core(int core) {
#ifdef __linux__
    if (getenv("SH2_NO_PIN")) return;
    long ncpu = sysconf(_SC_NPROCESSORS_ONLN);
    if (ncpu < 4 || core < 0 || core >= CPU_SETSIZE) return;
    cpu_set_t set;
    CPU_ZERO(&set);
    CPU_SET(core, &set);
    pthread_setaffinity_np(pthread_self(), sizeof(set), &set);
#else
    (void)core;
#endif
}

static void *render_thread_main(void *arg) {
    (void)arg;
    SDL_GL_MakeCurrent(rt_window, gl_ctx);
    pin_self_core(1);
    pthread_mutex_lock(&mt_mx);
    mt_ready = 1;
    pthread_cond_signal(&mt_cond_done);
    for (;;) {
        while (mt_exec_buf < 0 && !mt_stop) pthread_cond_wait(&mt_cond_go, &mt_mx);
        if (mt_stop && mt_exec_buf < 0) break;
        int idx = mt_exec_buf;
        pthread_mutex_unlock(&mt_mx);
        render_exec_cmdbuf(&mt_cmds[idx]);
        pthread_mutex_lock(&mt_mx);
        mt_exec_buf = -1;
        mt_busy = 0;
        pthread_cond_signal(&mt_cond_done);
    }
    pthread_mutex_unlock(&mt_mx);
    SDL_GL_MakeCurrent(rt_window, NULL);
    return NULL;
}

static void d3d8_mt_start(void) {
    if (mt_active) return;
    r_dev = *gdev;
    dev = &r_dev;
    SDL_GL_MakeCurrent(rt_window, NULL);
    mt_cur = 0;
    mt_exec_buf = -1;
    mt_busy = 0;
    mt_stop = 0;
    mt_ready = 0;
    mt_cmds[0].used = 0;
    mt_cmds[1].used = 0;
    if (pthread_create(&mt_thread, NULL, render_thread_main, NULL) != 0) {
        SDL_GL_MakeCurrent(rt_window, gl_ctx);
        dev = gdev;
        rt_log("d3d8: pthread_create failed, staying single-threaded");
        return;
    }
    pthread_mutex_lock(&mt_mx);
    while (!mt_ready) pthread_cond_wait(&mt_cond_done, &mt_mx);
    pthread_mutex_unlock(&mt_mx);
    mt_active = 1;
    if (!getenv("SH2_PIN_MAIN")) pin_self_core(0);
    rt_log("d3d8: GLES render thread started (double-buffered SPSC command stream)");
}

static void d3d8_mt_stop(void) {
    if (!mt_active) return;
    d3d8_mt_sync();
    pthread_mutex_lock(&mt_mx);
    mt_stop = 1;
    pthread_cond_signal(&mt_cond_go);
    pthread_mutex_unlock(&mt_mx);
    pthread_join(mt_thread, NULL);
    SDL_GL_MakeCurrent(rt_window, gl_ctx);
    *gdev = r_dev;
    dev = gdev;
    mt_active = 0;
}

void sh2_shutdown(void) {
    static int done;
    if (done) return;
    done = 1;
    rt_log("shutdown: SDL teardown");
    d3d8_mt_stop();
#ifdef SH2_PGO_GEN
    {
        extern void __llvm_profile_set_filename(const char *);
        extern int __llvm_profile_write_file(void);
        __llvm_profile_set_filename("../sh2.profraw");
        int pgo_rc = __llvm_profile_write_file();
        rt_log("pgo: wrote ../sh2.profraw (rc=%d)", pgo_rc);
    }
#endif
    res_etc2_cache_flush();
    shader_progcache_flush();
    cri_adx_shutdown();
    SDL_Quit();
    fflush(stderr);
}
