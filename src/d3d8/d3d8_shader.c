/* GLSL for every draw: the fixed-function pipeline generated from device state, or vs_1_1 / ps_1_x
 * bytecode translated once. Programs are cached by the state that shaped them. */
#include "d3d8.h"
#include <stdarg.h>
#include <math.h>
#include <SDL2/SDL.h>
#ifdef SH2_GLES
#include <sys/stat.h> /* mkdir for the shader dump */
#endif

/* ---- string builder ---- */
typedef struct { char *s; size_t n, cap; } Str;
static void sp(Str *b, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
static void sp(Str *b, const char *fmt, ...) {
    va_list ap;
    for (;;) {
        va_start(ap, fmt);
        int k = vsnprintf(b->s + b->n, b->cap - b->n, fmt, ap);
        va_end(ap);
        if (b->n + k < b->cap) { b->n += k; return; }
        b->cap = (b->cap + k) * 2;
        b->s = realloc(b->s, b->cap);
    }
}

/* ---- shader objects created by the game ---- */
typedef struct { int used; char *glsl; VsInput in[16]; float consts[96][4]; uint8_t const_set[96]; uint8_t const_idx[96]; int n_consts, max_const; int has_func; uint32_t hash; } VShader;
typedef struct { int used; char *glsl; uint32_t hash; uint8_t tex_mask, tex_vec4_mask, need_d1, max_pc; } PShader;
static uint32_t glsl_hash(const char *s) {
    uint32_t h = 2166136261u;
    for (; s && *s; s++) h = (h ^ (uint8_t)*s) * 16777619u;
    return h ? h : 1;
}
static void progcache_shader_created(void);
static VShader vshaders[1024];
static PShader pshaders[256];
#define VS_BASE 0xF0000001u  /* handles above every FVF code */

static VShader *vs_of(uint32_t h) { return h >= VS_BASE && h - VS_BASE < 1024 && vshaders[h - VS_BASE].used ? &vshaders[h - VS_BASE] : NULL; }
static PShader *ps_of(uint32_t h) { return h && h < 256 && pshaders[h].used ? &pshaders[h] : NULL; }

const VsInput *shader_vs_inputs(uint32_t h) {
    VShader *v = vs_of(h);
    if (!v) rt_fatal("draw with unknown vertex shader %08X", h);
    return v->in;
}

void shader_apply_vs_consts(Dev *d, uint32_t vs) {
    VShader *v = vs >= VS_BASE ? vs_of(vs) : NULL;
    if (!v || v->n_consts <= 0) return;
    for (int j = 0; j < v->n_consts; j++) {
        int i = v->const_idx[j];
        memcpy(d->vsc[i], v->consts[i], 16);
    }
}

/* ---- bytecode common ---- */
static const int8_t n_params[90] = {
    [0] = 0, [1] = 2, [2] = 3, [3] = 3, [4] = 4, [5] = 3, [6] = 2, [7] = 2, [8] = 3, [9] = 3, [10] = 3, [11] = 3,
    [12] = 3, [13] = 3, [14] = 2, [15] = 2, [16] = 2, [17] = 3, [18] = 4, [19] = 2, [20] = 3, [21] = 3, [22] = 3,
    [23] = 3, [24] = 3, [64] = 1, [65] = 1, [66] = 1, [67] = 2, [68] = 2, [69] = 2, [70] = 2, [71] = 2, [72] = 2,
    [73] = 2, [74] = 2, [75] = 2, [76] = 3, [77] = 2, [78] = 2, [79] = 2, [80] = 4, [81] = 5, [82] = 2, [83] = 2,
    [84] = 2, [85] = 2, [86] = 2, [87] = 1, [88] = 4, [89] = 3,
};

static const char *mask_str(uint32_t tok) {
    static char m[5];
    uint32_t w = (tok >> 16) & 0xF;
    int i = 0;
    if (w == 0xF || !w) return "";
    m[i++] = '.';
    for (int c = 0; c < 4; c++) if (w & (1 << c)) m[i++] = "xyzw"[c];
    m[i] = 0;
    return m;
}
static int mask_count(uint32_t tok) { uint32_t w = (tok >> 16) & 0xF; return w ? __builtin_popcount(w) : 4; }

static int g_vs_max_const;

/* Register name for a parameter token. vs: the vertex shader namespace; ps: the pixel one. */
static void reg_name(char *out, uint32_t tok, int vs, int rel) {
    uint32_t type = (tok >> 28) & 7, n = tok & 0x7FF;
    switch (type) {
    case 0: sprintf(out, "r%u", n); break;
#ifdef SH2_GLES
    case 1: /* D3DCOLOR vertex inputs (v5 = diffuse, v6 = specular) are uploaded as plain RGBA
             * bytes; swap the channels back here. Assumes D3DCOLOR/UBYTE4 byte order. */
        if (vs && (n == 5 || n == 6)) sprintf(out, "v%u.bgra", n);
        else sprintf(out, vs ? "v%u" : "vC%u", n);
        break;
#else
    case 1: sprintf(out, vs ? "v%u" : "vC%u", n); break;
#endif
    case 2:
        if (vs) {
            if (rel) { g_vs_max_const = 96; sprintf(out, "c[a0 + %u]", n); }
            else {
                int end = (int)n + 1;
                if (end > 96) end = 96;
                if (end > g_vs_max_const) g_vs_max_const = end;
                sprintf(out, "c[%u]", n);
            }
        } else {
            sprintf(out, "c%u", n);
        }
        break;
    case 3: sprintf(out, vs ? "a0f" : "t%u", n); break;
    case 4: sprintf(out, n == 0 ? "oPos" : n == 1 ? "oFog" : "oPts"); break;
    case 5: sprintf(out, "oD%u", n); break;
    case 6: sprintf(out, "oT%u", n); break;
    default: sprintf(out, "r0"); break;
    }
}

/* A source operand as a vec4 GLSL expression, with swizzle and modifier applied. */
static void src_expr(char *out, uint32_t tok, int vs) {
    char r[32], sw[8] = "";
    reg_name(r, tok, vs, (tok >> 13) & 1);
    uint32_t s = (tok >> 16) & 0xFF;
    if (s != 0xE4) {
        sw[0] = '.';
        for (int i = 0; i < 4; i++) sw[1 + i] = "xyzw"[(s >> (2 * i)) & 3];
        sw[5] = 0;
    }
    char v[64];
    snprintf(v, sizeof v, "%s%s", r, sw);
    switch ((tok >> 24) & 0xF) {
    case 1: sprintf(out, "(-%s)", v); break;
    case 2: sprintf(out, "(%s - 0.5)", v); break;
    case 3: sprintf(out, "(0.5 - %s)", v); break;
    case 4: sprintf(out, "(2.0 * %s - 1.0)", v); break;
    case 5: sprintf(out, "(1.0 - 2.0 * %s)", v); break;
    case 6: sprintf(out, "(1.0 - %s)", v); break;
    case 7: sprintf(out, "(2.0 * %s)", v); break;
    case 8: sprintf(out, "(-2.0 * %s)", v); break;
    default: sprintf(out, "%s", v); break;
    }
}

/* Writes dst = expr (a vec4 expression) honoring the write mask, saturate and the ps shift. */
static void emit_dst(Str *b, uint32_t tok, int vs, const char *expr) {
    char d[32], e[512];
    reg_name(d, tok, vs, 0);
    int shift = (tok >> 24) & 0xF;
    static const char *scale[16] = {"", " * 2.0", " * 4.0", " * 8.0", "", "", "", "", "", "", "", "", "", " * 0.125", " * 0.25", " * 0.5"};
    snprintf(e, sizeof e, "(%s)%s", expr, vs ? "" : scale[shift]);
    if ((tok >> 20) & 1) { char t[600]; snprintf(t, sizeof t, "clamp(%s, 0.0, 1.0)", e); strcpy(e, t); }
    const char *m = mask_str(tok);
    if (!strcmp(d, "oFog") || !strcmp(d, "oPts")) sp(b, "  %s = vec4(%s).x;\n", d, e);
    else if (!strcmp(d, "a0f")) sp(b, "  a0 = int(floor((%s).x));\n", e);
    else sp(b, "  %s%s = vec4(%s)%s;\n", d, m, e, m);
}

/* Instructions shared by both shader types. Returns 0 when the opcode is not one of them. */
static int emit_alu(Str *b, uint32_t op, const uint32_t *p, int vs) {
    char s0[96], s1[96], s2[96], e[512];
    int np = n_params[op];
    if (np > 1) src_expr(s0, p[1], vs);
    if (np > 2) src_expr(s1, p[2], vs);
    if (np > 3) src_expr(s2, p[3], vs);
    switch (op) {
    case 1: snprintf(e, sizeof e, "%s", s0); break;
    case 2: snprintf(e, sizeof e, "%s + %s", s0, s1); break;
    case 3: snprintf(e, sizeof e, "%s - %s", s0, s1); break;
    case 4: snprintf(e, sizeof e, "%s * %s + %s", s0, s1, s2); break;
    case 5: snprintf(e, sizeof e, "%s * %s", s0, s1); break;
    case 6: snprintf(e, sizeof e, "vec4(rcp_(%s.w))", s0); break;
    case 7: snprintf(e, sizeof e, "vec4(rsq_(%s.w))", s0); break;
    case 8: snprintf(e, sizeof e, "vec4(dot(%s.xyz, %s.xyz))", s0, s1); break;
    case 9: snprintf(e, sizeof e, "vec4(dot(%s, %s))", s0, s1); break;
    case 10: snprintf(e, sizeof e, "min(%s, %s)", s0, s1); break;
    case 11: snprintf(e, sizeof e, "max(%s, %s)", s0, s1); break;
    case 12: snprintf(e, sizeof e, "vec4(lessThan(%s, %s))", s0, s1); break;
    case 13: snprintf(e, sizeof e, "vec4(greaterThanEqual(%s, %s))", s0, s1); break;
    case 14: snprintf(e, sizeof e, "vec4(exp2(%s.w))", s0); break;
    case 15: snprintf(e, sizeof e, "vec4(log_(%s.w))", s0); break;
    case 16: snprintf(e, sizeof e, "lit_(%s)", s0); break;
    case 17: snprintf(e, sizeof e, "vec4(1.0, %s.y * %s.y, %s.z, %s.w)", s0, s1, s0, s1); break;
    case 18: snprintf(e, sizeof e, "mix(%s, %s, %s)", s2, s1, s0); break;
    case 19: snprintf(e, sizeof e, "fract(%s)", s0); break;
    case 78: snprintf(e, sizeof e, "expp_(%s.w)", s0); break;
    case 79: snprintf(e, sizeof e, "vec4(log_(%s.w))", s0); break;
    case 20: case 21: case 22: case 23: case 24: {  /* m4x4, m4x3, m3x4, m3x3, m3x2: dp against consecutive rows */
        static const int rows[] = {4, 3, 4, 3, 2}, dims[] = {4, 4, 3, 3, 3};
        int nr = rows[op - 20], dim = dims[op - 20];
        char base[96];
        reg_name(base, p[2], vs, (p[2] >> 13) & 1);
        if (vs && ((p[2] >> 28) & 7) == 2 && !((p[2] >> 13) & 1)) {
            int end = (int)(p[2] & 0x7FF) + nr;
            if (end > 96) end = 96;
            if (end > g_vs_max_const) g_vs_max_const = end;
        }
        int n = 0;
        n += snprintf(e + n, sizeof e - n, "vec4(");
        for (int i = 0; i < 4; i++) {
            if (i < nr) {
                char row[64];
                if (strchr(base, '[')) { /* c[k] or c[a0 + k] */
                    char pre[64]; int k; const char *br = strchr(base, '[');
                    snprintf(pre, br - base + 1, "%s", base);
                    if (strstr(base, "a0")) { sscanf(strstr(base, "+") + 1, "%d", &k); snprintf(row, sizeof row, "%s[a0 + %d]", pre, k + i); }
                    else { sscanf(br + 1, "%d", &k); snprintf(row, sizeof row, "%s[%d]", pre, k + i); }
                } else snprintf(row, sizeof row, "r%d", (int)(p[2] & 0x7FF) + i);
                n += snprintf(e + n, sizeof e - n, dim == 4 ? "dot(%s, %s)" : "dot(%s.xyz, %s.xyz)", s0, row);
            } else n += snprintf(e + n, sizeof e - n, "0.0");
            n += snprintf(e + n, sizeof e - n, i < 3 ? ", " : ")");
        }
        break;
    }
    case 80: snprintf(e, sizeof e, "mix(%s, %s, step(%s.w, 0.5))", s1, s2, s0); break;   /* cnd: r0.a > 0.5 ? s1 : s2 */
    case 88: snprintf(e, sizeof e, "mix(%s, %s, lessThan(%s, vec4(0.0)))", s1, s2, s0); break;  /* cmp: s0 >= 0 ? s1 : s2 */
    default: return 0;
    }
    emit_dst(b, p[0], vs, e);
    return 1;
}

static const char *glsl_helpers =
    "float rcp_(float x) { return x == 0.0 ? 3.0e38 : 1.0 / x; }\n"
    "float rsq_(float x) { return inversesqrt(max(abs(x), 1e-30)); }\n"
    "float log_(float x) { return log2(max(abs(x), 1e-30)); }\n"
    "vec4 lit_(vec4 s) { float d = max(s.x, 0.0);\n"
    "  float sp = (s.x > 0.0 && s.y > 0.0) ? pow(s.y, clamp(s.w, -127.9961, 127.9961)) : 0.0;\n"
    "  return vec4(1.0, d, sp, 1.0); }\n"
    "vec4 expp_(float x) { float f = floor(x); return vec4(exp2(f), x - f, exp2(x), 1.0); }\n";

/* ---- vertex shaders ---- */

static void parse_decl(VShader *v, uint32_t decl) {
    for (int i = 0; i < 16; i++) v->in[i].stream = -1;
    int stream = 0, off = 0;
    static const int tsize[8] = {4, 8, 12, 16, 4, 4, 4, 8};
    for (uint32_t p = decl;; p += 4) {
        uint32_t t = MEM32(p), kind = t >> 29;
        if (t == 0xFFFFFFFFu) break;
        if (kind == 1) { stream = t & 0xF; off = 0; }
        else if (kind == 2) {
            if (t & (1 << 28)) off += 4 * ((t >> 16) & 0xF);   /* SKIP */
            else {
                uint32_t type = (t >> 16) & 0xF, reg = t & 0x1F;
                if (reg < 16) v->in[reg] = (VsInput){stream, off, (int)type};
                off += tsize[type & 7];
            }
        } else if (kind == 4) {
            uint32_t n = (t >> 25) & 0xF, addr = t & 0x7F;
            for (uint32_t i = 0; i < n * 4 && addr + i / 4 < 96; i++) {
                uint32_t idx = addr + i / 4;
                v->consts[idx][i % 4] = MEMF(p + 4 + 4 * i);
                if (!v->const_set[idx]) {
                    v->const_set[idx] = 1;
                    v->const_idx[v->n_consts++] = (uint8_t)idx;
                }
                if ((int)idx + 1 > v->max_const) v->max_const = (int)idx + 1;
            }
            p += 16 * n;
        }
    }
}

static char *translate_vs(VShader *v, uint32_t func) {
    g_vs_max_const = v->max_const;
    Str b = {0};
    sp(&b, "layout(std140) uniform VscBlock { vec4 c[96]; };\nint a0 = 0;\n");
    for (int i = 0; i < 16; i++) sp(&b, "layout(location = %d) in vec4 v%d;\n", i, i);
    sp(&b, "%s", glsl_helpers);
    sp(&b, "void vs_main(out vec4 oPos, out vec4 oD0, out vec4 oD1, out vec4 oT0, out vec4 oT1, out vec4 oT2,"
           " out vec4 oT3, out vec4 oT4, out vec4 oT5, out vec4 oT6, out vec4 oT7, out float oFog, out float oPts) {\n");
    sp(&b, "  vec4 r0 = vec4(0.0), r1 = r0, r2 = r0, r3 = r0, r4 = r0, r5 = r0, r6 = r0, r7 = r0, r8 = r0, r9 = r0, r10 = r0, r11 = r0;\n");
    sp(&b, "  oPos = vec4(0.0); oD0 = vec4(1.0); oD1 = vec4(0.0); oFog = 1.0; oPts = 1.0;\n");
    sp(&b, "  oT0 = oT1 = oT2 = oT3 = oT4 = oT5 = oT6 = oT7 = vec4(0.0, 0.0, 0.0, 1.0);\n");
    for (uint32_t p = func + 4;; ) {
        uint32_t t = MEM32(p), op = t & 0xFFFF;
        if (t == 0x0000FFFFu) break;
        if (op == 0xFFFE) { p += 4 + 4 * ((t >> 16) & 0x7FFF); continue; }  /* comment */
        if (op >= 90 || (op && !n_params[op])) rt_fatal("vs: unknown opcode %u", op);
        uint32_t prm[8];
        for (int i = 0; i < n_params[op]; i++) prm[i] = MEM32(p + 4 + 4 * i);
        if (op && !emit_alu(&b, op, prm, 1)) rt_fatal("vs: unsupported opcode %u", op);
        p += 4 + 4 * n_params[op];
    }
    sp(&b, "}\n");
    v->max_const = g_vs_max_const > 0 ? g_vs_max_const : 1;
    return b.s;
}

uint32_t shader_create_vs(uint32_t decl, uint32_t func) {
    for (int i = 0; i < 1024; i++)
        if (!vshaders[i].used) {
            VShader *v = &vshaders[i];
            memset(v, 0, sizeof *v);
            v->used = 1;
            parse_decl(v, decl);
            v->has_func = func != 0;
            if (func) v->glsl = translate_vs(v, func);
            v->hash = func ? glsl_hash(v->glsl) : 0;
            progcache_shader_created();
            return VS_BASE + i;
        }
    rt_fatal("too many vertex shaders");
}

void shader_delete_vs(uint32_t h) {
    VShader *v = vs_of(h);
    if (v) { free(v->glsl); v->used = 0; }
}

/* ---- pixel shaders ---- */

static char *translate_ps(PShader *ps, uint32_t func) {
    Str b = {0};
    uint32_t version = MEM32(func) & 0xFFFF;
    uint8_t def_mask = 0;
    sp(&b, "%s", glsl_helpers);
    sp(&b, "vec4 ps_main(vec4 vC0, vec4 vC1) {\n");
    sp(&b, "  vec4 r0 = vec4(0.0), r1 = r0, t0 = r0, t1 = r0, t2 = r0, t3 = r0;\n");
    sp(&b, "  vec4 c0 = pc[0], c1 = pc[1], c2 = pc[2], c3 = pc[3], c4 = pc[4], c5 = pc[5], c6 = pc[6], c7 = pc[7];\n");
    for (uint32_t p = func + 4;; ) {
        uint32_t t = MEM32(p), op = t & 0xFFFF;
        if (t == 0x0000FFFFu) break;
        if (op == 0xFFFE) { p += 4 + 4 * ((t >> 16) & 0x7FFF); continue; }
        if (op == 0xFFFD) { p += 4; continue; }  /* phase */
        if (op >= 90 || (op && !n_params[op])) rt_fatal("ps: unknown opcode %u", op);
        uint32_t prm[8];
        for (int i = 0; i < n_params[op]; i++) prm[i] = MEM32(p + 4 + 4 * i);
        uint32_t n = prm[0] & 0x7FF;
        switch (op) {
        case 0: break;
        case 81:  /* def c#, x, y, z, w */
            if (n < 8) def_mask |= (uint8_t)(1u << n);
            sp(&b, "  c%u = vec4(%.9g, %.9g, %.9g, %.9g);\n", n,
               *(float *)&prm[1], *(float *)&prm[2], *(float *)&prm[3], *(float *)&prm[4]);
            break;
        case 66:  /* tex */
            if (n < 4) ps->tex_mask |= (uint8_t)(1u << n);
            sp(&b, "  t%u = tex%u(vT%u);\n", n, n, n);
            break;
        case 64:  /* texcoord */
            if (n < 4) { ps->tex_mask |= (uint8_t)(1u << n); ps->tex_vec4_mask |= (uint8_t)(1u << n); }
            sp(&b, "  t%u = vec4(clamp(vT%u.xyz, 0.0, 1.0), 1.0);\n", n, n);
            break;
        case 65:  /* texkill */
            if (n < 4) { ps->tex_mask |= (uint8_t)(1u << n); ps->tex_vec4_mask |= (uint8_t)(1u << n); }
            sp(&b, "  if (any(lessThan(vT%u.xyz, vec3(0.0)))) discard;\n", n);
            break;
        default:
            for (int i = 1; i < n_params[op]; i++) {
                uint32_t type = (prm[i] >> 28) & 7u, reg = prm[i] & 0x7FFu;
                if (type == 1 && reg == 1) ps->need_d1 = 1;
                else if (type == 2 && reg < 8 && !(def_mask & (1u << reg)) && (int)reg + 1 > ps->max_pc)
                    ps->max_pc = (uint8_t)(reg + 1);
            }
            if (!emit_alu(&b, op, prm, 0)) rt_fatal("ps %X: unsupported opcode %u", version, op);
        }
        p += 4 + 4 * n_params[op];
    }
    sp(&b, "  return r0;\n}\n");
    return b.s;
}

uint32_t shader_create_ps(uint32_t func) {
    for (int i = 1; i < 256; i++)
        if (!pshaders[i].used) {
            memset(&pshaders[i], 0, sizeof pshaders[i]);
            pshaders[i].used = 1;
            pshaders[i].glsl = translate_ps(&pshaders[i], func);
            pshaders[i].hash = glsl_hash(pshaders[i].glsl);
            progcache_shader_created();
            return i;
        }
    rt_fatal("too many pixel shaders");
}

void shader_delete_ps(uint32_t h) {
    PShader *p = ps_of(h);
    if (p) { free(p->glsl); p->used = 0; }
}

/* ---- program keys ---- */

typedef struct {
    uint32_t vs, ps;          /* shader handles (vs: 0 or FFP with declaration -> ffp) */
    uint8_t ffp_vs, rhw, normal, diffuse, specular, lighting, normalize, localviewer, colorvertex;
    uint8_t diffsrc, ambsrc, specsrc, emissrc, vblend;
    uint8_t light[8];
    uint8_t tci[8], tcgen[8], ttff[8], tcsize[8];
    uint8_t colorop[8], ca[8][3], alphaop[8], aa[8][3], result[8], textype[8];
    uint8_t alphatest, alphafunc, fogmode, fogtable, specenable, fogenable, depth_clamp;
} Key;

typedef struct Prog {
    Key key;
    GLuint id;
    GLint c, pc, wvp, wv, normalm, proj, texm, mat, amb, lt, ltcol, ltpos, ltdir, ltatt, ltspot, world;
    GLint vp, halfpix, tfactor, fogcolor, fogparams, alpharef, viewproj, bumpenv, power, ltspec, ltamb;
    GLint c_loc[96];
    int c_contiguous;
    /* What its uniforms hold, so a draw only re-sends what changed (GL keeps them per program). */
    uint32_t vsc_gen, psc_gen, xform_gen, texm_gen, mat_gen, mat_xform_gen;
    float last_vp[4];
    uint32_t last_tfactor, last_fogcolor, last_fog[3], last_alpharef;
    int c_count;
    int fresh;
    uint8_t need_wv, need_nm, need_vpm, has_vsc_ubo, has_ffp_xform_ubo, has_ffp_light_ubo, texm_count, pc_count;
    struct Prog *next;
} Prog;
static Prog *progs[4096];

static uint32_t key_hash(const Key *k) {
    const uint8_t *b = (const uint8_t *)k;
    size_t n = sizeof *k, i = 0;
    uint64_t h = 14695981039346656037ULL;
    for (; i + 8 <= n; i += 8) {
        uint64_t v;
        memcpy(&v, b + i, 8);
        h = (h ^ v) * 1099511628211ULL;
    }
    for (; i < n; i++) h = (h ^ b[i]) * 1099511628211ULL;
    h ^= h >> 33;
    return (uint32_t)h;
}

/* ---- fixed-function vertex stage ---- */

static void ffp_vs(Str *b, const Key *k) {
    sp(b, "layout(location = 0) in vec4 aPos;\nlayout(location = 1) in vec4 aBlend;\nlayout(location = 3) in vec3 aNormal;\n"
          "layout(location = 5) in vec4 aDiffuse;\nlayout(location = 6) in vec4 aSpecular;\n");
    for (int t = 0; t < 8; t++) sp(b, "layout(location = %d) in vec4 aTex%d;\n", 7 + t, t);
#ifdef SH2_GLES
    if (!k->rhw) {
        sp(b, "layout(std140) uniform FfpXformBlock {\n"
              "  mat4 uWVP; mat4 uWV; mat4 uViewProj; mat4 uWorld[4];\n"
              "  vec4 uNormalM0; vec4 uNormalM1; vec4 uNormalM2;\n"
              "};\n");
    }
    if (!k->rhw && k->lighting) {
        sp(b, "layout(std140) uniform FfpLightBlock {\n"
              "  vec4 uMat[4]; vec4 uAmbient;\n"
              "  vec4 uLtDiffuse[8]; vec4 uLtSpecular[8]; vec4 uLtAmbient[8];\n"
              "  vec4 uLtPos[8]; vec4 uLtDir[8]; vec4 uLtAtt[8]; vec4 uLtSpot[8];\n"
              "};\n");
    }
    sp(b, "uniform mat4 uTexM[8];\nuniform vec4 uVp; uniform vec4 uFogParams;\n");
#else
    sp(b, "uniform mat4 uWVP, uWV, uProj, uTexM[8], uWorld[4], uViewProj;\nuniform mat3 uNormalM;\n"
          "uniform vec4 uMat[4]; uniform float uPower; uniform vec4 uAmbient;\n"
          "uniform vec4 uLtDiffuse[8], uLtSpecular[8], uLtAmbient[8], uLtPos[8], uLtDir[8], uLtAtt[8], uLtSpot[8];\n"
          "uniform vec4 uVp; uniform vec4 uFogParams;\n");
#endif
    sp(b, "void vs_main(out vec4 oPos, out vec4 oD0, out vec4 oD1, out vec4 oT0, out vec4 oT1, out vec4 oT2,"
          " out vec4 oT3, out vec4 oT4, out vec4 oT5, out vec4 oT6, out vec4 oT7, out float oFog, out float oPts) {\n");
    sp(b, "  vec4 oT[8]; oPts = 1.0;\n");
#ifdef SH2_GLES
    /* D3DCOLOR is uploaded as plain RGBA bytes (GL_BGRA attribute size is ES 3.2-only); swap
     * the channels back here so dif/spe hold the D3D ARGB order the rest of the shader expects. */
    sp(b, "  vec4 dif = %s, spe = %s;\n", k->diffuse ? "aDiffuse.bgra" : "vec4(1.0)", k->specular ? "aSpecular.bgra" : "vec4(0.0)");
#else
    sp(b, "  vec4 dif = %s, spe = %s;\n", k->diffuse ? "aDiffuse" : "vec4(1.0)", k->specular ? "aSpecular" : "vec4(0.0)");
#endif
    if (k->rhw) {
        /* Screen-space vertices: undo the viewport so GL's viewport puts them back. */
        sp(b, "  float w = aPos.w == 0.0 ? 1.0 : 1.0 / aPos.w;\n"
              "  vec3 ndc = vec3((aPos.x - uVp.x) / uVp.z * 2.0 - 1.0, 1.0 - (aPos.y - uVp.y) / uVp.w * 2.0, aPos.z);\n"
              "  oPos = vec4(ndc * w, w);\n  vec3 P = vec3(0.0), N = vec3(0.0, 0.0, -1.0);\n"
              "  oD0 = dif; oD1 = spe; oFog = spe.a;\n");
    } else {
        sp(b, "  vec4 pos = vec4(aPos.xyz, 1.0);\n");
        if (k->vblend) {  /* world-space blend of up to 4 matrices; the last weight is 1 - sum */
            sp(b, "  vec4 wsum = vec4(0.0); float wl = 1.0;\n");
            for (int i = 0; i < k->vblend; i++) sp(b, "  wsum += aBlend[%d] * (uWorld[%d] * pos); wl -= aBlend[%d];\n", i, i, i);
            sp(b, "  wsum += wl * (uWorld[%d] * pos);\n  vec4 vpos = uViewProj * wsum;\n  oPos = vpos;\n", k->vblend);
            sp(b, "  vec3 P = (uWV * pos).xyz;\n");
        } else sp(b, "  oPos = uWVP * pos;\n  vec3 P = (uWV * pos).xyz;\n");
#ifdef SH2_GLES
        sp(b, "  vec3 N = %s;\n", k->normal ? (k->normalize ? "normalize(mat3(uNormalM0.xyz, uNormalM1.xyz, uNormalM2.xyz) * aNormal)" : "mat3(uNormalM0.xyz, uNormalM1.xyz, uNormalM2.xyz) * aNormal") : "vec3(0.0)");
#else
        sp(b, "  vec3 N = %s;\n", k->normal ? (k->normalize ? "normalize(uNormalM * aNormal)" : "uNormalM * aNormal") : "vec3(0.0)");
#endif
        if (k->lighting) {
            const char *srcs[3] = {"uMat[%d]", "dif", "spe"};
            char md[32], ma[32], ms[32], me[32];
            snprintf(md, sizeof md, srcs[k->colorvertex && k->diffsrc < 3 ? k->diffsrc : 0], 0);
            snprintf(ma, sizeof ma, srcs[k->colorvertex && k->ambsrc < 3 ? k->ambsrc : 0], 1);
            snprintf(ms, sizeof ms, srcs[k->colorvertex && k->specsrc < 3 ? k->specsrc : 0], 2);
            snprintf(me, sizeof me, srcs[k->colorvertex && k->emissrc < 3 ? k->emissrc : 0], 3);
            sp(b, "  vec3 V = %s; vec3 accA = vec3(0.0), accD = vec3(0.0), accS = vec3(0.0);\n",
               k->localviewer ? "normalize(-P)" : "vec3(0.0, 0.0, -1.0)");
            for (int i = 0; i < 8; i++) {
                if (!k->light[i]) continue;
                sp(b, "  {\n");
                if (k->light[i] == 3) sp(b, "    vec3 L = -uLtDir[%d].xyz; float att = 1.0;\n", i);
                else {
                    sp(b, "    vec3 Lv = uLtPos[%d].xyz - P; float d2 = dot(Lv, Lv); float inv_d = inversesqrt(max(d2, 1e-12)); float d = d2 * inv_d; vec3 L = Lv * inv_d;\n", i);
                    sp(b, "    float att = d > uLtAtt[%d].w ? 0.0 : 1.0 / max(uLtAtt[%d].x + uLtAtt[%d].y * d + uLtAtt[%d].z * d * d, 1e-6);\n", i, i, i, i);
                    if (k->light[i] == 2)  /* spot: uLtSpot = cos(theta/2), cos(phi/2), falloff */
                        sp(b, "    float rho = dot(-L, uLtDir[%d].xyz);\n"
                              "    att *= rho > uLtSpot[%d].x ? 1.0 : rho <= uLtSpot[%d].y ? 0.0 :"
                              " pow(clamp((rho - uLtSpot[%d].y) / max(uLtSpot[%d].x - uLtSpot[%d].y, 1e-6), 0.0, 1.0), uLtSpot[%d].z);\n",
                           i, i, i, i, i, i, i);
                }
                sp(b, "    float nl = max(dot(N, L), 0.0);\n    accA += uLtAmbient[%d].rgb * att;\n"
                      "    accD += uLtDiffuse[%d].rgb * nl * att;\n", i, i);
                if (k->specenable)
#ifdef SH2_GLES
                    sp(b, "    if (nl > 0.0) accS += uLtSpecular[%d].rgb * pow(max(dot(N, normalize(L + V)), 0.0), uAmbient.w) * att;\n", i);
#else
                    sp(b, "    if (nl > 0.0) accS += uLtSpecular[%d].rgb * pow(max(dot(N, normalize(L + V)), 0.0), uPower) * att;\n", i);
#endif
                sp(b, "  }\n");
            }
            sp(b, "  oD0 = vec4(%s.rgb + %s.rgb * (uAmbient.rgb + accA) + %s.rgb * accD, %s.a);\n", me, ma, md, md);
            sp(b, "  oD1 = vec4(%s.rgb * accS, %s.a);\n", ms, ms);
            sp(b, "  oD0 = clamp(oD0, 0.0, 1.0); oD1 = clamp(oD1, 0.0, 1.0);\n");
        } else sp(b, "  oD0 = dif; oD1 = spe;\n");
        /* Vertex fog from eye depth (FOGVERTEXMODE), otherwise the specular alpha. */
        if (k->fogmode == 0) sp(b, "  oFog = spe.a;\n");
        else {
            sp(b, "  float fz = abs(P.z);\n");
            if (k->fogmode == 3) sp(b, "  oFog = clamp((uFogParams.y - fz) * uFogParams.w, 0.0, 1.0);\n");
            else if (k->fogmode == 1) sp(b, "  oFog = exp2(-uFogParams.z * fz);\n");
            else sp(b, "  float fd = uFogParams.x * fz; oFog = exp2(-(fd * fd));\n");
        }
    }
    /* Texture coordinates per stage: a vertex set or a generated one, then the texture matrix. */
    for (int s = 0; s < 8; s++) {
        if (!k->colorop[s] && s) { sp(b, "  oT[%d] = vec4(0.0, 0.0, 0.0, 1.0);\n", s); continue; }
        int idx = k->tci[s] & 7;
        if (k->tcgen[s] == 1) sp(b, "  oT[%d] = vec4(N, 1.0);\n", s);
        else if (k->tcgen[s] == 2) sp(b, "  oT[%d] = vec4(P, 1.0);\n", s);
        else if (k->tcgen[s] == 3) sp(b, "  oT[%d] = vec4(reflect(normalize(P), N), 1.0);\n", s);
        else {
            static const char *pad[5] = {"", "aTex%d.x, 0.0, 1.0, 0.0", "aTex%d.xy, 1.0, 0.0", "aTex%d.xyz, 1.0", "aTex%d"};
            char e[48];
            snprintf(e, sizeof e, pad[k->tcsize[idx] ? k->tcsize[idx] : 2], idx);
            sp(b, "  oT[%d] = vec4(%s);\n", s, e);
        }
        if (k->ttff[s] & 7) {
            /* D3D multiplies a (count)-component row vector by the matrix; missing inputs are 1 past the last. */
            sp(b, "  oT[%d] = uTexM[%d] * oT[%d];\n", s, s, s);
            if (k->ttff[s] & 0x80) {
                int c = k->ttff[s] & 7;
                sp(b, "  oT[%d] = vec4(oT[%d].xy, 0.0, oT[%d].%c);\n", s, s, s, "xyzww"[c]);
            }
        }
    }
    sp(b, "  oT0 = oT[0]; oT1 = oT[1]; oT2 = oT[2]; oT3 = oT[3]; oT4 = oT[4]; oT5 = oT[5]; oT6 = oT[6]; oT7 = oT[7];\n}\n");
}

/* ---- fixed-function pixel stage ---- */

static void ffp_arg(char *out, int arg, int stage, int alpha) {
    static const char *src[6] = {"vD0", "cur", "tx", "uTFactor", "vD1", "tmp"};
    int a = arg & 0xF;
    const char *v = a < 6 ? src[a] : "cur";
    if (a == 1 && stage == 0) v = "vD0";
    char t[32];
    if (arg & 0x20) snprintf(t, sizeof t, "vec4(%s.a)", v); else snprintf(t, sizeof t, "%s", v);
    if (arg & 0x10) snprintf(out, 48, "(vec4(1.0) - %s)", t); else snprintf(out, 48, "%s", t);
    (void)alpha;
}

static void ffp_op(char *out, size_t n, int op, const char *a1, const char *a2, const char *a0) {
    switch (op) {
    case 2: snprintf(out, n, "%s", a1); break;
    case 3: snprintf(out, n, "%s", a2); break;
    case 4: snprintf(out, n, "%s * %s", a1, a2); break;
    case 5: snprintf(out, n, "%s * %s * 2.0", a1, a2); break;
    case 6: snprintf(out, n, "%s * %s * 4.0", a1, a2); break;
    case 7: snprintf(out, n, "%s + %s", a1, a2); break;
    case 8: snprintf(out, n, "%s + %s - 0.5", a1, a2); break;
    case 9: snprintf(out, n, "(%s + %s - 0.5) * 2.0", a1, a2); break;
    case 10: snprintf(out, n, "%s - %s", a1, a2); break;
    case 11: snprintf(out, n, "%s + %s - %s * %s", a1, a2, a1, a2); break;
    case 12: snprintf(out, n, "mix(%s, %s, vD0.a)", a2, a1); break;
    case 13: snprintf(out, n, "mix(%s, %s, tx.a)", a2, a1); break;
    case 14: snprintf(out, n, "mix(%s, %s, uTFactor.a)", a2, a1); break;
    case 15: snprintf(out, n, "%s + %s * (1.0 - tx.a)", a1, a2); break;
    case 16: snprintf(out, n, "mix(%s, %s, cur.a)", a2, a1); break;
    case 17: snprintf(out, n, "%s", a1); break;  /* premodulate: approximated */
    case 18: snprintf(out, n, "vec4(%s.rgb + %s.a * %s.rgb, %s.a)", a1, a1, a2, a1); break;
    case 19: snprintf(out, n, "vec4(%s.rgb * %s.rgb, %s.a + %s.a)", a1, a2, a1, a2); break;
    case 20: snprintf(out, n, "vec4(%s.rgb + (1.0 - %s.a) * %s.rgb, %s.a)", a1, a1, a2, a1); break;
    case 21: snprintf(out, n, "vec4((vec3(1.0) - %s.rgb) * %s.rgb, %s.a + %s.a)", a1, a2, a1, a2); break;
    case 24: snprintf(out, n, "vec4(clamp(4.0 * dot(%s.rgb - 0.5, %s.rgb - 0.5), 0.0, 1.0))", a1, a2); break;
    case 25: snprintf(out, n, "%s + %s * %s", a0, a1, a2); break;
    case 26: snprintf(out, n, "mix(%s, %s, %s)", a2, a1, a0); break;
    default: snprintf(out, n, "%s", a1); break;  /* bump mapping and friends: pass arg1 */
    }
}

static int ffp_op_uses_tx(int op, const uint8_t a[3]) {
    if (op <= 1) return 0;
    if (op == 13 || op == 15) return 1;
    if (op == 3) return (a[1] & 0xF) == 2;
    if (op == 2 || op == 17 || op > 26) return (a[0] & 0xF) == 2;
    if (op == 25 || op == 26) return (a[0] & 0xF) == 2 || (a[1] & 0xF) == 2 || (a[2] & 0xF) == 2;
    return (a[0] & 0xF) == 2 || (a[1] & 0xF) == 2;
}
static int ffp_stage_uses_tx(const Key *k, int s) {
    if (!k->textype[s] || !k->colorop[s]) return 0;
    if (ffp_op_uses_tx(k->colorop[s], k->ca[s])) return 1;
    if (k->alphaop[s] > 1 && ffp_op_uses_tx(k->alphaop[s], k->aa[s])) return 1;
    return 0;
}
static int ffp_op_in_01(int op) {
    return op <= 4 || op == 12 || op == 13 || op == 14 || op == 16 || op == 17 || op == 24 || op == 26;
}

static void ffp_ps(Str *b, const Key *k) {
    sp(b, "vec4 ps_main(vec4 vD0, vec4 vD1) {\n  vec4 cur = vD0, tmp = vec4(0.0), tx = vec4(1.0);\n");
    for (int s = 0; s < 8 && k->colorop[s]; s++) {
        int refs_tx = ffp_op_uses_tx(k->colorop[s], k->ca[s]) ||
                      (k->alphaop[s] > 1 && ffp_op_uses_tx(k->alphaop[s], k->aa[s]));
        if (refs_tx) {
            if (k->textype[s]) sp(b, "  tx = tex%d(vT%d);\n", s, s);
            else sp(b, "  tx = vec4(1.0);\n");
        }
        char a1[48], a2[48], a0[48], c[512], aa1[48], aa2[48], aa0[48], a[512];
        ffp_arg(a1, k->ca[s][0], s, 0); ffp_arg(a2, k->ca[s][1], s, 0); ffp_arg(a0, k->ca[s][2], s, 0);
        ffp_arg(aa1, k->aa[s][0], s, 1); ffp_arg(aa2, k->aa[s][1], s, 1); ffp_arg(aa0, k->aa[s][2], s, 1);
        ffp_op(c, sizeof c, k->colorop[s], a1, a2, a0);
        if (k->alphaop[s] && k->alphaop[s] != 1) ffp_op(a, sizeof a, k->alphaop[s], aa1, aa2, aa0);
        else snprintf(a, sizeof a, "%s", s ? "cur" : "vD0");
        int no_clamp = ffp_op_in_01(k->colorop[s]) && (k->alphaop[s] <= 1 || ffp_op_in_01(k->alphaop[s]));
        const char *dst = k->result[s] == 5 ? "tmp" : "cur";
        if (k->alphaop[s] == k->colorop[s] && !strcmp(c, a))
            sp(b, no_clamp ? "  %s = (%s);\n" : "  %s = clamp(%s, 0.0, 1.0);\n", dst, c);
        else
            sp(b, no_clamp ? "  %s = vec4((%s).rgb, (%s).a);\n" : "  %s = clamp(vec4((%s).rgb, (%s).a), 0.0, 1.0);\n", dst, c, a);
    }
    if (k->specenable) sp(b, "  cur.rgb = clamp(cur.rgb + vD1.rgb, 0.0, 1.0);\n");
    sp(b, "  return cur;\n}\n");
}

/* ---- program assembly ---- */

static GLuint compile(GLenum type, const char *src) {
    GLuint s = glCreateShader(type);
    glShaderSource(s, 1, &src, NULL);
    glCompileShader(s);
    GLint ok;
    glGetShaderiv(s, GL_COMPILE_STATUS, &ok);
    if (!ok) {
        char log[4096];
        glGetShaderInfoLog(s, sizeof log, NULL, log);
        rt_fatal("GLSL compile failed:\n%s\n--- source ---\n%s", log, src);
    }
    return s;
}

/* Generate the vertex/fragment shader sources for a Key. Pure string work,
 * no GL calls: used by build() and by the SH2_DUMP_SHADERS diagnostic. */
static inline int vt_is_vec2(const Key *k, int s) {
    if (k->textype[s] == 2 || (k->ttff[s] & 0x80)) return 0;
    if (k->ps) {
        PShader *ps = ps_of(k->ps);
        return ps && !(ps->tex_vec4_mask & (1u << s));
    }
    return 1;
}

static void build_sources(const Key *k, char **vs_out, char **fs_out) {
    Str v = {0}, f = {0};

    /* Prune unused varyings to eliminate tile buffer memory bandwidth on Mali-G31 */
    uint8_t tex_mask = 0;
    int need_d1 = (k->specenable || k->ps) ? 1 : 0;
    if (k->ps) {
        PShader *ps = ps_of(k->ps);
        tex_mask = ps ? ps->tex_mask : 0x0Fu;
        need_d1 = (ps && ps->need_d1) ? 1 : 0;
    } else {
        for (int s = 0; s < 8 && k->colorop[s]; s++) {
            if (ffp_stage_uses_tx(k, s)) tex_mask |= (uint8_t)(1u << s);
        }
        if (!need_d1) {
            for (int s = 0; s < 8; s++) {
                for (int i = 0; i < 3; i++) {
                    if ((k->ca[s][i] & 0xF) == 4 || (k->aa[s][i] & 0xF) == 4) need_d1 = 1;
                }
            }
        }
    }

#ifdef SH2_GLES
    sp(&v, "#version 300 es\nprecision highp float;\nprecision highp int;\n");
#else
    sp(&v, "#version 430 core\n");
#endif
    if (k->ffp_vs) ffp_vs(&v, k);
    else sp(&v, "%s", vs_of(k->vs)->glsl);
    if (k->fogenable && k->fogtable == 3 && !k->ffp_vs) sp(&v, "uniform vec4 uFogParams;\n");

#ifdef SH2_GLES
    sp(&v, "uniform vec2 uHalfPix;\nout mediump vec4 vD0;\n");
    if (need_d1) sp(&v, "out mediump vec4 vD1;\n");
    for (int s = 0; s < 8; s++) if (tex_mask & (1u << s)) sp(&v, vt_is_vec2(k, s) ? "out vec2 vT%d;\n" : "out vec4 vT%d;\n", s);
    if (k->fogenable) sp(&v, k->fogtable == 3 ? "out highp float vFog;\n" : k->fogtable ? "out highp float vFogZ;\n" : "out mediump float vFog;\n");
#else
    sp(&v, "uniform vec2 uHalfPix;\nout vec4 vD0;\n");
    if (need_d1) sp(&v, "out vec4 vD1;\n");
    for (int s = 0; s < 8; s++) if (tex_mask & (1u << s)) sp(&v, vt_is_vec2(k, s) ? "out vec2 vT%d;\n" : "out vec4 vT%d;\n", s);
    if (k->fogenable) sp(&v, (k->fogtable == 1 || k->fogtable == 2) ? "out float vFogZ;\n" : "out float vFog;\n");
#endif

    sp(&v, "void main() {\n  vec4 p, d0, d1;\n"
           "  vec4 t0, t1, t2, t3, t4, t5, t6, t7;\n"
           "  float fog, pts;\n"
           "  vs_main(p, d0, d1, t0, t1, t2, t3, t4, t5, t6, t7, fog, pts);\n"
           "  vD0 = clamp(d0, 0.0, 1.0);\n");
    if (need_d1) sp(&v, "  vD1 = clamp(d1, 0.0, 1.0);\n");
    for (int s = 0; s < 8; s++) if (tex_mask & (1u << s)) sp(&v, vt_is_vec2(k, s) ? "  vT%d = t%d.xy;\n" : "  vT%d = t%d;\n", s, s);
    if (k->fogenable) {
        if (k->fogtable == 3) sp(&v, "  vFog = (uFogParams.y - p.w) * uFogParams.w;\n");
        else if (k->fogtable) sp(&v, "  vFogZ = p.w;\n");
        else sp(&v, "  vFog = clamp(fog, 0.0, 1.0);\n");
    }
    sp(&v, "  p.xy += uHalfPix * p.w;\n");
#ifdef SH2_GLES
    /* GLES has no glClipControl: emulate GL_UPPER_LEFT/GL_ZERO_TO_ONE here. The game's shaders
     * output D3D NDC z in [0,1]; GL without clip control maps NDC [-1,1] to depth [0,1], so the
     * correct remap is z' = 2z - 1 (in clip space: z' = 2z - w), and Y is flipped. This covers
     * the fixed-function VS, the bytecode VS and the rhw path (rhw already produces D3D NDC),
     * so viewport, scissor, blit rects and both Present blits need no changes. */
    if (k->depth_clamp)
        sp(&v, "  gl_Position = vec4(p.x, -p.y, p.w > 0.0 ? clamp(p.z * 2.0 - p.w, -p.w * 0.9999, p.w * 0.9999) : (p.z * 2.0 - p.w), p.w);\n");
    else
        sp(&v, "  gl_Position = vec4(p.x, -p.y, p.z * 2.0 - p.w, p.w);\n");
#else
    sp(&v, "  gl_Position = p;\n");
#endif
    sp(&v, "  gl_PointSize = max(pts, 1.0);\n}\n");

#ifdef SH2_GLES
    /* ES 3.00 has no default float precision in the fragment stage; use mediump (FP16)
     * for color math (2x ALU throughput on Mali-G31 Bifrost), keeping highp on UVs and fogZ. */
    sp(&f, "#version 300 es\nprecision mediump float;\nprecision mediump int;\n"
           "in vec4 vD0;\n");
    if (need_d1) sp(&f, "in vec4 vD1;\n");
    else sp(&f, "const vec4 vD1 = vec4(0.0);\n");
    for (int s = 0; s < 8; s++) if (tex_mask & (1u << s)) sp(&f, vt_is_vec2(k, s) ? "in highp vec2 vT%d;\n" : "in highp vec4 vT%d;\n", s);
    if (k->fogenable) sp(&f, k->fogtable == 3 ? "in highp float vFog;\n" : k->fogtable ? "in highp float vFogZ;\n" : "in float vFog;\n");
    sp(&f, "uniform vec4 pc[8]; uniform vec4 uTFactor, uFogColor; uniform highp vec4 uFogParams; uniform float uAlphaRef;\n"
           "layout(location = 0) out vec4 fragColor;\n");
#else
    sp(&f, "#version 430 core\n"
           "in vec4 vD0;\n");
    if (need_d1) sp(&f, "in vec4 vD1;\n");
    else sp(&f, "const vec4 vD1 = vec4(0.0);\n");
    for (int s = 0; s < 8; s++) if (tex_mask & (1u << s)) sp(&f, vt_is_vec2(k, s) ? "in vec2 vT%d;\n" : "in vec4 vT%d;\n", s);
    if (k->fogenable) sp(&f, (k->fogtable == 1 || k->fogtable == 2) ? "in float vFogZ;\n" : "in float vFog;\n");
    sp(&f, "uniform vec4 pc[8]; uniform vec4 uTFactor, uFogColor, uFogParams; uniform float uAlphaRef;\n"
           "layout(location = 0) out vec4 fragColor;\n");
#endif
    for (int s = 0; s < 8; s++) {
        int cube = k->textype[s] == 2, proj = k->ttff[s] & 0x80;
        sp(&f, "uniform sampler%s s%d;\n", cube ? "Cube" : "2D", s);
#ifdef SH2_GLES
        if (cube) sp(&f, "vec4 tex%d(highp vec4 c) { return texture(s%d, c.xyz); }\n", s, s);
        else if (proj) sp(&f, "vec4 tex%d(highp vec4 c) { return textureProj(s%d, c.xyw); }\n", s, s);
        else if (vt_is_vec2(k, s)) sp(&f, "vec4 tex%d(highp vec2 c) { return texture(s%d, c); }\n", s, s);
        else sp(&f, "vec4 tex%d(highp vec4 c) { return texture(s%d, c.xy); }\n", s, s);
#else
        if (cube) sp(&f, "vec4 tex%d(vec4 c) { return texture(s%d, c.xyz); }\n", s, s);
        else if (proj) sp(&f, "vec4 tex%d(vec4 c) { return textureProj(s%d, c.xyw); }\n", s, s);
        else if (vt_is_vec2(k, s)) sp(&f, "vec4 tex%d(vec2 c) { return texture(s%d, c); }\n", s, s);
        else sp(&f, "vec4 tex%d(vec4 c) { return texture(s%d, c.xy); }\n", s, s);
#endif
    }
    if (k->ps) { sp(&f, "%s", ps_of(k->ps)->glsl); }
    else ffp_ps(&f, k);
    if (k->alphatest && k->alphafunc == 1) {
        sp(&f, "void main() {\n  discard;\n}\n");
    } else {
        sp(&f, k->ps ? "void main() {\n  vec4 c = clamp(ps_main(vD0, vD1), 0.0, 1.0);\n"
                     : "void main() {\n  vec4 c = ps_main(vD0, vD1);\n");
        if (k->alphatest && k->alphafunc != 8) {
            static const char *cmp[9] = {"", "false", "<", "==", "<=", ">", "!=", ">=", "true"};
            if (k->alphafunc == 3 || k->alphafunc == 6)
                sp(&f, "  if (!(round(c.a * 255.0) %s uAlphaRef)) discard;\n", cmp[k->alphafunc]);
            else
                sp(&f, "  if (!(c.a %s uAlphaRef)) discard;\n", cmp[k->alphafunc]);
        }
        if (k->fogenable) {
#ifdef SH2_GLES
            if (k->fogtable == 3) sp(&f, "  float ff = clamp(vFog, 0.0, 1.0);\n");
            else if (k->fogtable == 1) sp(&f, "  highp float fd = uFogParams.z * vFogZ; float ff = exp2(-fd);\n");
            else if (k->fogtable == 2) sp(&f, "  highp float fd = uFogParams.x * vFogZ; float ff = exp2(-(fd * fd));\n");
            else sp(&f, "  float ff = vFog;\n");
#else
            if (k->fogtable == 3) sp(&f, "  float ff = clamp(vFog, 0.0, 1.0);\n");
            else if (k->fogtable == 1) sp(&f, "  float ff = exp2(-uFogParams.z * vFogZ);\n");
            else if (k->fogtable == 2) sp(&f, "  float fd = uFogParams.x * vFogZ; float ff = exp2(-(fd * fd));\n");
            else sp(&f, "  float ff = vFog;\n");
#endif
            sp(&f, "  c.rgb = mix(uFogColor.rgb, c.rgb, ff);\n");
        }
        sp(&f, "  fragColor = c;\n}\n");
    }

    *vs_out = v.s;
    *fs_out = f.s;
}

/* ---- program binary cache (Mali ES 3.2 compiled binaries) ---- */
#ifdef SH2_GLES
#define PROGBIN_FILE "sh2-progbin-gles.bin"
#else
#define PROGBIN_FILE "sh2-progbin.bin"
#endif
#define PROGBIN_MAGIC 0x53483242u  /* "SH2B" */
#define PROGBIN_VER 7u
#ifndef GL_PROGRAM_BINARY_RETRIEVABLE_HINT
#define GL_PROGRAM_BINARY_RETRIEVABLE_HINT 0x8257
#endif
typedef struct { uint64_t key; uint32_t fmt, len; uint8_t *data; } ProgBinRec;
static ProgBinRec *bin_recs;
static size_t n_bin_recs, cap_bin_recs;
static int bin_cache_loaded;

static uint64_t driver_sig_hash(void) {
    uint64_t h = 14695981039346656037ULL;
    const char *r = (const char *)glGetString(GL_RENDERER);
    const char *v = (const char *)glGetString(GL_VERSION);
    for (; r && *r; r++) h = (h ^ (uint8_t)*r) * 1099511628211ULL;
    for (; v && *v; v++) h = (h ^ (uint8_t)*v) * 1099511628211ULL;
    return h ^ 0x554E4931ULL;
}

static uint64_t progbin_key(const Key *k) {
    Key kn = *k;
    kn.vs = k->ffp_vs ? 0 : (vs_of(k->vs) ? vs_of(k->vs)->hash : 0);
    kn.ps = k->ps ? (ps_of(k->ps) ? ps_of(k->ps)->hash : 0) : 0;
    const uint8_t *b = (const uint8_t *)&kn;
    uint64_t h = 14695981039346656037ULL;
    for (size_t i = 0; i < sizeof kn; i++) h = (h ^ b[i]) * 1099511628211ULL;
    return h;
}

static void progbin_load(void) {
    if (bin_cache_loaded) return;
    bin_cache_loaded = 1;
    if (!p_glProgramBinary || !p_glGetProgramBinary) return;
    FILE *f = fopen(PROGBIN_FILE, "rb");
    if (!f) return;
    uint32_t magic = 0, ver = 0;
    uint64_t sig = 0;
    if (fread(&magic, 4, 1, f) != 1 || fread(&ver, 4, 1, f) != 1 || fread(&sig, 8, 1, f) != 1 ||
        magic != PROGBIN_MAGIC || ver != PROGBIN_VER || sig != driver_sig_hash()) {
        fclose(f);
        remove(PROGBIN_FILE);
        return;
    }
    for (;;) {
        uint64_t key;
        uint32_t fmt, len;
        if (fread(&key, 8, 1, f) != 1 || fread(&fmt, 4, 1, f) != 1 || fread(&len, 4, 1, f) != 1) break;
        if (len == 0 || len > (4u << 20)) break;
        uint8_t *buf = malloc(len);
        if (!buf || fread(buf, 1, len, f) != len) { free(buf); break; }
        if (n_bin_recs == cap_bin_recs) {
            cap_bin_recs = cap_bin_recs ? cap_bin_recs * 2 : 128;
            bin_recs = realloc(bin_recs, cap_bin_recs * sizeof *bin_recs);
        }
        bin_recs[n_bin_recs++] = (ProgBinRec){key, fmt, len, buf};
    }
    fclose(f);
}

static const ProgBinRec *progbin_find(uint64_t key) {
    for (size_t i = 0; i < n_bin_recs; i++)
        if (bin_recs[i].key == key) return &bin_recs[i];
    return NULL;
}

static void progbin_save(uint64_t key, GLuint id) {
    if (!p_glGetProgramBinary) return;
    GLint blen = 0;
    glGetProgramiv(id, GL_PROGRAM_BINARY_LENGTH, &blen);
    if (blen <= 0 || blen > (4 << 20)) return;
    uint8_t *buf = malloc((size_t)blen);
    if (!buf) return;
    GLenum fmt = 0;
    GLsizei actual = 0;
    glGetProgramBinary(id, blen, &actual, &fmt, buf);
    if (actual <= 0) { free(buf); return; }

    FILE *f = fopen(PROGBIN_FILE, "rb+");
    if (!f) {
        f = fopen(PROGBIN_FILE, "wb");
        if (f) {
            uint32_t hdr[2] = {PROGBIN_MAGIC, PROGBIN_VER};
            uint64_t sig = driver_sig_hash();
            fwrite(hdr, 4, 2, f);
            fwrite(&sig, 8, 1, f);
        }
    } else {
        fseek(f, 0, SEEK_END);
    }
    if (f) {
        uint32_t ulen = (uint32_t)actual;
        fwrite(&key, 8, 1, f);
        fwrite(&fmt, 4, 1, f);
        fwrite(&ulen, 4, 1, f);
        fwrite(buf, 1, ulen, f);
        fclose(f);
    }
    free(buf);
}

static Prog *build(const Key *k) {
    progbin_load();
    uint64_t bkey = progbin_key(k);
    GLuint id = 0;
    const ProgBinRec *rec = progbin_find(bkey);
    if (rec && p_glProgramBinary) {
        id = glCreateProgram();
        glProgramBinary(id, rec->fmt, rec->data, (GLsizei)rec->len);
        GLint ok = 0;
        glGetProgramiv(id, GL_LINK_STATUS, &ok);
        if (!ok) {
            glDeleteProgram(id);
            id = 0;
        }
    }
    if (!id) {
        char *vs_src, *fs_src;
        build_sources(k, &vs_src, &fs_src);
        GLuint vs = compile(GL_VERTEX_SHADER, vs_src), fs = compile(GL_FRAGMENT_SHADER, fs_src);
        id = glCreateProgram();
        glAttachShader(id, vs);
        glAttachShader(id, fs);
        if (p_glProgramParameteri && p_glGetProgramBinary)
            glProgramParameteri(id, GL_PROGRAM_BINARY_RETRIEVABLE_HINT, GL_TRUE);
        glLinkProgram(id);
        GLint ok;
        glGetProgramiv(id, GL_LINK_STATUS, &ok);
        if (!ok) {
            char log[4096];
            glGetProgramInfoLog(id, sizeof log, NULL, log);
            rt_fatal("GLSL link failed: %s\n%s\n%s", log, vs_src, fs_src);
        }
        glDeleteShader(vs);
        glDeleteShader(fs);
        free(vs_src);
        free(fs_src);
        progbin_save(bkey, id);
    }
    gls_use_program(id);
    for (int s = 0; s < 8; s++) {
        char n[8];
        snprintf(n, sizeof n, "s%d", s);
        GLint loc = glGetUniformLocation(id, n);
        if (loc >= 0) glUniform1i(loc, s);
    }

    Prog *p = calloc(1, sizeof *p);
    p->key = *k;
    p->id = id;
    VShader *vs_obj = (!k->ffp_vs && k->vs) ? vs_of(k->vs) : NULL;
    p->c_count = (vs_obj && vs_obj->max_const > 0) ? vs_obj->max_const : 96;
    p->fresh = 1;
    if (p_glGetUniformBlockIndex && p_glUniformBlockBinding) {
        GLuint vsc_blk = glGetUniformBlockIndex(id, "VscBlock");
        if (vsc_blk != GL_INVALID_INDEX) {
            glUniformBlockBinding(id, vsc_blk, 0);
            p->has_vsc_ubo = 1;
        }
        GLuint lgt_blk = glGetUniformBlockIndex(id, "FfpLightBlock");
        if (lgt_blk != GL_INVALID_INDEX) {
            glUniformBlockBinding(id, lgt_blk, 1);
            p->has_ffp_light_ubo = 1;
        }
        GLuint xf_blk = glGetUniformBlockIndex(id, "FfpXformBlock");
        if (xf_blk != GL_INVALID_INDEX) {
            glUniformBlockBinding(id, xf_blk, 2);
            p->has_ffp_xform_ubo = 1;
        }
    }
    int tmax = 0;
    if (k->ffp_vs) {
        for (int s = 0; s < 8; s++) {
            if (!k->colorop[s] && s) continue;
            if (k->ttff[s] & 7) tmax = s + 1;
        }
    }
    p->texm_count = (uint8_t)tmax;
    p->pc_count = (k->ps && ps_of(k->ps)) ? ps_of(k->ps)->max_pc : 0;
    if (k->ffp_vs && !k->rhw) {
        int tc123 = 0, tc13 = 0;
        for (int s = 0; s < 8; s++) {
            if (k->tcgen[s] >= 1 && k->tcgen[s] <= 3) tc123 = 1;
            if (k->tcgen[s] == 1 || k->tcgen[s] == 3) tc13 = 1;
        }
        p->need_vpm = k->vblend != 0;
        p->need_wv = (k->fogmode || k->lighting || tc123) ? 1 : 0;
        p->need_nm = (k->normal && (k->lighting || tc13)) ? 1 : 0;
    }
#define U(field, name) p->field = glGetUniformLocation(id, name)
    p->c = p->has_vsc_ubo ? -1 : glGetUniformLocation(id, "c");
    U(pc, "pc");
    if (p->has_ffp_xform_ubo) {
        p->wvp = p->wv = p->normalm = p->proj = p->world = p->viewproj = -1;
    } else {
        U(wvp, "uWVP"); U(wv, "uWV"); U(normalm, "uNormalM"); U(proj, "uProj");
        U(world, "uWorld"); U(viewproj, "uViewProj");
    }
    if (p->has_ffp_light_ubo) {
        p->mat = p->amb = p->power = -1;
        p->ltcol = p->ltspec = p->ltamb = p->ltpos = p->ltdir = p->ltatt = p->ltspot = -1;
    } else {
        U(mat, "uMat"); U(amb, "uAmbient"); U(power, "uPower");
        U(ltcol, "uLtDiffuse"); U(ltspec, "uLtSpecular"); U(ltamb, "uLtAmbient");
        U(ltpos, "uLtPos"); U(ltdir, "uLtDir"); U(ltatt, "uLtAtt"); U(ltspot, "uLtSpot");
    }
    U(texm, "uTexM"); U(vp, "uVp"); U(halfpix, "uHalfPix"); U(tfactor, "uTFactor");
    U(fogcolor, "uFogColor"); U(fogparams, "uFogParams"); U(alpharef, "uAlphaRef");
#undef U
    if (!p->has_vsc_ubo && p->c >= 0) {
        int max_valid = -1;
        for (int i = 0; i < p->c_count && i < 96; i++) {
            char cn[16];
            snprintf(cn, sizeof cn, "c[%d]", i);
            p->c_loc[i] = glGetUniformLocation(id, cn);
            if (p->c_loc[i] >= 0) max_valid = i;
        }
        for (int i = p->c_count; i < 96; i++) p->c_loc[i] = -1;
        if (max_valid >= 0) p->c_count = max_valid + 1;
        int contig = (max_valid >= 0);
        for (int i = 0; i < p->c_count && contig; i++) {
            if (p->c_loc[i] != p->c + i) contig = 0;
        }
        p->c_contiguous = contig;
    } else {
        for (int i = 0; i < 96; i++) p->c_loc[i] = -1;
        p->c_contiguous = 0;
    }
    return p;
}

#ifdef SH2_GLES
/* Diagnostic: dump the exact GLSL ES sources the translator emits for a set
 * of representative fixed-function Keys, so they can be validated offline
 * (glslangValidator) without a GPU. Enabled by SH2_DUMP_SHADERS=1 (main()
 * calls this before loading the exe); writes sh2-shaders-dump/NAME.vert and NAME.frag
 * in the game directory. Pure string work, no GL context needed. */
void sh2_gles_dump_shaders(void) {
    static const struct { const char *name; Key key; } keys[] = {
        { "rhw-tex1", { .ffp_vs = 1, .rhw = 1, .diffuse = 1, .specular = 1,
                        .colorop = {4}, .ca = {{0, 2, 0}}, .textype = {1}, .tcsize = {2} } },
        { "lit-tex1", { .ffp_vs = 1, .diffuse = 1, .specular = 1, .normal = 1, .lighting = 1,
                        .colorvertex = 1, .diffsrc = 1, .ambsrc = 1, .specsrc = 2, .emissrc = 0,
                        .light = {1}, .specenable = 1,
                        .colorop = {4}, .ca = {{0, 2, 0}}, .textype = {1}, .tcsize = {2} } },
        { "tex4-cube-proj", { .ffp_vs = 1, .diffuse = 1,
                        .colorop = {4, 4, 4, 4},
                        .ca = {{0, 2, 0}, {0, 2, 0}, {0, 2, 0}, {0, 2, 0}},
                        .textype = {1, 1, 2, 1}, .ttff = {0, 0x80, 0, 0}, .tcsize = {2, 2, 2, 2} } },
        { "fog-exp", { .ffp_vs = 1, .diffuse = 1, .normal = 1, .lighting = 1, .light = {3},
                        .fogmode = 1, .fogenable = 1, .fogtable = 1,
                        .colorop = {4}, .ca = {{0, 2, 0}}, .textype = {1}, .tcsize = {2} } },
        { "fog-linear", { .ffp_vs = 1, .diffuse = 1, .normal = 1, .lighting = 1, .light = {3},
                        .fogmode = 3, .fogenable = 1, .fogtable = 3,
                        .colorop = {4}, .ca = {{0, 2, 0}}, .textype = {1}, .tcsize = {2} } },
        { "alphatest", { .ffp_vs = 1, .rhw = 1, .diffuse = 1, .alphatest = 1, .alphafunc = 2,
                        .colorop = {4}, .ca = {{0, 2, 0}}, .textype = {1}, .tcsize = {2} } },
        { "notex", { .ffp_vs = 1, .rhw = 1, .diffuse = 1,
                        .colorop = {2}, .ca = {{0, 0, 0}} } },
        { "vblend", { .ffp_vs = 1, .diffuse = 1, .vblend = 2, .normal = 1, .lighting = 1,
                        .light = {1}, .colorop = {4}, .ca = {{0, 2, 0}}, .textype = {1}, .tcsize = {2} } },
    };
    mkdir("sh2-shaders-dump", 0755);
    for (size_t i = 0; i < sizeof keys / sizeof *keys; i++) {
        char *vs, *fs;
        build_sources(&keys[i].key, &vs, &fs);
        char path[160];
        FILE *f;
        snprintf(path, sizeof path, "sh2-shaders-dump/%s.vert", keys[i].name);
        f = fopen(path, "w");
        if (f) { fputs(vs, f); fclose(f); }
        snprintf(path, sizeof path, "sh2-shaders-dump/%s.frag", keys[i].name);
        f = fopen(path, "w");
        if (f) { fputs(fs, f); fclose(f); }
        free(vs); free(fs);
        rt_log("shader dump: %s", keys[i].name);
    }
}
#endif

/* ---- persistent program cache ----
 * Programs are built the first time a state combination is drawn, which stalls that frame (the
 * "stutter when areas or shaders load"). Every key built is appended to sh2-progs.bin, with the
 * game's shaders named by a hash of their GLSL rather than by handle, and the next run builds them
 * up front: fixed-function ones before the first draw, shader ones as soon as the game has created
 * the shaders they need (handles differ between runs, hashes do not). */
typedef struct { Key key; uint32_t vsh, psh; } ProgRec;
#ifdef SH2_GLES
#define PROGCACHE_FILE "sh2-progs-gles.bin" /* never reuse desktop-GL program keys */
#else
#define PROGCACHE_FILE "sh2-progs.bin"
#endif
#define PROGCACHE_MAGIC 0x53483250u  /* "SH2P" */
static ProgRec *recs;
static size_t nrecs, caprecs, npending, progcache_flushed;
static uint8_t *rec_done;
static int warm, cache_bad, shaders_changed;

static uint32_t vs_handle_of(uint32_t hash) {
    for (int i = 0; i < 1024; i++) if (vshaders[i].used && vshaders[i].hash == hash) return VS_BASE + i;
    return 0;
}
static uint32_t ps_handle_of(uint32_t hash) {
    for (int i = 1; i < 256; i++) if (pshaders[i].used && pshaders[i].hash == hash) return i;
    return 0;
}

static Prog *prog_get(const Key *k, int record);

static void rec_add(const ProgRec *r) {
    if (nrecs == caprecs) {
        caprecs = caprecs ? caprecs * 2 : 256;
        recs = realloc(recs, caprecs * sizeof *recs);
        rec_done = realloc(rec_done, caprecs);
    }
    recs[nrecs] = *r;
    rec_done[nrecs++] = 0;
}

/* Builds every cached record whose shaders now exist. */
static void progcache_build_ready(void) {
    if (!npending) return;
    for (size_t i = 0; i < nrecs; i++) {
        if (rec_done[i]) continue;
        Key k = recs[i].key;
        if (recs[i].vsh && !(k.vs = vs_handle_of(recs[i].vsh))) continue;
        if (recs[i].psh && !(k.ps = ps_handle_of(recs[i].psh))) continue;
        rec_done[i] = 1;
        npending--;
        prog_get(&k, 0);
    }
}

static void progcache_warmup(void) {
    if (warm) {
        if (shaders_changed) { shaders_changed = 0; progcache_build_ready(); }
        return;
    }
    warm = 1;
    shaders_changed = 0;
    FILE *f = fopen(PROGCACHE_FILE, "rb");
    if (!f) return;
    uint32_t hdr[2];
    if (fread(hdr, 4, 2, f) != 2 || hdr[0] != PROGCACHE_MAGIC || hdr[1] != sizeof(ProgRec)) {
        fclose(f);
        cache_bad = 1;  /* another build's layout: start over */
        return;
    }
    ProgRec r;
    while (fread(&r, sizeof r, 1, f) == 1) { rec_add(&r); npending++; }
    fclose(f);
    Uint64 t0 = SDL_GetTicks64();
    progcache_build_ready();
    progcache_flushed = cache_bad ? 0 : nrecs;
    rt_log("program cache: %zu records, %zu built up front in %llu ms", nrecs, nrecs - npending,
           (unsigned long long)(SDL_GetTicks64() - t0));
}

/* The game may create shaders from a loading thread with no GL context, so the build waits for the
 * next draw. */

static void progcache_shader_created(void) { shaders_changed = 1; }

static void progcache_append(const Key *k) {
    ProgRec r = {*k, 0, 0};
    if (k->vs) { VShader *v = vs_of(k->vs); r.vsh = v ? v->hash : 0; r.key.vs = 0; }
    if (k->ps) { PShader *p = ps_of(k->ps); r.psh = p ? p->hash : 0; r.key.ps = 0; }
    for (size_t i = 0; i < nrecs; i++)
        if (recs[i].vsh == r.vsh && recs[i].psh == r.psh && !memcmp(&recs[i].key, &r.key, sizeof r.key)) return;
    rec_add(&r);
    rec_done[nrecs - 1] = 1;
}

void shader_progcache_flush(void) {
    if (progcache_flushed >= nrecs && !cache_bad) return;
    FILE *f = fopen(PROGCACHE_FILE, cache_bad ? "wb" : "ab");
    if (!f) return;
    if (cache_bad || ftell(f) == 0) {
        uint32_t hdr[2] = {PROGCACHE_MAGIC, sizeof(ProgRec)};
        fwrite(hdr, 4, 2, f);
        progcache_flushed = 0;
        cache_bad = 0;
    }
    if (nrecs > progcache_flushed) {
        fwrite(recs + progcache_flushed, sizeof *recs, nrecs - progcache_flushed, f);
        progcache_flushed = nrecs;
    }
    fclose(f);
}

static Prog *last_prog;

static Prog *prog_get(const Key *k, int record) {
    if (last_prog && !memcmp(&last_prog->key, k, sizeof *k)) return last_prog;
    uint32_t h = key_hash(k);
    Prog *p = progs[h & 4095];
    while (p && memcmp(&p->key, k, sizeof *k)) p = p->next;
    if (!p) {
        p = build(k);
        p->next = progs[h & 4095];
        progs[h & 4095] = p;
        if (record) progcache_append(k);
    }
    last_prog = p;
    return p;
}

/* ---- per-draw ---- */

static void mat_mul(float *r, const float *a, const float *b) { d3d8_mat4_mul(r, a, b); } /* r = a * b, D3D row-major */

/* Inverse-transpose of the upper 3x3 of a D3D row-major matrix, laid out for a GLSL mat3 (column-major). */
static inline void normal_matrix(float *out, const float *m) {
    float a = m[0], b = m[1], c = m[2], d = m[4], e = m[5], f = m[6], g = m[8], h = m[9], i = m[10];
    float A = e * i - f * h, B = -(d * i - f * g), C = d * h - e * g;
    float det = a * A + b * B + c * C;
    float inv_det = (fabsf(det) < 1e-12f) ? 1.0f : (1.0f / det);
    out[0] = A * inv_det;
    out[1] = B * inv_det;
    out[2] = C * inv_det;
    out[3] = -(b * i - c * h) * inv_det;
    out[4] =  (a * i - c * g) * inv_det;
    out[5] = -(a * h - b * g) * inv_det;
    out[6] =  (b * f - c * e) * inv_det;
    out[7] = -(a * f - c * d) * inv_det;
    out[8] =  (a * e - b * d) * inv_det;
}

static GLuint samplers[8];
void shader_restore_sampler0(void) {
    if (samplers[0]) glBindSampler(0, samplers[0]);
}

static void color4(float *o, uint32_t c) { o[0] = (c >> 16 & 255) / 255.f; o[1] = (c >> 8 & 255) / 255.f; o[2] = (c & 255) / 255.f; o[3] = (c >> 24) / 255.f; }
static float rsf(uint32_t i) { float f; memcpy(&f, &dev->rs[i], 4); return f; }

void shader_bind_for_draw(int rhw, uint32_t vs, uint32_t present_mask) {
    VShader *v = vs >= VS_BASE ? vs_of(vs) : NULL;
    uint32_t *rs = dev->rs;

    static uint32_t cached_gen, cached_pmask;
    static int cached_rhw = -1;
    static Prog *cached_prog;
    Prog *p;
    if (cached_prog && cached_gen == dev->shader_key_gen && cached_rhw == rhw && cached_pmask == present_mask) {
        p = cached_prog;
    } else {
        Key k;
        memset(&k, 0, sizeof k);
        k.ffp_vs = !v || !v->has_func;
        k.vs = k.ffp_vs ? 0 : vs;
        k.ps = ps_of(dev->ps) ? dev->ps : 0;
#ifdef SH2_GLES
        k.depth_clamp = (rs[52] && !rs[168]) ? 1 : 0;
#endif
        if (k.ffp_vs) {
            k.rhw = rhw;
            k.normal = (present_mask >> 3) & 1u;
            k.diffuse = (present_mask >> 5) & 1u;
            k.specular = (present_mask >> 6) & 1u;
            k.lighting = !rhw && rs[137];
            k.normalize = rs[143];
            k.localviewer = rs[142];
            k.colorvertex = rs[141];
            k.diffsrc = rs[145]; k.specsrc = rs[146]; k.ambsrc = rs[147]; k.emissrc = rs[148];
            k.vblend = rs[151] <= 3 && ((present_mask >> 1) & 1u) ? rs[151] : 0;
            if (k.lighting)
                for (int i = 0; i < 8; i++) k.light[i] = dev->light_on[i] ? dev->light[i].type : 0;
            k.specenable = rs[29];
            k.fogmode = rs[28] && !rs[35] ? rs[140] : 0;
            if (vs < VS_BASE) {
                int ntex = (vs >> 8) & 0xF;
                static const int size[4] = {2, 3, 4, 1};
                for (int t = 0; t < 8; t++) k.tcsize[t] = t < ntex ? size[(vs >> (16 + 2 * t)) & 3] : 0;
            } else
                for (int t = 0; t < 8; t++) k.tcsize[t] = ((present_mask >> (7 + t)) & 1u) ? 4 : 0;
        }
        for (int s = 0; s < 8; s++) {
            uint32_t *t = dev->tss[s];
            Res *tex = res_of(dev->tex[s]);
            k.textype[s] = tex ? (tex->kind == RES_CUBE ? 2 : 1) : 0;
            k.ttff[s] = (t[24] & 7) | (t[24] & 256 ? 0x80 : 0);
            if (k.ffp_vs) { k.tci[s] = t[11] & 0xFFFF; k.tcgen[s] = t[11] >> 16; }
            if (k.ps) continue;
            if (t[1] == 1 || (s && !k.colorop[s - 1])) break;
            k.colorop[s] = t[1];
            k.ca[s][0] = t[2]; k.ca[s][1] = t[3]; k.ca[s][2] = t[26];
            k.alphaop[s] = t[4];
            k.aa[s][0] = t[5]; k.aa[s][1] = t[6]; k.aa[s][2] = t[27];
            k.result[s] = t[28];
        }
        if (k.ps) for (int s = 0; s < 4; s++) k.colorop[s] = 1;  /* keeps their texcoords alive in the ffp vertex stage */
        if (!k.ps) k.specenable = rs[29];
        k.alphatest = (rs[15] && rs[25] != 8 && !(rs[25] == 7 && (rs[24] & 255) == 0)) ? 1 : 0;
        k.alphafunc = k.alphatest ? rs[25] : 0;
        k.fogenable = rs[28];
        k.fogtable = rs[28] ? rs[35] : 0;

        progcache_warmup();
        p = prog_get(&k, 1);
        cached_gen = dev->shader_key_gen;
        cached_rhw = rhw;
        cached_pmask = present_mask;
        cached_prog = p;
    }
    gls_use_program(p->id);

    /* Uniforms, each only when the program does not hold the current value already. */
    int fresh = p->fresh;
    p->fresh = 0;
    float vp[4] = {dev->vp_x, dev->vp_y, dev->vp_w, dev->vp_h};
    if (fresh || p->last_vp[0] != vp[0] || p->last_vp[1] != vp[1] || p->last_vp[2] != vp[2] || p->last_vp[3] != vp[3]) {
        p->last_vp[0] = vp[0]; p->last_vp[1] = vp[1]; p->last_vp[2] = vp[2]; p->last_vp[3] = vp[3];
        glUniform2f(p->halfpix, 1.0f / dev->vp_w, -1.0f / dev->vp_h);
        if (p->vp >= 0) glUniform4fv(p->vp, 1, vp);
    }
    if (p->has_vsc_ubo || p->c >= 0) {
        static Prog *last_vsc_prog = NULL;
        static uint32_t merged_vs, merged_gen;
        if (v && v->n_consts > 0 && (merged_vs != vs || merged_gen != dev->vsc_gen)) {
            for (int j = 0; j < v->n_consts; j++) {
                int i = v->const_idx[j];
                memcpy(dev->vsc[i], v->consts[i], 16);
                if ((uint32_t)i < dev->vsc_dirty_lo) dev->vsc_dirty_lo = (uint32_t)i;
                if ((uint32_t)i + 1u > dev->vsc_dirty_hi) dev->vsc_dirty_hi = (uint32_t)i + 1u;
            }
            merged_vs = vs;
            merged_gen = ++dev->vsc_gen;
        }
        if (p->has_vsc_ubo) {
            static GLuint vsc_ubo;
            static uint32_t vsc_ubo_cap, vsc_ubo_at, vsc_ubo_stride, vsc_ubo_gen;
            static int vsc_ubo_valid;
            if (!vsc_ubo) {
                GLint align = 256;
                glGetIntegerv(GL_UNIFORM_BUFFER_OFFSET_ALIGNMENT, &align);
                if (align < 64) align = 64;
                vsc_ubo_stride = ((uint32_t)sizeof(dev->vsc) + (uint32_t)align - 1u) / (uint32_t)align * (uint32_t)align;
                vsc_ubo_cap = vsc_ubo_stride * 64u;
                if (vsc_ubo_cap < 128u * 1024u) vsc_ubo_cap = 128u * 1024u;
                glGenBuffers(1, &vsc_ubo);
                glBindBuffer(GL_UNIFORM_BUFFER, vsc_ubo);
                glBufferData(GL_UNIFORM_BUFFER, vsc_ubo_cap, NULL, GL_STREAM_DRAW);
            }
            if (!vsc_ubo_valid || vsc_ubo_gen != dev->vsc_gen) {
                vsc_ubo_valid = 1;
                vsc_ubo_gen = dev->vsc_gen;
                glBindBuffer(GL_UNIFORM_BUFFER, vsc_ubo);
                if (vsc_ubo_at + vsc_ubo_stride > vsc_ubo_cap) {
                    glBufferData(GL_UNIFORM_BUFFER, vsc_ubo_cap, NULL, GL_STREAM_DRAW);
                    vsc_ubo_at = 0;
                }
                uint32_t off = vsc_ubo_at;
                void *ptr = glMapBufferRange(GL_UNIFORM_BUFFER, off, sizeof(dev->vsc),
                                             GL_MAP_WRITE_BIT | GL_MAP_UNSYNCHRONIZED_BIT | GL_MAP_INVALIDATE_RANGE_BIT);
                if (ptr) {
                    memcpy(ptr, dev->vsc, sizeof(dev->vsc));
                    glUnmapBuffer(GL_UNIFORM_BUFFER);
                } else {
                    glBufferSubData(GL_UNIFORM_BUFFER, off, sizeof(dev->vsc), dev->vsc);
                }
                glBindBufferRange(GL_UNIFORM_BUFFER, 0, vsc_ubo, (GLintptr)off, (GLsizeiptr)sizeof(dev->vsc));
                vsc_ubo_at += vsc_ubo_stride;
                dev->vsc_dirty_lo = 96;
                dev->vsc_dirty_hi = 0;
            }
        } else if (p->vsc_gen != dev->vsc_gen) {
            if (p == last_vsc_prog && p->vsc_gen != 0 && dev->vsc_dirty_lo < dev->vsc_dirty_hi) {
                uint32_t lo = dev->vsc_dirty_lo, hi = dev->vsc_dirty_hi;
                if (hi > (uint32_t)p->c_count) hi = (uint32_t)p->c_count;
                if (lo < hi) {
                    if (p->c_contiguous)
                        glUniform4fv(p->c_loc[lo], (GLsizei)(hi - lo), &dev->vsc[lo][0]);
                    else
                        for (uint32_t i = lo; i < hi; i++)
                            if (p->c_loc[i] >= 0) glUniform4fv(p->c_loc[i], 1, &dev->vsc[i][0]);
                }
            } else {
                if (p->c_contiguous) {
                    glUniform4fv(p->c, p->c_count, &dev->vsc[0][0]);
                } else {
                    int any = 0;
                    for (int i = 0; i < p->c_count; i++)
                        if (p->c_loc[i] >= 0) { glUniform4fv(p->c_loc[i], 1, &dev->vsc[i][0]); any = 1; }
                    if (!any) glUniform4fv(p->c, p->c_count, &dev->vsc[0][0]);
                }
            }
            p->vsc_gen = dev->vsc_gen;
            last_vsc_prog = p;
            dev->vsc_dirty_lo = 96;
            dev->vsc_dirty_hi = 0;
        } else if (dev->vsc_dirty_lo >= dev->vsc_dirty_hi) {
            last_vsc_prog = p;
        }
    }
    if (p->pc >= 0 && p->pc_count > 0 && p->psc_gen != dev->psc_gen) { p->psc_gen = dev->psc_gen; glUniform4fv(p->pc, p->pc_count, &dev->psc[0][0]); }
    static uint32_t vp_v_gen, vp_p_gen;
    static int vp_valid;
    static float vp_mat[16];
    if ((p->has_ffp_xform_ubo || (p->wvp >= 0 && p->xform_gen != dev->xform_gen)) &&
        (!vp_valid || vp_v_gen != dev->view_gen || vp_p_gen != dev->proj_gen)) {
        vp_valid = 1;
        vp_v_gen = dev->view_gen;
        vp_p_gen = dev->proj_gen;
        mat_mul(vp_mat, dev->view, dev->proj);
    }
    if (p->has_ffp_xform_ubo) {
        typedef struct {
            float wvp[16];
            float wv[16];
            float viewproj[16];
            float world[4][16];
            float nm0[4], nm1[4], nm2[4];
        } FfpXformData;
        static GLuint xubo;
        static uint32_t xubo_cap, xubo_at, xubo_stride, xubo_gen;
        static uint8_t xubo_flags;
        static int xubo_valid;
        static FfpXformData xf;
        uint8_t need_f = (p->need_wv ? 1u : 0u) | (p->need_nm ? 2u : 0u) | (p->need_vpm ? 4u : 0u);
        if (!xubo) {
            GLint align = 256;
            glGetIntegerv(GL_UNIFORM_BUFFER_OFFSET_ALIGNMENT, &align);
            if (align < 64) align = 64;
            xubo_stride = ((uint32_t)sizeof(FfpXformData) + (uint32_t)align - 1u) / (uint32_t)align * (uint32_t)align;
            xubo_cap = xubo_stride * 128u;
            if (xubo_cap < 128u * 1024u) xubo_cap = 128u * 1024u;
            glGenBuffers(1, &xubo);
            glBindBuffer(GL_UNIFORM_BUFFER, xubo);
            glBufferData(GL_UNIFORM_BUFFER, xubo_cap, NULL, GL_STREAM_DRAW);
        }
        if (!xubo_valid || xubo_gen != dev->xform_gen || (need_f & ~xubo_flags) != 0) {
            int same_gen = xubo_valid && xubo_gen == dev->xform_gen;
            uint8_t prev_f = same_gen ? xubo_flags : 0u;
            uint8_t want = prev_f | need_f;
            if (!same_gen || ((want & 3u) && !(prev_f & 3u))) {
                if (want & 3u) {
                    mat_mul(xf.wv, dev->world[0], dev->view);
                    mat_mul(xf.wvp, xf.wv, dev->proj);
                } else {
                    mat_mul(xf.wvp, dev->world[0], vp_mat);
                }
            }
            if ((want & 2u) && !(prev_f & 2u)) {
                float nm[9];
                normal_matrix(nm, xf.wv);
                xf.nm0[0] = nm[0]; xf.nm0[1] = nm[1]; xf.nm0[2] = nm[2]; xf.nm0[3] = 0.0f;
                xf.nm1[0] = nm[3]; xf.nm1[1] = nm[4]; xf.nm1[2] = nm[5]; xf.nm1[3] = 0.0f;
                xf.nm2[0] = nm[6]; xf.nm2[1] = nm[7]; xf.nm2[2] = nm[8]; xf.nm2[3] = 0.0f;
            }
            if ((want & 4u) && !(prev_f & 4u)) {
                memcpy(xf.viewproj, vp_mat, 64);
                memcpy(xf.world, dev->world, 256);
            }
            xubo_valid = 1;
            xubo_gen = dev->xform_gen;
            xubo_flags = want;
            glBindBuffer(GL_UNIFORM_BUFFER, xubo);
            if (xubo_at + xubo_stride > xubo_cap) {
                glBufferData(GL_UNIFORM_BUFFER, xubo_cap, NULL, GL_STREAM_DRAW);
                xubo_at = 0;
            }
            uint32_t off = xubo_at;
            void *ptr = glMapBufferRange(GL_UNIFORM_BUFFER, off, sizeof(xf),
                                         GL_MAP_WRITE_BIT | GL_MAP_UNSYNCHRONIZED_BIT | GL_MAP_INVALIDATE_RANGE_BIT);
            if (ptr) {
                memcpy(ptr, &xf, sizeof(xf));
                glUnmapBuffer(GL_UNIFORM_BUFFER);
            } else {
                glBufferSubData(GL_UNIFORM_BUFFER, off, sizeof(xf), &xf);
            }
            glBindBufferRange(GL_UNIFORM_BUFFER, 2, xubo, (GLintptr)off, (GLsizeiptr)sizeof(xf));
            xubo_at += xubo_stride;
        }
    } else if (p->wvp >= 0 && p->xform_gen != dev->xform_gen) {
        p->xform_gen = dev->xform_gen;
        /* Lazy shared products: skip wv/vpm/normal_matrix when the active shader doesn't need them. */
        static uint32_t wv_gen, wvp_gen, nm_gen;
        static float wv[16], wvp[16], nm[9];
        if (wv_gen != dev->xform_gen && (p->wv >= 0 || p->need_nm)) {
            wv_gen = dev->xform_gen;
            mat_mul(wv, dev->world[0], dev->view);
        }
        if (wvp_gen != dev->xform_gen && p->wvp >= 0) {
            wvp_gen = dev->xform_gen;
            if (wv_gen == dev->xform_gen) mat_mul(wvp, wv, dev->proj);
            else mat_mul(wvp, dev->world[0], vp_mat);
        }
        if (nm_gen != dev->xform_gen && p->normalm >= 0) {
            nm_gen = dev->xform_gen;
            normal_matrix(nm, wv);
        }
        glUniformMatrix4fv(p->wvp, 1, GL_FALSE, wvp);
        if (p->wv >= 0) glUniformMatrix4fv(p->wv, 1, GL_FALSE, wv);
        if (p->viewproj >= 0) glUniformMatrix4fv(p->viewproj, 1, GL_FALSE, vp_mat);
        if (p->world >= 0) {
            int nw = p->key.vblend + 1;
            if (nw > 4) nw = 4;
            glUniformMatrix4fv(p->world, nw, GL_FALSE, &dev->world[0][0]);
        }
        if (p->normalm >= 0) glUniformMatrix3fv(p->normalm, 1, GL_FALSE, nm);
    }
    if (p->texm >= 0 && p->texm_count > 0 && p->texm_gen != dev->texm_gen) {
        p->texm_gen = dev->texm_gen;
        glUniformMatrix4fv(p->texm, p->texm_count, GL_FALSE, &dev->texm[0][0]);
    }
    if (p->has_ffp_light_ubo) {
        typedef struct {
            float mat[4][4];
            float ambient[4];
            float lt_dif[8][4];
            float lt_spe[8][4];
            float lt_amb[8][4];
            float lt_pos[8][4];
            float lt_dir[8][4];
            float lt_att[8][4];
            float lt_spot[8][4];
        } FfpLightData;
        static GLuint lubo;
        static uint32_t lubo_cap, lubo_at, lubo_stride, lubo_mat_gen, lubo_view_gen;
        static int lubo_valid;
        static FfpLightData ld;
        if (!lubo) {
            GLint align = 256;
            glGetIntegerv(GL_UNIFORM_BUFFER_OFFSET_ALIGNMENT, &align);
            if (align < 64) align = 64;
            lubo_stride = ((uint32_t)sizeof(FfpLightData) + (uint32_t)align - 1u) / (uint32_t)align * (uint32_t)align;
            lubo_cap = lubo_stride * 64u;
            if (lubo_cap < 128u * 1024u) lubo_cap = 128u * 1024u;
            glGenBuffers(1, &lubo);
            glBindBuffer(GL_UNIFORM_BUFFER, lubo);
            glBufferData(GL_UNIFORM_BUFFER, lubo_cap, NULL, GL_STREAM_DRAW);
        }
        if (!lubo_valid || lubo_mat_gen != dev->mat_gen || lubo_view_gen != dev->view_gen) {
            lubo_valid = 1;
            lubo_mat_gen = dev->mat_gen;
            lubo_view_gen = dev->view_gen;
            memcpy(ld.mat, dev->material, 64);
            color4(ld.ambient, rs[139]);
            ld.ambient[3] = dev->material[16];
            const float *V = dev->view;
#if defined(__aarch64__) || defined(_M_ARM64)
            float32x4_t v0 = vld1q_f32(V);
            float32x4_t v1 = vld1q_f32(V + 4);
            float32x4_t v2 = vld1q_f32(V + 8);
            float32x4_t v3 = vld1q_f32(V + 12);
#endif
            for (int i = 0; i < 8; i++) {
                if (!dev->light_on[i]) continue;
                Light *l = &dev->light[i];
                memcpy(ld.lt_dif[i], l->diffuse, 16);
                memcpy(ld.lt_spe[i], l->specular, 16);
                memcpy(ld.lt_amb[i], l->ambient, 16);
#if defined(__aarch64__) || defined(_M_ARM64)
                float32x4_t vp = vfmaq_n_f32(vfmaq_n_f32(vfmaq_n_f32(v3, v0, l->pos[0]), v1, l->pos[1]), v2, l->pos[2]);
                vst1q_f32(ld.lt_pos[i], vp);
                ld.lt_pos[i][3] = 0.0f;
                float32x4_t vd = vfmaq_n_f32(vfmaq_n_f32(vmulq_n_f32(v0, l->dir[0]), v1, l->dir[1]), v2, l->dir[2]);
                vst1q_f32(ld.lt_dir[i], vd);
                ld.lt_dir[i][3] = 0.0f;
                float dl2 = ld.lt_dir[i][0] * ld.lt_dir[i][0] + ld.lt_dir[i][1] * ld.lt_dir[i][1] + ld.lt_dir[i][2] * ld.lt_dir[i][2];
                if (dl2 > 0.0f) {
                    vd = vmulq_n_f32(vd, 1.0f / sqrtf(dl2));
                    vst1q_f32(ld.lt_dir[i], vd);
                    ld.lt_dir[i][3] = 0.0f;
                }
#else
                for (int c = 0; c < 3; c++) {
                    ld.lt_pos[i][c] = l->pos[0] * V[c] + l->pos[1] * V[4 + c] + l->pos[2] * V[8 + c] + V[12 + c];
                    ld.lt_dir[i][c] = l->dir[0] * V[c] + l->dir[1] * V[4 + c] + l->dir[2] * V[8 + c];
                }
                float dl = sqrtf(ld.lt_dir[i][0] * ld.lt_dir[i][0] + ld.lt_dir[i][1] * ld.lt_dir[i][1] + ld.lt_dir[i][2] * ld.lt_dir[i][2]);
                if (dl > 0) for (int c = 0; c < 3; c++) ld.lt_dir[i][c] /= dl;
                ld.lt_pos[i][3] = ld.lt_dir[i][3] = 0.0f;
#endif
                ld.lt_att[i][0] = l->att0; ld.lt_att[i][1] = l->att1; ld.lt_att[i][2] = l->att2; ld.lt_att[i][3] = l->range > 0 ? l->range : 1e30f;
                ld.lt_spot[i][0] = l->cos_half_theta; ld.lt_spot[i][1] = l->cos_half_phi; ld.lt_spot[i][2] = l->falloff; ld.lt_spot[i][3] = 0.0f;
            }
            glBindBuffer(GL_UNIFORM_BUFFER, lubo);
            if (lubo_at + lubo_stride > lubo_cap) {
                glBufferData(GL_UNIFORM_BUFFER, lubo_cap, NULL, GL_STREAM_DRAW);
                lubo_at = 0;
            }
            uint32_t off = lubo_at;
            void *ptr = glMapBufferRange(GL_UNIFORM_BUFFER, off, sizeof(ld),
                                         GL_MAP_WRITE_BIT | GL_MAP_UNSYNCHRONIZED_BIT | GL_MAP_INVALIDATE_RANGE_BIT);
            if (ptr) {
                memcpy(ptr, &ld, sizeof(ld));
                glUnmapBuffer(GL_UNIFORM_BUFFER);
            } else {
                glBufferSubData(GL_UNIFORM_BUFFER, off, sizeof(ld), &ld);
            }
            glBindBufferRange(GL_UNIFORM_BUFFER, 1, lubo, (GLintptr)off, (GLsizeiptr)sizeof(ld));
            lubo_at += lubo_stride;
        }
    } else if (p->mat >= 0 && (p->mat_gen != dev->mat_gen || p->mat_xform_gen != dev->view_gen)) {
        p->mat_gen = dev->mat_gen;
        p->mat_xform_gen = dev->view_gen;
        glUniform4fv(p->mat, 4, dev->material);
        if (p->power >= 0) glUniform1f(p->power, dev->material[16]);
        static uint32_t l_mat_gen, l_view_gen;
        static float amb[4], dif[8][4], spe[8][4], ambl[8][4], pos[8][4], dir[8][4], att[8][4], spot[8][4];
        static int l_max;
        if (l_mat_gen != dev->mat_gen || l_view_gen != dev->view_gen) {
            l_mat_gen = dev->mat_gen;
            l_view_gen = dev->view_gen;
            color4(amb, rs[139]);
            const float *V = dev->view;
            l_max = 0;
#if defined(__aarch64__) || defined(_M_ARM64)
            float32x4_t v0 = vld1q_f32(V);
            float32x4_t v1 = vld1q_f32(V + 4);
            float32x4_t v2 = vld1q_f32(V + 8);
            float32x4_t v3 = vld1q_f32(V + 12);
#endif
            for (int i = 0; i < 8; i++) {
                if (!dev->light_on[i]) continue;
                l_max = i + 1;
                Light *l = &dev->light[i];
                memcpy(dif[i], l->diffuse, 16); memcpy(spe[i], l->specular, 16); memcpy(ambl[i], l->ambient, 16);
#if defined(__aarch64__) || defined(_M_ARM64)
                float32x4_t vp = vfmaq_n_f32(vfmaq_n_f32(vfmaq_n_f32(v3, v0, l->pos[0]), v1, l->pos[1]), v2, l->pos[2]);
                vst1q_f32(pos[i], vp);
                pos[i][3] = 0.0f;
                float32x4_t vd = vfmaq_n_f32(vfmaq_n_f32(vmulq_n_f32(v0, l->dir[0]), v1, l->dir[1]), v2, l->dir[2]);
                vst1q_f32(dir[i], vd);
                dir[i][3] = 0.0f;
                float dl2 = dir[i][0] * dir[i][0] + dir[i][1] * dir[i][1] + dir[i][2] * dir[i][2];
                if (dl2 > 0.0f) {
                    vd = vmulq_n_f32(vd, 1.0f / sqrtf(dl2));
                    vst1q_f32(dir[i], vd);
                    dir[i][3] = 0.0f;
                }
#else
                for (int c = 0; c < 3; c++) {
                    pos[i][c] = l->pos[0] * V[c] + l->pos[1] * V[4 + c] + l->pos[2] * V[8 + c] + V[12 + c];
                    dir[i][c] = l->dir[0] * V[c] + l->dir[1] * V[4 + c] + l->dir[2] * V[8 + c];
                }
                float dl = sqrtf(dir[i][0] * dir[i][0] + dir[i][1] * dir[i][1] + dir[i][2] * dir[i][2]);
                if (dl > 0) for (int c = 0; c < 3; c++) dir[i][c] /= dl;
                pos[i][3] = dir[i][3] = 0;
#endif
                att[i][0] = l->att0; att[i][1] = l->att1; att[i][2] = l->att2; att[i][3] = l->range > 0 ? l->range : 1e30f;
                spot[i][0] = l->cos_half_theta; spot[i][1] = l->cos_half_phi; spot[i][2] = l->falloff; spot[i][3] = 0;
            }
        }
        if (p->amb >= 0) glUniform4fv(p->amb, 1, amb);
        if (l_max > 0) {
            if (p->ltcol >= 0) glUniform4fv(p->ltcol, l_max, &dif[0][0]);
            if (p->ltspec >= 0) glUniform4fv(p->ltspec, l_max, &spe[0][0]);
            if (p->ltamb >= 0) glUniform4fv(p->ltamb, l_max, &ambl[0][0]);
            if (p->ltpos >= 0) glUniform4fv(p->ltpos, l_max, &pos[0][0]);
            if (p->ltdir >= 0) glUniform4fv(p->ltdir, l_max, &dir[0][0]);
            if (p->ltatt >= 0) glUniform4fv(p->ltatt, l_max, &att[0][0]);
            if (p->ltspot >= 0) glUniform4fv(p->ltspot, l_max, &spot[0][0]);
        }
    }
    float c4[4];
    if (p->tfactor >= 0 && (fresh || p->last_tfactor != rs[60])) {
        p->last_tfactor = rs[60];
        color4(c4, rs[60]);
        glUniform4fv(p->tfactor, 1, c4);
    }
    if (p->fogcolor >= 0 && (fresh || p->last_fogcolor != rs[34])) {
        p->last_fogcolor = rs[34];
        color4(c4, rs[34]);
        glUniform4fv(p->fogcolor, 1, c4);
    }
    if (p->fogparams >= 0) {
        uint32_t *rfog = &rs[36];
        uint32_t *lfog = (uint32_t *)p->last_fog;
        if (fresh || lfog[0] != rfog[0] || lfog[1] != rfog[1] || lfog[2] != rfog[2]) {
            lfog[0] = rfog[0]; lfog[1] = rfog[1]; lfog[2] = rfog[2];
            float f_start = rsf(36), f_end = rsf(37), f_dens = rsf(38);
            float f_span = f_end - f_start;
            float inv_span = (f_span > 1e-6f) ? (1.0f / f_span) : 1e6f;
            float fp[4] = {f_dens * 1.2011224087864498f, f_end, f_dens * 1.4426950408889634f, inv_span};
            glUniform4fv(p->fogparams, 1, fp);
        }
    }
    if (p->alpharef >= 0 && (fresh || p->last_alpharef != (rs[24] & 255))) {
        uint32_t ref = rs[24] & 255;
        p->last_alpharef = ref;
        float av;
        if (p->key.alphafunc == 2 || p->key.alphafunc == 7) av = ((float)ref - 0.5f) / 255.0f;
        else if (p->key.alphafunc == 4 || p->key.alphafunc == 5) av = ((float)ref + 0.5f) / 255.0f;
        else av = (float)ref;
        glUniform1f(p->alpharef, av);
    }

    /* Samplers follow the texture stage states; each is bound to its unit once and changed when they do. */
    static uint32_t last[8][7];  /* wrap s, t, r, mag, min, mip, border color */
    if (!samplers[0]) {
        glGenSamplers(8, samplers);
        memset(last, 0xFF, sizeof last);
        for (int s = 0; s < 8; s++) glBindSampler(s, samplers[s]);
    }
    static uint32_t last_tss_gen;
    if (last_tss_gen == dev->tss_gen) return;
    last_tss_gen = dev->tss_gen;
    for (int s = 0; s < 8; s++) {
        uint32_t *t = dev->tss[s], cur[7] = {t[13], t[14], t[25], t[16], t[17], t[18], t[15]};
        if (!memcmp(last[s], cur, sizeof cur)) continue;
        static const GLint wrap[6] = {GL_REPEAT, GL_REPEAT, GL_MIRRORED_REPEAT, GL_CLAMP_TO_EDGE, GL_CLAMP_TO_BORDER, GL_MIRROR_CLAMP_TO_EDGE};
#ifdef SH2_GLES
        /* ES < 3.2 has no border clamp or mirror-clamp wrap modes: substitute the closest
         * available mode (border -> edge, mirror-once -> mirrored repeat). */
        GLint ws = wrap[t[13] < 6 ? t[13] : 1], wt = wrap[t[14] < 6 ? t[14] : 1], wr = wrap[t[25] < 6 ? t[25] : 1];
        if (sh2_gl_es < 32) {
            if (ws == GL_CLAMP_TO_BORDER) ws = GL_CLAMP_TO_EDGE;
            if (ws == GL_MIRROR_CLAMP_TO_EDGE) ws = GL_MIRRORED_REPEAT;
            if (wt == GL_CLAMP_TO_BORDER) wt = GL_CLAMP_TO_EDGE;
            if (wt == GL_MIRROR_CLAMP_TO_EDGE) wt = GL_MIRRORED_REPEAT;
            if (wr == GL_CLAMP_TO_BORDER) wr = GL_CLAMP_TO_EDGE;
            if (wr == GL_MIRROR_CLAMP_TO_EDGE) wr = GL_MIRRORED_REPEAT;
        }
        if (last[s][0] != cur[0]) glSamplerParameteri(samplers[s], GL_TEXTURE_WRAP_S, ws);
        if (last[s][1] != cur[1]) glSamplerParameteri(samplers[s], GL_TEXTURE_WRAP_T, wt);
        if (last[s][2] != cur[2]) glSamplerParameteri(samplers[s], GL_TEXTURE_WRAP_R, wr);
#else
        if (last[s][0] != cur[0]) glSamplerParameteri(samplers[s], GL_TEXTURE_WRAP_S, wrap[t[13] < 6 ? t[13] : 1]);
        if (last[s][1] != cur[1]) glSamplerParameteri(samplers[s], GL_TEXTURE_WRAP_T, wrap[t[14] < 6 ? t[14] : 1]);
        if (last[s][2] != cur[2]) glSamplerParameteri(samplers[s], GL_TEXTURE_WRAP_R, wrap[t[25] < 6 ? t[25] : 1]);
#endif
        int lin_mag = t[16] >= 2, lin_min = t[17] >= 2, mip = t[18];
        if (last[s][3] != cur[3]) glSamplerParameteri(samplers[s], GL_TEXTURE_MAG_FILTER, lin_mag ? GL_LINEAR : GL_NEAREST);
        if (last[s][4] != cur[4] || last[s][5] != cur[5]) {
#ifdef SH2_GLES
            /* Mali-G31: trilinear (LINEAR_MIPMAP_LINEAR) doubles texture filter cost vs LINEAR_MIPMAP_NEAREST. */
            GLint minf = mip == 0 ? (lin_min ? GL_LINEAR : GL_NEAREST)
                                  : (lin_min ? GL_LINEAR_MIPMAP_NEAREST : GL_NEAREST_MIPMAP_NEAREST);
#else
            GLint minf = mip == 0 ? (lin_min ? GL_LINEAR : GL_NEAREST)
                       : mip == 1 ? (lin_min ? GL_LINEAR_MIPMAP_NEAREST : GL_NEAREST_MIPMAP_NEAREST)
                                  : (lin_min ? GL_LINEAR_MIPMAP_LINEAR : GL_NEAREST_MIPMAP_LINEAR);
#endif
            glSamplerParameteri(samplers[s], GL_TEXTURE_MIN_FILTER, minf);
        }
        if (last[s][6] != cur[6]) {
            float bc[4];
            color4(bc, t[15]);
#ifdef SH2_GLES
            /* GL_TEXTURE_BORDER_COLOR is ES 3.2-only; on earlier contexts the border color
             * is meaningless anyway (CLAMP_TO_BORDER is substituted away above). */
            if (sh2_gl_es >= 32) glSamplerParameterfv(samplers[s], GL_TEXTURE_BORDER_COLOR, bc);
#else
            glSamplerParameterfv(samplers[s], GL_TEXTURE_BORDER_COLOR, bc);
#endif
        }
        memcpy(last[s], cur, sizeof cur);
    }
}
