/* Before the game: the warning screen (assets/splash.png), then a launcher with Play and Options, where Options
 * edits sh2e.ini. The images are built into the binary. Drawn on the CPU into a 1280x720 canvas that is blitted to
 * the window, so it needs no shaders and leaves the game a fresh GL state. */
#include "d3d8.h"
#include <SDL2/SDL.h>
#include <libavcodec/avcodec.h>
#include <libswscale/swscale.h>
#include <libavutil/sha.h>
#include <math.h>
#include <unistd.h>

#define SH2_PORT_VERSION "v1.0.3"
#define SH2_GITHUB_API "https://api.github.com/repos/brandondiazespinoza/sh2-nx-for-r36-linux-ARM64/releases/latest"
#define FADE_MS 700  /* every screen fades in and out */
#define CW_MAX 1280
#define CH 720
static int canvas_w = CW_MAX;
#define CW canvas_w

#define ASSET(name, path) \
    __asm__(".section .rodata\n.balign 16\n.global " #name "_png\n" #name "_png:\n.incbin \"" SRC_DIR "/" path "\"\n" \
            ".global " #name "_png_end\n" #name "_png_end:\n.previous"); \
    extern const uint8_t name##_png[], name##_png_end[];
ASSET(splash, "assets/splash.png")
ASSET(logo, "docs/banner.png")  /* the README's */
ASSET(font, "assets/font.png")  /* tools/font_atlas.py: ASCII 32-126, 16x6 cells of 40x80, baseline at 60, 36 px advance */

/* ---- the game's menu sounds: entries of the effect table at 0x8A67DC (offsets into data/sound/sddata.bin) ---- */

#define SFX_TABLE 0x008A67DCu
enum { SND_CURSOR, SND_OK };
static SDL_AudioDeviceID snd_dev;
static struct { Uint8 *pcm; Uint32 len; } snd[2];

/* One RIFF of a sound bank, scaled by gain; with want_bytes, only if its sample data is that long. */
static int load_riff(FILE *f, uint32_t off, uint32_t want_bytes, float gain, SDL_AudioSpec *spec, int i) {
    uint8_t hdr[8], *riff;
    uint32_t n;
    if (!f || fseek(f, off, SEEK_SET) || fread(hdr, 1, 8, f) != 8 || memcmp(hdr, "RIFF", 4)) return 0;
    memcpy(&n, hdr + 4, 4);
    if (n > (1u << 20) || !(riff = malloc(n + 8))) return 0;
    memcpy(riff, hdr, 8);
    int ok = fread(riff + 8, 1, n, f) == n && SDL_LoadWAV_RW(SDL_RWFromConstMem(riff, n + 8), 1, spec, &snd[i].pcm, &snd[i].len);
    free(riff);
    if (ok && ((want_bytes && snd[i].len != want_bytes) || spec->format != AUDIO_S16LSB)) {
        SDL_FreeWAV(snd[i].pcm);
        snd[i].pcm = NULL;
        ok = 0;
    }
    for (Uint32 k = 0; ok && k < snd[i].len / 2; k++) ((int16_t *)snd[i].pcm)[k] = (int16_t)(((int16_t *)snd[i].pcm)[k] * gain);
    return ok;
}

static void sound_init(void) {
    /* What the title menu plays on a move and a choice: effect table entries 292 and 295, which are RIFFs 291
     * and 294 of the Enhanced Edition bank (48 kHz) at these offsets, if it is that version of the pack. */
    static const struct { int id; uint32_t ee_off, ee_bytes; } fx[2] = {{292, 47286718, 85286}, {295, 47632428, 102356}};
    /* the game's level: sound effect volume 12 (-1.98 dB), head-relative 3D at the listener (0.707 a side) */
    const float gain = 0.796f * 0.707f;
    SDL_AudioSpec spec;
    FILE *f = fopen("sh2e/sound/sddata.bin", "rb");
    int n = 0;
    for (int i = 0; i < 2; i++) n += load_riff(f, fx[i].ee_off, fx[i].ee_bytes, gain, &spec, i);
    if (f) fclose(f);
    if (n < 2) {  /* the original bank (16 kHz): its offsets are in the exe's table */
        for (int i = 0; i < 2; i++) { SDL_FreeWAV(snd[i].pcm); snd[i].pcm = NULL; }
        f = fopen("data/sound/sddata.bin", "rb");
        for (int i = 0; i < 2; i++) load_riff(f, MEM32(SFX_TABLE + 4 * fx[i].id), 0, gain, &spec, i);
        if (f) fclose(f);
    }
    if (!snd[SND_CURSOR].pcm || !snd[SND_OK].pcm) { rt_log("launcher: no menu sounds in sddata.bin"); return; }
    if ((snd_dev = SDL_OpenAudioDevice(NULL, 0, &spec, NULL, 0))) SDL_PauseAudioDevice(snd_dev, 0);  /* one format: same bank */
    else rt_log("launcher: audio: %s", SDL_GetError());
}

static void sound(int i) {
    if (!snd_dev) return;
    SDL_ClearQueuedAudio(snd_dev);
    SDL_QueueAudio(snd_dev, snd[i].pcm, snd[i].len);
}

static void sound_close(void) {
    for (Uint64 t0 = SDL_GetTicks64(); snd_dev && SDL_GetQueuedAudioSize(snd_dev) && SDL_GetTicks64() - t0 < 1000;) SDL_Delay(10);
    if (snd_dev) SDL_CloseAudioDevice(snd_dev);
    for (int i = 0; i < 2; i++) SDL_FreeWAV(snd[i].pcm);
}

/* Decodes a PNG to RGBA rows; NULL if it can't. */
static uint32_t *decode(const uint8_t *png, const uint8_t *end, int *w, int *h) {
    int n = (int)(end - png);
    uint8_t *buf = calloc(1, n + AV_INPUT_BUFFER_PADDING_SIZE), *px = NULL;
    const AVCodec *codec = avcodec_find_decoder(AV_CODEC_ID_PNG);
    AVCodecContext *ctx = codec ? avcodec_alloc_context3(codec) : NULL;
    AVPacket *pkt = av_packet_alloc();
    AVFrame *fr = av_frame_alloc();
    if (buf && ctx && pkt && fr && avcodec_open2(ctx, codec, NULL) == 0) {
        memcpy(buf, png, n);
        pkt->data = buf;
        pkt->size = n;
        if (avcodec_send_packet(ctx, pkt) == 0 && avcodec_receive_frame(ctx, fr) == 0) {
            *w = fr->width;
            *h = fr->height;
            struct SwsContext *sws = sws_getContext(*w, *h, fr->format, *w, *h, AV_PIX_FMT_RGBA, SWS_POINT, NULL, NULL, NULL);
            if (sws && (px = malloc((size_t)*w * *h * 4))) {
                int stride = *w * 4;
                sws_scale(sws, (const uint8_t *const *)fr->data, fr->linesize, 0, *h, &px, &stride);
            }
            sws_freeContext(sws);
        }
    }
    av_frame_free(&fr);
    av_packet_free(&pkt);
    avcodec_free_context(&ctx);
    free(buf);
    return (uint32_t *)px;
}

static GLuint tex, fbo;
static int tex_w, tex_h;

/* Uploads w x h RGBA rows (row 0 at the top) and shows them letterboxed. */
static void present(const uint32_t *px, int w, int h) {
    if (w != tex_w || h != tex_h) {
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, w, h, 0, GL_RGBA, GL_UNSIGNED_BYTE, px);
        tex_w = w;
        tex_h = h;
    } else
        glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, w, h, GL_RGBA, GL_UNSIGNED_BYTE, px);
    int ww, wh;
    SDL_GL_GetDrawableSize(rt_window, &ww, &wh);
    glClear(GL_COLOR_BUFFER_BIT);
    /* the texture's row 0 is the image's top, the window's row 0 its bottom */
    float s = fminf((float)ww / w, (float)wh / h);
    int dw = w * s, dh = h * s, dx = (ww - dw) / 2, dy = (wh - dh) / 2;
    glBlitFramebuffer(0, 0, w, h, dx, dy + dh, dx + dw, dy, GL_COLOR_BUFFER_BIT, GL_LINEAR);
    SDL_GL_SwapWindow(rt_window);
}

/* ---- the canvas ---- */

static uint32_t canvas[CW_MAX * CH];
static uint32_t *font_px;
static int font_w;

static uint32_t rgb(int r, int g, int b) { return 0xFF000000u | b << 16 | g << 8 | r; }  /* RGBA bytes */

/* Text at x (left edge) and baseline y; size = glyph height in px (80 = the atlas'), sampled bilinearly. */
static int text(int x, int y, int size, uint32_t color, const char *s) {
    float k = size / 80.0f;
    int adv = (int)(36 * k + 0.5f), cw = (int)(40 * k + 0.5f), ch = size, top = y - (int)(60 * k);
    for (; *s; s++, x += adv) {
        int c = (unsigned char)*s - 32;
        if (c <= 0 || c >= 95 || !font_px) continue;
        int gx = c % 16 * 40, gy = c / 16 * 80;
        for (int py = 0; py < ch; py++) {
            int oy = top + py;
            if (oy < 0 || oy >= CH) continue;
            float fy = (py + 0.5f) / k - 0.5f;
            int y0 = (int)fy;
            float ty = fy - y0;
            if (y0 < 0) y0 = 0, ty = 0;
            if (y0 >= 79) y0 = 78, ty = 1;
            for (int px = 0; px < cw; px++) {
                int ox = x + px;
                if (ox < 0 || ox >= CW) continue;
                float fx = (px + 0.5f) / k - 0.5f;
                int x0 = (int)fx;
                float tx = fx - x0;
                if (x0 < 0) x0 = 0, tx = 0;
                if (x0 >= 39) x0 = 38, tx = 1;
                const uint32_t *r0 = font_px + (size_t)(gy + y0) * font_w + gx + x0, *r1 = r0 + font_w;
                float a = ((r0[0] >> 24) * (1 - tx) + (r0[1] >> 24) * tx) * (1 - ty) +
                          ((r1[0] >> 24) * (1 - tx) + (r1[1] >> 24) * tx) * ty;
                if (a < 1) continue;
                uint32_t *d = &canvas[oy * CW + ox], o = 0xFF000000u;
                for (int sh = 0; sh < 24; sh += 8) {
                    float v = ((*d >> sh) & 0xFF) + (((color >> sh) & 0xFF) - (float)((*d >> sh) & 0xFF)) * a / 255;
                    o |= (uint32_t)v << sh;
                }
                *d = o;
            }
        }
    }
    return x;
}
/* An RGBA image scaled bilinearly into the canvas rect x, y, dw, dh, blended by its alpha. */
static void image(const uint32_t *img, int w, int h, int x, int y, int dw, int dh) {
    for (int py = 0; py < dh; py++) {
        float fy = (py + 0.5f) * h / dh - 0.5f;
        int y0 = fy < 0 ? 0 : (int)fy, y1 = y0 + 1 < h ? y0 + 1 : y0;
        float ty = fy < 0 ? 0 : fy - y0;
        for (int px = 0; px < dw; px++) {
            float fx = (px + 0.5f) * w / dw - 0.5f;
            int x0 = fx < 0 ? 0 : (int)fx, x1 = x0 + 1 < w ? x0 + 1 : x0;
            float tx = fx < 0 ? 0 : fx - x0;
            const uint32_t q[4] = {img[y0 * w + x0], img[y0 * w + x1], img[y1 * w + x0], img[y1 * w + x1]};
            float k[4] = {(1 - tx) * (1 - ty), tx * (1 - ty), (1 - tx) * ty, tx * ty}, a = 0, c[3] = {0};
            for (int i = 0; i < 4; i++) {
                float qa = (q[i] >> 24) * k[i];
                a += qa;
                for (int j = 0; j < 3; j++) c[j] += ((q[i] >> 8 * j) & 0xFF) * qa;
            }
            if (a < 1) continue;
            uint32_t *d = &canvas[(y + py) * CW + x + px], o = 0xFF000000u;
            for (int j = 0; j < 3; j++) {
                float dv = (*d >> 8 * j) & 0xFF;
                o |= (uint32_t)(dv + (c[j] / a - dv) * a / 255) << 8 * j;
            }
            *d = o;
        }
    }
}

static int text_w(int size, const char *s) { return (int)strlen(s) * (int)(36 * size / 80.0f + 0.5f); }
static void text_c(int y, int size, uint32_t color, const char *s) { text((CW - text_w(size, s)) / 2, y, size, color, s); }

/* ---- sh2e.ini ---- */

typedef struct {
    const char *label, *key;
    const char *vals[12], *names[12];  /* NULL-terminated; vals[def] is what the game uses without the key */
    int def, cur, was;
    int is_env;                      /* 0 = sh2e.ini, 1 = ../env.txt + setenv */
    int hidden;                      /* 1 = developer option hidden from menu */
    char other[32];  /* a value the file has that the list doesn't: shown until changed */
} Opt;

static Opt opts[] = {
    {"Quick Preset",        "SH2_PRESET",        {"custom", "r36s", "mid", "high"},  {"Custom", "R36S", "RG35XX Family", "High-End Device"}, 1, 1, 1, 1, 0},
    {"Resolution",          "resolution",        {"512x384", "544x408", "640x480", "960x720", "480x320", "720x480", "640x360", "960x540", "1280x720"}, {"512x384 (4:3)", "544x408 (4:3 PS2)", "640x480 (Native)", "960x720 (4:3)", "480x320 (3:2)", "720x480 (3:2)", "640x360 (16:9)", "960x540 (16:9)", "1280x720 (16:9)"}, 1, 1, 1, 0, 0},
    {"Language",            "DX_CONFIG_LANGUAGE",{"1", "5", "2", "3", "4", "0"},       {"English", "Spanish", "French", "German", "Italian", "Japanese"}, 0, 0, 0, 2, 0},
    {"Framerate",           "SH2_60FPS",         {"", "1"},                          {"30 FPS", "60 FPS"},                                 0, 0, 0, 1, 0},
    {"Anti-Aliasing",       "SH2_FXAA",          {"", "1"},                          {"Off", "FXAA"},                                    0, 0, 0, 1, 0},
    {"PS2 Soft Shadows",    "SH2_PS2_SHADOWS",   {"", "1"},                          {"Off", "On"},                                      0, 0, 0, 1, 1},
    {"PS2 Cool Tint",       "SH2_PS2_TINT",      {"1", "0"},                         {"On", "Off"},                                      0, 0, 0, 1, 0},
    {"Controls",            "SH2_PAD_STANDARD",  {"0", "1"},                         {"Classic", "Standard"},                            1, 1, 1, 1, 0},
    {"Audio Mode",          "SH2_MONO",          {"0", "1"},                         {"Stereo", "Mono"},                                 1, 1, 1, 1, 0},
    {"Camera Mod",          "SH2_CAM_MOD",       {"", "ots"},                        {"Off", "OTS (3rd)"},                             0, 0, 0, 1, 0},
    {"Modern Controls",     "SH2_MODERN_CAM",    {"", "1"},                          {"Off", "On"},                                      0, 0, 0, 1, 1},
    {"Camera Sens.",        "SH2_CAM_SENS",      {"0.6", "1.0", "1.4", "1.8", "2.2"}, {"Low (0.6x)", "Normal (1.0x)", "Medium (1.4x)", "High (1.8x)", "Max (2.2x)"}, 3, 3, 3, 1, 1},
    {"Health Cross",        "SH2_DISABLE_RED_CROSS", {"", "1"},                      {"On", "Off"},                                      0, 0, 0, 1, 0},
    {"Infinite Sprint",     "SH2_INF_STAMINA",   {"", "1"},                          {"Off", "On"},                                      0, 0, 0, 1, 1},
    {"Tourist Mode",        "SH2_STORY_MODE",    {"", "1"},                          {"Off", "On"},                                      0, 0, 0, 1, 0},
    {"Permadeath",          "SH2_PERMADEATH",    {"", "1"},                          {"Off", "On"},                                      0, 0, 0, 1, 1},
    {"ETC2 Textures",       "SH2_NOETC2",        {"", "1"},                          {"On (Fast)", "Off"},                               0, 0, 0, 1, 1},
    {"Perf Stats",          "SH2_STATS",         {"", "1"},                          {"Off", "On"},                                      0, 0, 0, 1, 1},
    {"Skip Launcher",       "SH2_SKIP_LAUNCHER", {"", "1"},                          {"Off", "On"},                                      0, 0, 0, 1, 0},
    {"Screenshots",         "SH2_SHOT_HOTKEY",   {"1", "0"},                         {"On (Sel+R1)", "Off"},                             0, 0, 0, 1, 1},
    {"Movies",              "movie",             {"0", "1"},                         {"Original", "Enhanced (1080p60)"},                 0, 0, 0, 0, 1},
    {"EE Pic",              "pic",               {"0", "1"},                         {"Off", "On"},                                      0, 0, 0, 0, 1},
    {"EE Menu",             "menu",              {"0", "1"},                         {"Off", "On"},                                      1, 1, 1, 0, 1},
    {"EE BG",               "bg",                {"0", "1"},                         {"Off", "On"},                                      1, 1, 1, 0, 1},
    {"EE BG2",              "bg2",               {"0", "1"},                         {"Off", "On"},                                      1, 1, 1, 0, 1},
    {"EE Chr",              "chr",               {"0", "1"},                         {"Off", "On"},                                      1, 1, 1, 0, 1},
    {"EE Chr2",             "chr2",              {"0", "1"},                         {"Off", "On"},                                      1, 1, 1, 0, 1},
    {"EE Etc",              "etc",               {"0", "1"},                         {"Off", "On"},                                      1, 1, 1, 0, 1},
    {"Game threads",        "cores",             {"3", "1"},                         {"Three cores", "One core"},                        0, 0, 0, 0, 1},
};
#define N_OPTS (int)(sizeof opts / sizeof *opts)

static Opt *find_opt(const char *key) {
    for (int i = 0; i < N_OPTS; i++)
        if (!strcmp(opts[i].key, key)) return &opts[i];
    return NULL;
}

static void sync_modern_cam_visibility(void) {
    Opt *cam = find_opt("SH2_CAM_MOD");
    Opt *mod = find_opt("SH2_MODERN_CAM");
    Opt *sens = find_opt("SH2_CAM_SENS");
    int off = cam ? (cam->cur == 0) : 1;
    if (mod) mod->hidden = off;
    if (sens) sens->hidden = off;
}

static void set_ee_hd_packs(int on, int pic_on) {
    static const char *keys[] = {"menu", "bg", "bg2", "chr", "chr2", "etc", "movie"};
    for (size_t i = 0; i < sizeof(keys) / sizeof(keys[0]); i++) {
        Opt *o = find_opt(keys[i]);
        if (o) o->cur = on ? 1 : 0;
    }
    Opt *pic = find_opt("pic");
    if (pic) pic->cur = pic_on ? 1 : 0;
}

static void apply_preset(int p) {
    Opt *res = find_opt("resolution");
    Opt *fps = find_opt("SH2_60FPS");
    Opt *aa  = find_opt("SH2_FXAA");
    Opt *shd = find_opt("SH2_PS2_SHADOWS");
    Opt *tnt = find_opt("SH2_PS2_TINT");
    if (shd) shd->cur = 0; /* Shadows kept native */
    if (p == 1) { /* R36S / Low: 544x408 (4:3 PS2), 30 FPS, No AA, PS2 Tint On, EE HD packs Off */
        if (res) res->cur = 1;
        if (fps) fps->cur = 0;
        if (aa)  aa->cur  = 0;
        if (tnt) tnt->cur = 0;
        set_ee_hd_packs(0, 0);
    } else if (p == 2) { /* Mid (H700/3566): 480p, 30 FPS, FXAA On, PS2 Tint On */
        if (res) res->cur = 2;
        if (fps) fps->cur = 0;
        if (aa)  aa->cur  = 1;
        if (tnt) tnt->cur = 0;
        set_ee_hd_packs(1, 0);
    } else if (p == 3) { /* High (RK3588): 720p 4:3, 60 FPS, FXAA On, PS2 Tint On */
        if (res) res->cur = 3;
        if (fps) fps->cur = 1;
        if (aa)  aa->cur  = 1;
        if (tnt) tnt->cur = 0;
        set_ee_hd_packs(1, 1);
    }
}

static void detect_preset(void) {
    Opt *pre = find_opt("SH2_PRESET");
    if (!pre) return;
    Opt *res = find_opt("resolution");
    Opt *fps = find_opt("SH2_60FPS");
    Opt *aa  = find_opt("SH2_FXAA");
    Opt *tnt = find_opt("SH2_PS2_TINT");
    if (res && fps && aa && tnt) {
        if (res->cur == 1 && fps->cur == 0 && aa->cur == 0 && tnt->cur == 0) pre->cur = 1;
        else if (res->cur == 2 && fps->cur == 0 && aa->cur == 1 && tnt->cur == 0) pre->cur = 2;
        else if (res->cur == 3 && fps->cur == 1 && aa->cur == 1 && tnt->cur == 0) pre->cur = 3;
        else pre->cur = 0;
    }
}

static int n_vals(const Opt *o) { int n = 0; while (n < 12 && o->vals[n]) n++; return n; }
static const char *opt_name(const Opt *o) { return o->cur < 0 ? o->other : o->names[o->cur]; }

/* The value after "key =" on an uncommented line, as the game's own parsers (sscanf " key = ") read it. */
static int ini_value(const char *line, const char *key, char *val) {
    char fmt[64];
    snprintf(fmt, sizeof fmt, " %s = %%31[^ \t\r\n;]", key);
    return sscanf(line, fmt, val) == 1;
}

static int env_value(const char *line, const char *key, char *val) {
    if (line[0] == '#' || line[0] == '\n' || line[0] == '\r' || !line[0]) return 0;
    size_t klen = strlen(key);
    if (strncmp(line, key, klen) != 0 || line[klen] != '=') return 0;
    const char *v = line + klen + 1;
    size_t i = 0;
    while (v[i] && v[i] != '\n' && v[i] != '\r' && i < 31) { val[i] = v[i]; i++; }
    val[i] = 0;
    return 1;
}

static const char *lang_pack_for_idx[12] = {"none", "none", "none", "none", "none", "none"};

static void populate_installed_lang_packs(void) {
    static const struct { const char *dir, *slot, *name; } packs[] = {
        {"es_es", "5", "Spanish (Castilian)"},
        {"pt_br", "4", "Portuguese (BR)"},
        {"pl",    "3", "Polish"},
        {"uk",    "2", "Ukrainian"},
        {"zh_cn", "0", "Chinese (Simp.)"},
    };
    Opt *lo = find_opt("DX_CONFIG_LANGUAGE");
    if (!lo) return;
    int k = 6;
    for (size_t i = 0; i < sizeof(packs) / sizeof(packs[0]) && k < 11; i++) {
        char path[64];
        snprintf(path, sizeof path, "lang/%s", packs[i].dir);
        if (access(path, F_OK) == 0) {
            lo->vals[k] = packs[i].slot;
            lo->names[k] = packs[i].name;
            lang_pack_for_idx[k] = packs[i].dir;
            k++;
        }
    }
    lo->vals[k] = NULL;
    lo->names[k] = NULL;
}

static void ini_load(void) {
    populate_installed_lang_packs();
    for (int i = 0; i < N_OPTS; i++) opts[i].cur = opts[i].def;
    FILE *f = fopen("sh2e.ini", "r");
    char line[256], val[32];
    while (f && fgets(line, sizeof line, f))
        for (int i = 0; i < N_OPTS; i++)
            if (!opts[i].is_env && ini_value(line, opts[i].key, val)) {
                Opt *o = &opts[i];
                o->cur = -1;
                snprintf(o->other, sizeof o->other, "%s", val);
                for (int j = 0; j < n_vals(o); j++)
                    if (!strcmp(o->vals[j], val)) o->cur = j;
            }
    if (f) fclose(f);
    FILE *ef = fopen("../env.txt", "r");
    while (ef && fgets(line, sizeof line, ef))
        for (int i = 0; i < N_OPTS; i++)
            if (opts[i].is_env == 1 && env_value(line, opts[i].key, val)) {
                Opt *o = &opts[i];
                o->cur = -1;
                snprintf(o->other, sizeof o->other, "%s", val);
                for (int j = 0; j < n_vals(o); j++)
                    if (!strcmp(o->vals[j], val)) o->cur = j;
            }
    if (ef) fclose(ef);
    FILE *lf = fopen("language.ini", "r");
    while (lf && fgets(line, sizeof line, lf)) {
        if (sscanf(line, " SET DX_CONFIG_LANGUAGE %31s", val) == 1) {
            Opt *lo = find_opt("DX_CONFIG_LANGUAGE");
            if (lo) {
                lo->cur = -1;
                snprintf(lo->other, sizeof lo->other, "%s", val);
                for (int j = 0; j < n_vals(lo); j++)
                    if (!strcmp(lo->vals[j], val)) lo->cur = j;
            }
        }
    }
    if (lf) fclose(lf);
    sync_modern_cam_visibility();
    for (int i = 0; i < N_OPTS; i++) {
        Opt *o = &opts[i];
        if (o->is_env == 1 && o->cur == o->def) {
            const char *ev = getenv(o->key);
            if (ev) {
                for (int j = 0; j < n_vals(o); j++)
                    if (!strcmp(o->vals[j], ev)) o->cur = j;
            }
        }
        o->was = o->cur;
    }
    {
        Opt *lo = find_opt("DX_CONFIG_LANGUAGE");
        char lp[32] = {0};
        FILE *ef = fopen("../env.txt", "r");
        char eline[256];
        while (ef && fgets(eline, sizeof eline, ef)) env_value(eline, "SH2_LANG_PACK", lp);
        if (ef) fclose(ef);
        if (!lp[0]) {
            const char *ev = getenv("SH2_LANG_PACK");
            if (ev) snprintf(lp, sizeof lp, "%s", ev);
        }
        if (lo && lp[0] && strcmp(lp, "none") != 0) {
            for (int j = 6; j < n_vals(lo); j++) {
                if (!strcmp(lang_pack_for_idx[j], lp)) {
                    lo->cur = j;
                    lo->was = j;
                    break;
                }
            }
        }
    }
    detect_preset();
    Opt *p = find_opt("SH2_PRESET");
    if (p) p->was = p->cur;
}

/* Rewrites changed keys in sh2e.ini and ../env.txt, and updates the live environment. */
static void save_file_opts(const char *path, int want_env) {
    int changed = 0;
    for (int i = 0; i < N_OPTS; i++)
        if (opts[i].is_env == want_env && opts[i].cur != opts[i].was) changed = 1;
    if (!changed) return;
    char *lines[512];
    int n = 0;
    FILE *f = fopen(path, "r");
    char line[256], val[32];
    while (f && n < 512 && fgets(line, sizeof line, f)) lines[n++] = strdup(line);
    if (f) fclose(f);
    if (!(f = fopen(path, "w"))) { rt_log("launcher: can't write %s", path); return; }
    for (int i = 0; i < N_OPTS; i++) {
        Opt *o = &opts[i];
        if (o->is_env != want_env || o->cur == o->was || o->cur < 0) continue;
        const char *v = o->vals[o->cur];
        if (want_env) {
            if (v[0]) setenv(o->key, v, 1);
            else unsetenv(o->key);
        }
        int last = -1;
        for (int j = 0; j < n; j++)
            if (lines[j] && (want_env ? env_value(lines[j], o->key, val) : ini_value(lines[j], o->key, val)))
                last = j;
        if (want_env && !v[0]) {
            if (last >= 0) { free(lines[last]); lines[last] = NULL; }
        } else {
            char set[96];
            snprintf(set, sizeof set, "%s=%s\n", o->key, v);
            if (last >= 0) { free(lines[last]); lines[last] = strdup(set); }
            else if (n < 512) {
                if (n && lines[n - 1] && !strchr(lines[n - 1], '\n')) {
                    lines[n - 1] = realloc(lines[n - 1], strlen(lines[n - 1]) + 2);
                    strcat(lines[n - 1], "\n");
                }
                lines[n++] = strdup(set);
            }
        }
        o->was = o->cur;
    }
    for (int j = 0; j < n; j++) {
        if (lines[j]) { fputs(lines[j], f); free(lines[j]); }
    }
    fclose(f);
}

static void save_env_key(const char *key, const char *val);

static void save_language_ini(void) {
    Opt *lo = find_opt("DX_CONFIG_LANGUAGE");
    if (!lo || lo->cur == lo->was || lo->cur < 0) return;
    FILE *f = fopen("language.ini", "w");
    if (!f) { rt_log("launcher: can't write language.ini"); return; }
    fprintf(f, "SET DX_CONFIG_LANGUAGE %s\n", lo->vals[lo->cur]);
    fclose(f);
    save_env_key("SH2_LANG_PACK", lang_pack_for_idx[lo->cur] ? lang_pack_for_idx[lo->cur] : "none");
    lo->was = lo->cur;
}

static void ini_save(void) {
    save_file_opts("sh2e.ini", 0);
    save_file_opts("../env.txt", 1);
    save_language_ini();
}

static void save_env_key(const char *key, const char *val) {
    if (val && val[0]) setenv(key, val, 1);
    else unsetenv(key);
    char *lines[512];
    int n = 0;
    FILE *f = fopen("../env.txt", "r");
    char line[256], tmp[64];
    while (f && n < 512 && fgets(line, sizeof line, f)) lines[n++] = strdup(line);
    if (f) fclose(f);
    if (!(f = fopen("../env.txt", "w"))) {
        for (int j = 0; j < n; j++) free(lines[j]);
        return;
    }
    int last = -1;
    for (int j = 0; j < n; j++)
        if (lines[j] && env_value(lines[j], key, tmp)) last = j;
    if (!val || !val[0]) {
        if (last >= 0) { free(lines[last]); lines[last] = NULL; }
    } else {
        char set[160];
        snprintf(set, sizeof set, "%s=%s\n", key, val);
        if (last >= 0) { free(lines[last]); lines[last] = strdup(set); }
        else if (n < 512) {
            if (n && lines[n - 1] && !strchr(lines[n - 1], '\n')) {
                lines[n - 1] = realloc(lines[n - 1], strlen(lines[n - 1]) + 2);
                strcat(lines[n - 1], "\n");
            }
            lines[n++] = strdup(set);
        }
    }
    for (int j = 0; j < n; j++) {
        if (lines[j]) { fputs(lines[j], f); free(lines[j]); }
    }
    fclose(f);
}

/* ---- input ---- */

enum { IN_NONE, IN_UP, IN_DOWN, IN_LEFT, IN_RIGHT, IN_OK, IN_BACK };

static int poll_input(void) {
    for (int i = 0; i < SDL_NumJoysticks(); i++) {
        if (!SDL_IsGameController(i)) continue;
        SDL_GameController *c = SDL_GameControllerFromPlayerIndex(i);
        if (!c) c = SDL_GameControllerOpen(i);
        if (c && SDL_GameControllerGetButton(c, SDL_CONTROLLER_BUTTON_BACK) &&
            SDL_GameControllerGetButton(c, SDL_CONTROLLER_BUTTON_START)) {
            sh2_shutdown();
            exit(0);
        }
    }
    SDL_Event e;
    while (SDL_PollEvent(&e)) {
        switch (e.type) {
        case SDL_QUIT: sh2_shutdown(); exit(0);
        case SDL_CONTROLLERDEVICEADDED: SDL_GameControllerOpen(e.cdevice.which); break;
        case SDL_KEYDOWN:
            switch (e.key.keysym.sym) {
            case SDLK_UP: return IN_UP;
            case SDLK_DOWN: return IN_DOWN;
            case SDLK_LEFT: return IN_LEFT;
            case SDLK_RIGHT: return IN_RIGHT;
            case SDLK_RETURN: case SDLK_SPACE: return IN_OK;
            case SDLK_ESCAPE: case SDLK_BACKSPACE: return IN_BACK;
            }
            break;
        case SDL_CONTROLLERBUTTONDOWN:
            switch (e.cbutton.button) {
            case SDL_CONTROLLER_BUTTON_DPAD_UP: return IN_UP;
            case SDL_CONTROLLER_BUTTON_DPAD_DOWN: return IN_DOWN;
            case SDL_CONTROLLER_BUTTON_DPAD_LEFT: return IN_LEFT;
            case SDL_CONTROLLER_BUTTON_DPAD_RIGHT: return IN_RIGHT;
#ifdef __SWITCH__  /* Nintendo's way round, as in the game (dinput.c): confirm on A (east), back on B (south) */
            case SDL_CONTROLLER_BUTTON_B: return IN_OK;
            case SDL_CONTROLLER_BUTTON_A: return IN_BACK;
#else
            case SDL_CONTROLLER_BUTTON_A: {
                const char *s = getenv("SH2_PAD_STANDARD");
                return (s && s[0] == '1') ? IN_BACK : IN_OK;
            }
            case SDL_CONTROLLER_BUTTON_B: {
                const char *s = getenv("SH2_PAD_STANDARD");
                return (s && s[0] == '1') ? IN_OK : IN_BACK;
            }
#endif
            case SDL_CONTROLLER_BUTTON_START: return IN_OK;
            }
            break;
        case SDL_CONTROLLERAXISMOTION: {  /* the left stick, once per push past half way */
            static int held[2];
            int ax = e.caxis.axis;
            if (ax != SDL_CONTROLLER_AXIS_LEFTX && ax != SDL_CONTROLLER_AXIS_LEFTY) break;
            int dir = e.caxis.value > 16000 ? 1 : e.caxis.value < -16000 ? -1 : 0, was = held[ax];
            held[ax] = dir;
            if (dir && dir != was) return ax == SDL_CONTROLLER_AXIS_LEFTX ? (dir > 0 ? IN_RIGHT : IN_LEFT) : (dir > 0 ? IN_DOWN : IN_UP);
            break;
        }
        }
    }
    return IN_NONE;
}

/* ---- screens ---- */

#define C_BG rgb(8, 8, 10)
#define C_TEXT rgb(200, 200, 200)
#define C_DIM rgb(110, 110, 110)
#define C_SEL rgb(220, 40, 30)

static uint32_t *logo_px;
static int logo_w, logo_h;

static void draw_menu(int sel) {
    static const char *items[] = {"Play", "Controls", "Options", "Check for Updates"};
    for (int i = 0; i < CW * CH; i++) canvas[i] = C_BG;
    if (logo_px) image(logo_px, logo_w, logo_h, (CW - 800) / 2, 85, 800, 800 * logo_h / logo_w);
    text_c(345, 30, C_DIM, "sh2-nx " SH2_PORT_VERSION);
    for (int i = 0; i < 4; i++) text_c(405 + i * 58, 42, i == sel ? C_SEL : C_TEXT, items[i]);
    text_c(680, 24, C_DIM, "A: select");
}

static int vis_opts(int *out) {
    int n = 0;
    for (int i = 0; i < N_OPTS; i++)
        if (!opts[i].hidden) out[n++] = i;
    return n;
}

static void draw_options(int sel) {
    int vis[N_OPTS], n_vis = vis_opts(vis);
    int top = n_vis >= 13 ? 96 : (n_vis >= 12 ? 104 : (n_vis > 9 ? 112 : 118));
    int step = n_vis >= 13 ? 34 : (n_vis >= 12 ? 38 : (n_vis > 9 ? 42 : 48));
    int sz = n_vis >= 13 ? 22 : (n_vis >= 12 ? 24 : (n_vis > 9 ? 26 : 28));
    int mx = CW < 1100 ? 70 : 140;
    for (int i = 0; i < CW * CH; i++) canvas[i] = C_BG;
    text_c(58, 44, C_TEXT, "Options");
    for (int i = 0; i <= n_vis; i++) {
        int y = top + i * step;
        uint32_t c = i == sel ? C_SEL : C_TEXT;
        if (i == n_vis) { text_c(y + 10, sz + 4, c, "Back"); break; }
        Opt *o = &opts[vis[i]];
        text(mx, y, sz, c, o->label);
        char v[64];
        snprintf(v, sizeof v, i == sel ? "< %s >" : "%s", opt_name(o));
        text(CW - mx - text_w(sz, v), y, sz, c, v);
    }
    text_c(685, 24, C_DIM, "Left/Right: change   B: back (saves sh2e.ini & env.txt)");
}

static void fill_rect(int x, int y, int w, int h, uint32_t c) {
    for (int py = 0; py < h; py++)
        if (y + py >= 0 && y + py < CH)
            for (int px = 0; px < w; px++)
                if (x + px >= 0 && x + px < CW)
                    canvas[(y + py) * CW + x + px] = c;
}

static void draw_dialog_box(const char *title, const char *msg, const char *hint) {
    /* Dim background slightly */
    for (int i = 0; i < CW * CH; i++) {
        uint32_t p = canvas[i];
        canvas[i] = 0xFF000000u | ((p & 0xFEFEFEu) >> 1);
    }
    const int bw = CW < 1100 ? CW - 100 : 920, bh = 320;
    const int bx = (CW - bw) / 2, by = (CH - bh) / 2;
    fill_rect(bx - 2, by - 2, bw + 4, bh + 4, C_SEL);
    fill_rect(bx, by, bw, bh, rgb(18, 18, 22));
    text_c(by + 26, 34, C_SEL, title);

    /* Word-wrap msg to fit inside bw - 80 px at size 26 */
    char lines[8][128];
    int n_lines = 0;
    const char *p = msg;
    while (*p && n_lines < 8) {
        while (*p == ' ') p++;
        if (!*p) break;
        const char *best = p, *q = p;
        char tmp[128];
        while (*q) {
            const char *next = q;
            while (*next && *next != ' ') next++;
            size_t len = (size_t)(next - p);
            if (len >= sizeof tmp) break;
            memcpy(tmp, p, len);
            tmp[len] = 0;
            if (text_w(26, tmp) > bw - 80) break;
            best = next;
            q = *next == ' ' ? next + 1 : next;
            if (!*next) break;
        }
        if (best == p) {
            size_t len = strlen(p);
            if (len >= sizeof tmp) len = sizeof tmp - 1;
            best = p + len;
        }
        size_t len = (size_t)(best - p);
        if (len >= sizeof lines[0]) len = sizeof lines[0] - 1;
        memcpy(lines[n_lines], p, len);
        lines[n_lines][len] = 0;
        n_lines++;
        p = best;
    }

    int start_y = by + 90 + (4 - (n_lines > 4 ? 4 : n_lines)) * 16;
    for (int i = 0; i < n_lines; i++)
        text_c(start_y + i * 38, 26, C_TEXT, lines[i]);

    if (hint && hint[0]) text_c(by + bh - 44, 24, C_DIM, hint);
    present(canvas, CW, CH);
}

static void show_notice(const char *msg) {
    draw_dialog_box("Notice", msg, "Press A or B to continue");
    for (;;) {
        present(canvas, CW, CH);
        int in = poll_input();
        if (in == IN_OK || in == IN_BACK) {
            sound(SND_OK);
            return;
        }
    }
}

static int show_confirm(const char *title, const char *msg) {
    draw_dialog_box(title, msg, "A: Install    B: Cancel");
    for (;;) {
        present(canvas, CW, CH);
        int in = poll_input();
        if (in == IN_OK) { sound(SND_OK); return 1; }
        if (in == IN_BACK) { sound(SND_CURSOR); return 0; }
    }
}

static int json_extract_str(const char *json, const char *key, char *out, size_t out_sz) {
    char pat[64];
    snprintf(pat, sizeof pat, "\"%s\"", key);
    const char *p = json;
    while ((p = strstr(p, pat)) != NULL) {
        p += strlen(pat);
        while (*p == ' ' || *p == '\t' || *p == ':') p++;
        if (*p != '"') continue;
        p++;
        size_t i = 0;
        while (*p && *p != '"' && i + 1 < out_sz) {
            if (*p == '\\' && p[1]) p++;
            out[i++] = *p++;
        }
        out[i] = 0;
        return 1;
    }
    return 0;
}

static int safe_shell_str(const char *s) {
    for (; *s; s++) {
        unsigned char c = (unsigned char)*s;
        if (c < 0x21 || c > 0x7E || strchr("'\"\\;$`|&<>()!*", c)) return 0;
    }
    return 1;
}

static void fade(int in);

static void check_for_updates(void) {
    draw_menu(3);
    draw_dialog_box("Check for Updates", "Checking GitHub for the latest release...", NULL);

    FILE *fp = popen(
        "curl -fsSL --max-time 8 -H 'User-Agent: sh2-nx' '" SH2_GITHUB_API "' 2>/dev/null "
        "|| wget -qO- -T 8 -U 'sh2-nx' '" SH2_GITHUB_API "' 2>/dev/null", "r");
    if (!fp) {
        draw_menu(3);
        show_notice("Could not start curl/wget to check GitHub.");
        return;
    }
    char *buf = malloc(65536);
    size_t n = 0;
    if (buf) {
        while (n + 1 < 65536) {
            size_t r = fread(buf + n, 1, 65535 - n, fp);
            if (!r) break;
            n += r;
        }
        buf[n] = 0;
    }
    pclose(fp);

    char tag[64] = {0}, url[512] = {0};
    int ok = buf && n > 0 && json_extract_str(buf, "tag_name", tag, sizeof tag);
    if (ok && buf) {
        const char *p = buf;
        while ((p = strstr(p, "\"browser_download_url\"")) != NULL) {
            char cand[512] = {0};
            if (json_extract_str(p, "browser_download_url", cand, sizeof cand) &&
                strstr(cand, "SilentHill2-r36s-release") &&
                strstr(cand, ".zip")) {
                snprintf(url, sizeof url, "%s", cand);
                break;
            }
            p += 22;
        }
    }
    free(buf);

    draw_menu(3);
    if (!ok || !safe_shell_str(tag)) {
        show_notice("Could not reach GitHub. Check your Wi-Fi connection and try again.");
        return;
    }
    if (!strcmp(tag, SH2_PORT_VERSION)) {
        char msg[160];
        snprintf(msg, sizeof msg, "You are already on the latest version (%s).", SH2_PORT_VERSION);
        show_notice(msg);
        return;
    }
    if (!url[0] || !safe_shell_str(url)) {
        char msg[192];
        snprintf(msg, sizeof msg, "New version %s found, but release zip asset was not found.", tag);
        show_notice(msg);
        return;
    }

    char prompt[256];
    snprintf(prompt, sizeof prompt,
             "Update available: %s (current: %s). Install now? Your saves, game/ and sh2_recomp.so will be kept.",
             tag, SH2_PORT_VERSION);
    if (!show_confirm("Update Available", prompt)) return;

    draw_menu(3);
    draw_dialog_box("Updating...", "Downloading and installing update. Please wait...", NULL);

    char cmd[1536];
    snprintf(cmd, sizeof cmd,
        "rm -rf /tmp/sh2_upd.zip /tmp/sh2_upd_dir && "
        "(curl -fsSL --max-time 120 -o /tmp/sh2_upd.zip '%s' || wget -q -T 120 -O /tmp/sh2_upd.zip '%s')",
        url, url);
    int rc = system(cmd);
    if (rc != 0) {
        rt_log("updater: download failed rc=%d url=%s", rc, url);
        system("rm -rf /tmp/sh2_upd.zip /tmp/sh2_upd_dir");
        draw_menu(3);
        show_notice("Update failed during download. Check your Wi-Fi and try again.");
        return;
    }

    snprintf(cmd, sizeof cmd,
        "mkdir -p /tmp/sh2_upd_dir && cd /tmp/sh2_upd_dir && "
        "(unzip -oq /tmp/sh2_upd.zip || "
        "busybox unzip -oq /tmp/sh2_upd.zip || "
        "python3 -m zipfile -e /tmp/sh2_upd.zip .)");
    rc = system(cmd);
    if (rc != 0) {
        rt_log("updater: extract failed rc=%d", rc);
        system("rm -rf /tmp/sh2_upd.zip /tmp/sh2_upd_dir");
        draw_menu(3);
        show_notice("Update failed during extraction (no unzip/python3).");
        return;
    }

    snprintf(cmd, sizeof cmd,
        "if [ ! -f /tmp/sh2_upd_dir/SilentHill2/sh2 ]; then "
        "  echo 'updater: missing sh2 in /tmp/sh2_upd_dir:' >&2; ls -la /tmp/sh2_upd_dir >&2; exit 2; "
        "fi && "
        "cp -f /tmp/sh2_upd_dir/SilentHill2/sh2 ../sh2.new && "
        "(chmod +x ../sh2.new 2>/dev/null || true) && "
        "mv -f ../sh2.new ../sh2 && "
        "if [ -d /tmp/sh2_upd_dir/SilentHill2/lib ]; then mkdir -p ../lib && cp -f /tmp/sh2_upd_dir/SilentHill2/lib/* ../lib/; fi && "
        "for f in Cover.png port.json README.txt env.txt.example; do "
        "  if [ -f \"/tmp/sh2_upd_dir/SilentHill2/$f\" ]; then cp -f \"/tmp/sh2_upd_dir/SilentHill2/$f\" \"../$f\"; fi; "
        "done && "
        "if [ -f '/tmp/sh2_upd_dir/Silent Hill 2.sh' ] && [ -f '../../Silent Hill 2.sh' ]; then "
        "  cp -f '/tmp/sh2_upd_dir/Silent Hill 2.sh' '../../Silent Hill 2.sh' && (chmod +x '../../Silent Hill 2.sh' 2>/dev/null || true); "
        "fi; "
        "rm -rf /tmp/sh2_upd.zip /tmp/sh2_upd_dir");
    rc = system(cmd);
    draw_menu(3);
    if (rc != 0) {
        rt_log("updater: install/copy failed rc=%d", rc);
        system("rm -rf /tmp/sh2_upd.zip /tmp/sh2_upd_dir");
        show_notice("Update failed while copying files. Your existing files were not harmed.");
        return;
    }

    show_notice("Update installed! Please relaunch Silent Hill 2.");
    fade(0);
    SDL_Quit();
    execl("../sh2", "../sh2", ".", (char *)NULL);
    exit(0);
}

/* Fades the canvas in from black, or out to black, then leaves it as it was. Input meanwhile is dropped. */
static void fade(int in) {
    static uint32_t pic[CW_MAX * CH];
    memcpy(pic, canvas, (size_t)CW * CH * sizeof *pic);
    for (Uint64 t0 = SDL_GetTicks64(), t = 0; t < FADE_MS;) {
        poll_input();
        t = SDL_GetTicks64() - t0;
        uint32_t k = t >= FADE_MS ? 256 : (uint32_t)(t * 256 / FADE_MS);
        if (!in) k = 256 - k;
        for (int i = 0; i < CW * CH; i++)
            canvas[i] = 0xFF000000u | ((pic[i] & 0xFF00FFu) * k >> 8 & 0xFF00FFu) | ((pic[i] & 0xFF00u) * k >> 8 & 0xFF00u);
        present(canvas, CW, CH);
    }
    memcpy(canvas, pic, (size_t)CW * CH * sizeof *pic);
}

static void fill_circle(int cx, int cy, int r, uint32_t c) {
    int r2 = r * r;
    for (int py = -r; py <= r; py++) {
        int y = cy + py;
        if (y < 0 || y >= CH) continue;
        for (int px = -r; px <= r; px++) {
            int x = cx + px;
            if (x >= 0 && x < CW && px * px + py * py <= r2)
                canvas[y * CW + x] = c;
        }
    }
}

typedef struct {
    int slot;         /* index into dinput.c bt[12] */
    const char *name; /* positional label only (no A/B/X/Y or PS icons) */
} PadStep;

static const PadStep pad_steps[12] = {
    {3,  "Top Face Button"},
    {2,  "Right Face Button"},
    {1,  "Bottom Face Button"},
    {0,  "Left Face Button"},
    {4,  "Left Shoulder (Top)"},
    {5,  "Right Shoulder (Top)"},
    {6,  "Left Trigger (Back)"},
    {7,  "Right Trigger (Back)"},
    {8,  "Left Center Button"},
    {9,  "Right Center Button"},
    {10, "Left Stick Click"},
    {11, "Right Stick Click"},
};

static void draw_pad_btn(int x, int y, int w, int h, int circ, int state) {
    /* state: 0 = pending, 1 = active target, 2 = mapped */
    uint32_t fill = state == 1 ? C_SEL : (state == 2 ? rgb(46, 150, 74) : rgb(55, 55, 65));
    uint32_t rim  = state == 1 ? rgb(250, 250, 250) : rgb(95, 95, 108);
    if (circ) {
        fill_circle(x, y, w + (state == 1 ? 4 : 2), rim);
        fill_circle(x, y, w, fill);
    } else {
        int b = state == 1 ? 3 : 2;
        fill_rect(x - b, y - b, w + b * 2, h + b * 2, rim);
        fill_rect(x, y, w, h, fill);
    }
}

static void draw_pad_wizard(int step, const char (*toks)[8]) {
    for (int i = 0; i < CW * CH; i++) canvas[i] = C_BG;
    text_c(48, 36, C_TEXT, "Configure Controls");

    int cx = CW / 2, cy = 350;
    int bw = CW < 1100 ? 780 : 860, bh = 370;
    int bx = cx - bw / 2, by = cy - bh / 2;

    /* Console shell & inner screen */
    fill_rect(bx - 3, by - 3, bw + 6, bh + 6, rgb(70, 70, 82));
    fill_rect(bx, by, bw, bh, rgb(22, 22, 28));
    int sw = bw - 340, sh = 210;
    fill_rect(cx - sw / 2 - 2, cy - sh / 2 - 22, sw + 4, sh + 4, rgb(55, 55, 65));
    fill_rect(cx - sw / 2, cy - sh / 2 - 20, sw, sh, rgb(12, 12, 16));

    /* State helper: 1=active, 2=mapped, 0=pending */
    int st[12];
    for (int i = 0; i < 12; i++) {
        int sl = pad_steps[i].slot;
        st[i] = (i == step) ? 1 : (i < step && toks[sl][0] && toks[sl][0] != '-') ? 2 : 0;
    }

    /* Shoulders & Triggers on top edge */
    draw_pad_btn(bx + 24,       by - 28, 84, 24, 0, st[6]); /* L2 */
    draw_pad_btn(bx + 124,      by - 22, 84, 20, 0, st[4]); /* L1 */
    draw_pad_btn(bx + bw - 208, by - 22, 84, 20, 0, st[5]); /* R1 */
    draw_pad_btn(bx + bw - 108, by - 28, 84, 24, 0, st[7]); /* R2 */

    /* Left side: D-Pad cross + Left Stick (L3) */
    int lx = bx + 90, dy_d = cy - 42;
    fill_rect(lx - 14, dy_d - 38, 28, 76, rgb(45, 45, 54));
    fill_rect(lx - 38, dy_d - 14, 76, 28, rgb(45, 45, 54));
    draw_pad_btn(lx, cy + 72, 28, 0, 1, st[10]); /* L3 */

    /* Right side: 4 Face Buttons diamond + Right Stick (R3) */
    int rx = bx + bw - 90, fy = cy - 42, fd = 36;
    draw_pad_btn(rx,      fy - fd, 16, 0, 1, st[0]); /* Top */
    draw_pad_btn(rx + fd, fy,      16, 0, 1, st[1]); /* Right */
    draw_pad_btn(rx,      fy + fd, 16, 0, 1, st[2]); /* Bottom */
    draw_pad_btn(rx - fd, fy,      16, 0, 1, st[3]); /* Left */
    draw_pad_btn(rx, cy + 72, 28, 0, 1, st[11]); /* R3 */

    /* Center Select / Start pills below screen */
    draw_pad_btn(cx - 84, cy + sh / 2 + 12, 56, 20, 0, st[8]); /* Select */
    draw_pad_btn(cx + 28, cy + sh / 2 + 12, 56, 20, 0, st[9]); /* Start */

    /* Center prompt inside the console screen */
    char hdr[32];
    snprintf(hdr, sizeof hdr, "Button %d / 12", step + 1);
    text_c(cy - 76, 24, C_DIM, hdr);
    text_c(cy - 32, 28, C_TEXT, "Press:");
    text_c(cy + 14, 30, C_SEL, pad_steps[step].name);

    text_c(646, 22, C_DIM, "D-Pad Right: skip   D-Pad Left: back/cancel");
    text_c(680, 22, C_DIM, "Press the highlighted physical button");
}

static void controls_wizard(void) {
    char toks[12][8];
    memset(toks, 0, sizeof toks);
    int step = 0;
    /* Drain pending events before starting */
    SDL_Event ev;
    while (SDL_PollEvent(&ev)) {}
    Uint64 cooldown_until = SDL_GetTicks64() + 250;

    while (step < 12) {
        draw_pad_wizard(step, toks);
        present(canvas, CW, CH);

        char got[8] = "";
        int action = 0; /* 1=next(skip), -1=back */
        int joy_btn = -1;

        while (SDL_PollEvent(&ev)) {
            if (SDL_GetTicks64() < cooldown_until) continue;
            if (ev.type == SDL_CONTROLLERBUTTONDOWN) {
                int b = ev.cbutton.button;
                if (b == SDL_CONTROLLER_BUTTON_DPAD_RIGHT) action = 1;
                else if (b == SDL_CONTROLLER_BUTTON_DPAD_LEFT) action = -1;
                else if (b != SDL_CONTROLLER_BUTTON_DPAD_UP && b != SDL_CONTROLLER_BUTTON_DPAD_DOWN)
                    snprintf(got, sizeof got, "b%d", b);
            } else if (ev.type == SDL_CONTROLLERAXISMOTION) {
                if ((ev.caxis.axis == SDL_CONTROLLER_AXIS_TRIGGERLEFT ||
                     ev.caxis.axis == SDL_CONTROLLER_AXIS_TRIGGERRIGHT) && ev.caxis.value > 18000)
                    snprintf(got, sizeof got, "a%d", ev.caxis.axis);
            } else if (ev.type == SDL_JOYBUTTONDOWN) {
                joy_btn = ev.jbutton.button;
            } else if (ev.type == SDL_KEYDOWN) {
                SDL_Keycode k = ev.key.keysym.sym;
                if (k == SDLK_RIGHT) action = 1;
                else if (k == SDLK_LEFT || k == SDLK_ESCAPE) action = -1;
            }
        }
        if (!got[0] && !action && joy_btn >= 0)
            snprintf(got, sizeof got, "j%d", joy_btn);

        if (action == -1) {
            sound(SND_CURSOR);
            if (step == 0) return;
            step--;
            cooldown_until = SDL_GetTicks64() + 250;
        } else if (action == 1) {
            sound(SND_CURSOR);
            strcpy(toks[pad_steps[step].slot], "-");
            step++;
            cooldown_until = SDL_GetTicks64() + 250;
        } else if (got[0]) {
            sound(SND_CURSOR);
            strcpy(toks[pad_steps[step].slot], got);
            step++;
            cooldown_until = SDL_GetTicks64() + 300;
        }
        SDL_Delay(16);
    }

    char map_str[128] = "";
    for (int i = 0; i < 12; i++) {
        if (i) strcat(map_str, ",");
        strcat(map_str, toks[i][0] ? toks[i] : "-");
    }
    save_env_key("SH2_PAD_MAP", map_str);
    sound(SND_OK);
    show_notice("Controls saved to env.txt!");
}

static void options(void) {
    static int warned_40fps = 0, warned_60fps = 0, warned_cam = 0, warned_skip = 0, warned_tourist = 0;
    int vis[N_OPTS], n_vis = vis_opts(vis);
    int sel = 0;
    draw_options(sel);
    fade(1);
    for (int dirty = 0;; ) {
        if (dirty) { draw_options(sel); dirty = 0; }
        present(canvas, CW, CH);
        int in = poll_input();
        if (in == IN_NONE) continue;
        dirty = 1;
        Opt *o = sel < n_vis ? &opts[vis[sel]] : NULL;
        if (in != IN_BACK) sound(!o && in == IN_OK ? SND_OK : SND_CURSOR);
        if (in == IN_UP) sel = (sel + n_vis) % (n_vis + 1);
        if (in == IN_DOWN) sel = (sel + 1) % (n_vis + 1);
        if (o && (in == IN_LEFT || in == IN_RIGHT || in == IN_OK)) {
            int n = n_vals(o);
            o->cur = o->cur < 0 ? 0 : (o->cur + (in == IN_LEFT ? n - 1 : 1)) % n;
            if (!strcmp(o->key, "SH2_PRESET")) {
                apply_preset(o->cur);
            } else {
                if (!strcmp(o->key, "SH2_CAM_MOD") && !strcmp(o->vals[o->cur], "ots")) {
                    Opt *mod = find_opt("SH2_MODERN_CAM");
                    if (mod) mod->cur = 1;
                }
                detect_preset();
            }
            sync_modern_cam_visibility();
            n_vis = vis_opts(vis);
            const char *val = o->vals[o->cur];
            Opt *fps_opt = find_opt("SH2_60FPS");
            if (((fps_opt && fps_opt->cur == 1) || (!strcmp(o->key, "SH2_60FPS") && !strcmp(val, "1"))) && !warned_60fps) {
                warned_60fps = 1;
                draw_options(sel);
                show_notice("The FPS can be increased to 60; however, this may cause slowdowns on lower-end devices (R36S, RG35XX). A device with an RK3566 processor or better is recommended to take advantage of this feature.");
            } else if (!strcmp(o->key, "SH2_CAM_MOD") && val[0] != '\0' && !warned_cam) {
                warned_cam = 1;
                draw_options(sel);
                show_notice("Modern Controls have been enabled by default: Right Stick moves camera & aims, Left Stick moves relative to camera, L2 aims, R2 shoots, L3 sprints, D-Pad Left/Right swaps weapons, D-Pad Up heals. (Under development)");
            } else if (!strcmp(o->key, "SH2_SKIP_LAUNCHER") && !strcmp(val, "1") && !warned_skip) {
                warned_skip = 1;
                draw_options(sel);
                show_notice("To re-enable the launcher, delete SH2_SKIP_LAUNCHER=1 from env.txt. You can also edit advanced options in env.txt.");
            } else if (!strcmp(o->key, "SH2_STORY_MODE") && !strcmp(val, "1") && !warned_tourist) {
                warned_tourist = 1;
                draw_options(sel);
                show_notice("Select this mode for a relaxed experience focused on the story and mysteries of the town. Combat is much easier and your health regenerates automatically.");
            }
        }
        if (in == IN_BACK || (!o && in == IN_OK)) {
            ini_save();
            fade(0);
            return;
        }
    }
}

static int same_image(const uint8_t *png, const uint8_t *end, const char *sha1) {
    struct AVSHA *sha = av_sha_alloc();
    uint8_t d[20];
    char hex[41];
    if (!sha) return 0;
    av_sha_init(sha, 160);
    av_sha_update(sha, png, end - png);
    av_sha_final(sha, d);
    av_free(sha);
    for (int i = 0; i < 20; i++) snprintf(hex + 2 * i, 3, "%02x", d[i]);
    return !strcmp(hex, sha1);
}

static int warning_shown;

/* A warning screen: wait_ms after it has faded in, "Press A" fades in, and the screen waits for it. */
static void splash(const uint8_t *png, const uint8_t *end, Uint64 wait_ms, const char *sha1) {
    warning_shown = same_image(png, end, sha1);
    int w, h;
    uint32_t *px = decode(png, end, &w, &h);
    if (!px) { rt_log("launcher: can't decode a splash image"); return; }
    for (int i = 0; i < CW * CH; i++) canvas[i] = rgb(0, 0, 0);
    /* Crop-to-fill so 16:9 splash images with 4:3 safe margins fill 4:3 screens with no black bars. */
    if (w * CH > h * CW) {
        int cw = h * CW / CH;
        int sx = (w - cw) / 2;
        for (int y = 0; y < h; y++)
            memmove(px + (size_t)y * cw, px + (size_t)y * w + sx, (size_t)cw * sizeof *px);
        image(px, cw, h, 0, 0, CW, CH);
    } else if (w * CH < h * CW) {
        int ch = w * CH / CW;
        int sy = (h - ch) / 2;
        image(px + (size_t)sy * w, w, ch, 0, 0, CW, CH);
    } else {
        image(px, w, h, 0, 0, CW, CH);
    }
    free(px);
    fade(1);
    Uint64 t0 = SDL_GetTicks64();
    while (SDL_GetTicks64() - t0 < wait_ms) { poll_input(); present(canvas, CW, CH); }
    static uint32_t pic[CW_MAX * CH];
    memcpy(pic, canvas, (size_t)CW * CH * sizeof *pic);
    for (Uint64 t1 = SDL_GetTicks64(), t = 0; poll_input() != IN_OK || t < FADE_MS;) {
        t = SDL_GetTicks64() - t1;
        int k = t >= FADE_MS ? 256 : (int)(t * 256 / FADE_MS);  /* the text's colour from black up */
        memcpy(canvas, pic, (size_t)CW * CH * sizeof *pic);
        text_c(CH - 40, 32, rgb(235 * k >> 8, 235 * k >> 8, 235 * k >> 8), "Press A");  /* the picture's corners are taken */
        present(canvas, CW, CH);
    }
    sound(SND_OK);
    fade(0);
}

void ee_init(void);  /* src/game/ee.c */

void launcher_run(void) {
#ifndef __SWITCH__
    /* Scripted runs (SH2_KEYS) or SH2_SKIP_LAUNCHER go straight to the game; SH2_LAUNCHER=1 keeps the launcher. */
    if ((getenv("SH2_KEYS") || getenv("SH2_SKIP_LAUNCHER")) && !getenv("SH2_LAUNCHER")) { ee_init(); return; }
#endif
    rt_window_open();
    gl_context_open();
    {
        int dww = 0, dwh = 0;
        SDL_DisplayMode dm;
        if (SDL_GetCurrentDisplayMode(0, &dm) == 0 && dm.w > 0 && dm.h > 0) {
            dww = dm.w; dwh = dm.h;
        } else {
            SDL_GL_GetDrawableSize(rt_window, &dww, &dwh);
        }
        if (dww > 0 && dwh > 0) {
            int w = (int)((float)CH * (float)dww / (float)dwh + 0.5f);
            if (w < 960) w = 960;
            if (w > CW_MAX) w = CW_MAX;
            canvas_w = w;
        }
    }
    int fh;
    font_px = decode(font_png, font_png_end, &font_w, &fh);
    glGenTextures(1, &tex);
    glBindTexture(GL_TEXTURE_2D, tex);
    glGenFramebuffers(1, &fbo);
    glBindFramebuffer(GL_READ_FRAMEBUFFER, fbo);
    glFramebufferTexture2D(GL_READ_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, tex, 0);
    glClearColor(0, 0, 0, 1);
    logo_px = decode(logo_png, logo_png_end, &logo_w, &logo_h);
    sound_init();
    splash(splash_png, splash_png_end, 4000, SPLASH_SHA1);
    ini_load();
    draw_menu(0);
    fade(1);
    for (int sel = 0, dirty = 0;; ) {
        if (dirty) { draw_menu(sel); dirty = 0; }
        present(canvas, CW, CH);
        int in = poll_input();
        if (in == IN_UP) sel = (sel + 3) % 4, dirty = 1, sound(SND_CURSOR);
        if (in == IN_DOWN) sel = (sel + 1) % 4, dirty = 1, sound(SND_CURSOR);
        if (in == IN_OK) sound(SND_OK);
        if (in == IN_OK && sel == 0) { fade(0); break; }
        if (in == IN_OK && sel == 1) {
            fade(0);
            controls_wizard();
            draw_menu(sel);
            fade(1);
        }
        if (in == IN_OK && sel == 2) {
            fade(0);
            options();
            draw_menu(sel);
            fade(1);
        }
        if (in == IN_OK && sel == 3) {
            check_for_updates();
            draw_menu(sel);
        }
    }
    /* leave GL as the game expects a new context: framebuffer 0, nothing bound */
    glBindFramebuffer(GL_READ_FRAMEBUFFER, 0);
    glBindTexture(GL_TEXTURE_2D, 0);
    glDeleteFramebuffers(1, &fbo);
    glDeleteTextures(1, &tex);
    free(font_px);
    free(logo_px);
    sound_close();
    if (warning_shown) ee_init();
}
