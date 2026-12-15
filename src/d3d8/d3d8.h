/* Direct3D 8 on OpenGL 4.5: shared state between the device, resources and shaders. */
#pragma once
#include "../runtime/rt.h"
#include "gl.h"
#if defined(__aarch64__) || defined(_M_ARM64)
#include <arm_neon.h>
#endif

/* D3DFORMAT */
enum {
    FMT_R8G8B8 = 20, FMT_A8R8G8B8 = 21, FMT_X8R8G8B8 = 22, FMT_R5G6B5 = 23, FMT_X1R5G5B5 = 24,
    FMT_A1R5G5B5 = 25, FMT_A4R4G4B4 = 26, FMT_A8 = 28, FMT_X4R4G4B4 = 30, FMT_P8 = 41, FMT_L8 = 50,
    FMT_A8L8 = 51, FMT_A4L4 = 52, FMT_V8U8 = 60, FMT_D16_LOCKABLE = 70, FMT_D32 = 71, FMT_D15S1 = 73,
    FMT_D24S8 = 75, FMT_D24X8 = 77, FMT_D24X4S4 = 79, FMT_D16 = 80, FMT_VERTEXDATA = 100, FMT_INDEX16 = 101,
    FMT_INDEX32 = 102,
    FMT_DXT1 = 0x31545844, FMT_DXT2 = 0x32545844, FMT_DXT3 = 0x33545844, FMT_DXT4 = 0x34545844,
    FMT_DXT5 = 0x35545844,
};
#define D3DERR_INVALIDCALL 0x8876086Cu
#define D3DERR_NOTAVAILABLE 0x8876086Au
#define E_NOINTERFACE 0x80004002u

void gl_context_open(void);
void launcher_run(void);  /* launcher.c */

enum { RES_TEXTURE = 1, RES_CUBE, RES_SURFACE, RES_VB, RES_IB };

typedef struct Res {
    int kind;
    uint32_t obj, refs;
    uint32_t fmt, usage, pool, w, h, levels;
    GLuint tex;                  /* textures; surfaces that are render or depth targets own one too */
    uint32_t tw, th;             /* the GL texture's level 0 size: w, h unless the surface is render-scaled */
    float tex_scale;             /* rt_scale the GL texture was made for (render-scaled targets only) */
    uint32_t surf[6][14];        /* textures: surface objects per face and level */
    struct Res *parent;          /* surfaces: the texture they belong to, or NULL */
    int level, face;
    uint32_t mem, size, pitch;   /* surfaces and buffers: guest copy the game locks */
    int dirty;
    GLuint buf;                  /* vertex and index buffers */
    /* VB/IB partial-upload state (buffers only, patch 0015): locks accumulate a byte
     * range [lk_off, lk_end) since the last Unlock (lk_valid/lk_discard describe the
     * batch); Unlock turns it into the pending upload range [up_off, up_off+up_len)
     * (up_full forces a whole-buffer glBufferData); gl_valid means the GL storage is
     * allocated with b->size, so a SubData upload is legal. All zero at creation. */
    uint32_t lk_off, lk_end; int lk_valid, lk_discard, lk_ro, lk_to_end, lk_nooverwrite;
    uint32_t up_off, up_len, up_drawn_end; int up_full, up_to_end, up_nooverwrite, gl_valid;
    int is_depth, is_rt;
    uint64_t gl_hash, etc2_hash;
    int gl_hash_valid;
    /* ETC2 transcode cache (surfaces): transcoded DXT level bytes, valid until the
     * surface is locked or copied into again (then re-encoded from guest memory) or
     * re-encoded too often (dynamic texture -> permanent RGBA8 fallback). glfmt is
     * the internal format the GL storage currently holds: 0 = RGBA8, 4 = ETC2 RGB,
     * 5 = ETC2 RGBA. Only meaningful under SH2_GLES; always 0 on the desktop path. */
    uint8_t *etc2;
    uint32_t etc2_size;
    int etc2_rgba, etc2_bad, etc2_encodes, glfmt;
    uint8_t gl_queued;
    uint8_t *r_shadow;
    uint32_t r_shadow_size;
} Res;

extern Res *g_d3d_res_table[1 << 16];
Res *res_of(uint32_t obj);
Res *res_of_slow(uint32_t obj);       /* NULL for a NULL object */

static inline Res *res_of_fast(uint32_t obj) {
    if (__builtin_expect(!obj, 0)) return NULL;
    uint32_t slot = MEM32(obj + 4);
    if (__builtin_expect(slot < (1u << 16), 1)) {
        Res *r = g_d3d_res_table[slot];
        if (__builtin_expect(r && r->obj == obj, 1)) return r;
    }
    return res_of_slow(obj);
}
#define res_of(obj) res_of_fast(obj)
void res_addref(uint32_t obj);
void res_release(uint32_t obj);

/* ---- render scale ----
 * Render and depth targets that fit within the backbuffer share its scale so they can share depth.
 * Present scales the result to the screen. The game still sees logical sizes. Viewports, scissors,
 * clear and copy rectangles are scaled on the way to GL. Transfers across guest memory (locks,
 * GetFrontBuffer, CopyRects to an image surface) go through a texture at the logical size. */
extern float rt_scale;           /* 1: no scaling */
int res_scaled(const Res *t);    /* a texture or standalone surface drawn at rt_scale */
/* x and y factors from game pixels to the GL texels of surface s (1, 1 unless scaled). Creates the GL texture. */
void res_scale_factors(Res *s, float *sx, float *sy);
static inline int scaled_px(float v, float f) { return (int)(v * f + (v < 0 ? -0.5f : 0.5f)); }

/* Texture stage, render state and transform indices used by the shaders. */
#define RS_COUNT 256
#define TSS_COUNT 32
#define MAX_STAGES 8

typedef struct Light { uint32_t type; float diffuse[4], specular[4], ambient[4], pos[3], dir[3];
                       float range, falloff, att0, att1, att2, theta, phi, cos_half_theta, cos_half_phi; } Light;

typedef struct Dev {
    uint32_t obj;
    uint32_t rs[RS_COUNT];
    uint32_t tss[MAX_STAGES][TSS_COUNT];
    float world[4][16], view[16], proj[16], texm[MAX_STAGES][16];
    float vp_x, vp_y, vp_w, vp_h, vp_minz, vp_maxz;
    float material[17];          /* diffuse, ambient, specular, emissive (rgba each), power */
    Light light[8];
    int light_on[8];
    uint32_t tex[MAX_STAGES];    /* bound texture objects */
    uint32_t stream[16], stride[16];
    uint16_t stream_mask;
    uint8_t tex_dirty_mask;
    uint32_t vsc_dirty_lo, vsc_dirty_hi;
    uint32_t ib, base_vertex;
    uint32_t vs, ps;             /* FVF code or shader handle; pixel shader handle or 0 */
    float vsc[96][4], psc[8][4];
    uint32_t rt, ds;             /* bound surfaces */
    uint32_t backbuffer, autodepth;
    uint32_t bb_w, bb_h;
    GLuint fbo, vao, stream_buf, index_buf;
    uint32_t palette[256][256];
    uint32_t cur_palette;
    /* Generations: bumped when the state they cover changes, so a program's uniforms are only re-sent
     * when they are stale (d3d8_shader.c). */
    uint32_t vsc_gen, psc_gen, xform_gen, view_gen, proj_gen, texm_gen, mat_gen;
    uint32_t rs_gen, shader_key_gen, tss_gen, vp_gen;
} Dev;

extern Dev *dev;
extern uint32_t g_tex_dirty_gen;
extern uint32_t g_tex_content_gen;
extern uint32_t g_tex_mt_gen;
extern uint32_t g_buf_mod_gen;
extern int sh2_stats_on;
extern uint64_t sh2_c0_lock_ticks;
extern uint32_t sh2_c0_lock_count;

static inline uint64_t sh2_fast_ticks(void) {
#if defined(__aarch64__) || defined(_M_ARM64)
    uint64_t v;
    __asm__ volatile("mrs %0, cntvct_el0" : "=r"(v));
    return v;
#else
    return 0;
#endif
}
static inline uint64_t sh2_fast_freq(void) {
#if defined(__aarch64__) || defined(_M_ARM64)
    uint64_t f;
    __asm__ volatile("mrs %0, cntfrq_el0" : "=r"(f));
    return f ? f : 1;
#else
    return 1;
#endif
}

/* ---- cached GL state (d3d8.c) ----
 * Every GL call a draw needs goes through these, which skip the ones that change nothing: on the
 * Switch's mesa each call costs real CPU time, and a draw used to make over a hundred of them. */
void gls_enable(GLenum cap, int on);
void gls_bind_texture(int unit, GLenum target, GLuint tex);   /* leaves unit active */
void gls_bind_buffer(GLenum target, GLuint buf);
void gls_bind_framebuffer(GLenum target, GLuint fbo);
void gls_color_mask(int r, int g, int b, int a);
void gls_depth_mask(int on);
void gls_stencil_mask(uint32_t m);
void gls_scissor(int x, int y, int w, int h);
void gls_use_program(GLuint id);
void gls_texture_deleted(GLuint tex);   /* GL unbinds a deleted name everywhere; so does the cache */
void gls_buffer_deleted(GLuint buf);

/* d3d8_res.c */
uint32_t res_texture(uint32_t w, uint32_t h, uint32_t levels, uint32_t usage, uint32_t fmt, uint32_t pool, int cube);
uint32_t res_surface(uint32_t w, uint32_t h, uint32_t fmt, int is_rt, int is_depth);
uint32_t res_buffer(int kind, uint32_t size, uint32_t usage, uint32_t fmt_or_fvf, uint32_t pool);
void res_upload_dirty(Res *t);   /* pushes locked texture levels to GL before a draw samples them */
void res_bind_targets(void);     /* attaches dev->rt / dev->ds to the FBO (only when they changed) */
void res_targets_forget(void);   /* after dev->fbo's attachments were changed behind res_bind_targets's back */
/* CopyRects: surface rectangles to another surface (guest copies, then GL). */
uint32_t res_copy_rects(uint32_t src, uint32_t rects, uint32_t n, uint32_t dst, uint32_t points);
GLuint res_swap_front(void);    /* zero-copy backbuffer/front ping-pong for Present & GetFrontBuffer */
uint32_t res_read_front(uint32_t dst);
void res_init_vtables(void);
void res_etc2_cache_flush(void);
void res_free_gl(Res *r);
void res_ensure_gl(Res *t);
void res_upload_level_data(Res *t, Res *s, const void *data);
int res_is_block_fmt(uint32_t fmt);

/* Fase 4B: GLES render thread */
int d3d8_mt_active(void);
void d3d8_mt_queue_free_res(Res *r);
void d3d8_mt_sync(void);
void d3d8_mt_note_sync(int reason);
void d3d8_mt_run(void (*fn)(void *), void *arg);
void d3d8_mt_copy_rects_rt(Res *src, Res *dst, uint32_t n, uint32_t rects, uint32_t points);
void res_copy_rects_rt_gl(Res *src, Res *dst, uint32_t n, const int32_t *rects, const int32_t *points);

/* upload diagnostic (d3d8.c owns the counters; render thread only) */
void sh2_up_tex(uint64_t bytes);
void sh2_up_vb(uint64_t bytes);
void sh2_up_draw(void);
int d3d8_soft_shadow_resolve(void);

/* d3d8_shader.c */
void shader_bind_for_draw(int pretransformed, uint32_t fvf, uint32_t present_mask);
void shader_restore_sampler0(void);
uint32_t shader_create_vs(uint32_t decl, uint32_t func);
uint32_t shader_create_ps(uint32_t func);
void shader_delete_vs(uint32_t h);
void shader_delete_ps(uint32_t h);
void shader_progcache_flush(void);
/* Vertex shader declarations: per input register, which stream, offset and D3DVSDT type. -1 stream if absent. */
typedef struct VsInput { int stream, offset, type; } VsInput;
const VsInput *shader_vs_inputs(uint32_t h);
void shader_apply_vs_consts(Dev *d, uint32_t vs);

/* D3D row-major 4x4 matrix multiply (`r = a * b`; safe when `r` aliases `a` or `b`). */
static inline void d3d8_mat4_mul(float *r, const float *a, const float *b) {
    float t[16];
#if defined(__aarch64__) || defined(_M_ARM64)
    float32x4_t b0 = vld1q_f32(b), b1 = vld1q_f32(b + 4), b2 = vld1q_f32(b + 8), b3 = vld1q_f32(b + 12);
    for (int i = 0; i < 4; i++) {
        float32x4_t row = vld1q_f32(a + i * 4);
        float32x4_t acc = vmulq_laneq_f32(b0, row, 0);
        acc = vfmaq_laneq_f32(acc, b1, row, 1);
        acc = vfmaq_laneq_f32(acc, b2, row, 2);
        acc = vfmaq_laneq_f32(acc, b3, row, 3);
        vst1q_f32(t + i * 4, acc);
    }
#else
    for (int i = 0; i < 4; i++)
        for (int j = 0; j < 4; j++)
            t[i * 4 + j] = a[i * 4] * b[j] + a[i * 4 + 1] * b[4 + j] + a[i * 4 + 2] * b[8 + j] + a[i * 4 + 3] * b[12 + j];
#endif
    memcpy(r, t, 64);
}

/* Clean process exit (patch 0019): SDL teardown so the KMSDRM display is
 * restored for EmulationStation. Idempotent; called on every exit path
 * (guest ExitProcess, launcher SDL_QUIT, Select+Start hotkey). */
void sh2_shutdown(void);
