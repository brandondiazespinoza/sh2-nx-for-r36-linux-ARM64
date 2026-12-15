/* DSOUND: secondary buffers live in guest memory and are mixed in software into one SDL stream. */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include "../runtime/rt.h"
#include "../runtime/host.h"
#include "cri_adx.h"
#include <SDL2/SDL.h>
#include <math.h>
#if defined(__aarch64__) || defined(_M_ARM64)
#include <arm_neon.h>
#endif
#ifdef __linux__
#include <pthread.h>
#include <sched.h>
#include <unistd.h>
#endif

#define OUT_RATE 44100
#define MAX_BUFS 512

typedef struct {
    uint32_t obj, obj3d, objnotify, objks; /* guest COM objects: buffer, 3D, notify, IKsPropertySet */
    uint32_t mem, size, flags;
    int channels, bits, rate, freq;
    int volume, pan;                  /* hundredths of dB, -10000..10000 */
    int playing, looping, refs, fade_in, fade_out;
    double pos;                       /* play cursor in frames */
    uint32_t underruns;               /* starvation events since last reported (counted in the audio callback, reported from the game thread) */
    uint64_t written_abs;             /* total bytes ever unlocked into the buffer (game thread) */
    double play_abs;                  /* total bytes ever played, monotonic (audio thread); double so sub-byte steps (e.g. 11025 Hz) never drift */
    uint32_t lock_off, lock_n;        /* pending lock, recorded by b_Lock, consumed by b_Unlock */
    int play_locks, stream_mode;      /* stream by size >= 32768 at creation (patch 0018); small buffers also promote on >=2 locks while playing (patch 0016) */
    float x, y, z, mindist, maxdist;
    int mode3d;                       /* DS3DMODE_NORMAL 0, HEADRELATIVE 1, DISABLE 2 */
    uint32_t notify_off[32], notify_ev[32], n_notify;
} Buf;

static Buf *bufs[MAX_BUFS];
static SDL_AudioDeviceID audio;
static SDL_mutex *mx;
static inline void ds_lock(void) { host_pause_defer(1); SDL_LockMutex(mx); }
static inline void ds_unlock(void) { SDL_UnlockMutex(mx); host_pause_defer(-1); }
static float lis_pos[3], lis_front[3] = {0, 0, 1}, lis_top[3] = {0, 1, 0}, rolloff = 1;
static uint32_t ds_obj, listener_obj, listener_ks_obj, primary_obj;
static uint32_t vt_ds, vt_buf, vt_3d, vt_notify, vt_listener, vt_ks;

/* ---- EAX / Schroeder stereo reverb (applied to DirectSound SFX mix before cri_adx_mix) ---- */
static volatile float eax_wet = 0.10f, eax_fb = 0.58f;
static int eax_disabled(void) {
    static int cached = -1;
    if (cached < 0) { const char *e = getenv("SH2_NO_EAX"); cached = (e && e[0] == '1') ? 1 : 0; }
    return cached;
}

static void eax_reverb_process(float *out, int frames) {
    if (eax_disabled()) return;
    float wet = eax_wet, fb = eax_fb;
    if (wet <= 0.001f) return;
    enum { C0L = 1557, C1L = 1617, C2L = 1491, C3L = 1422, A0L = 225, A1L = 556,
           C0R = 1580, C1R = 1640, C2R = 1514, C3R = 1445, A0R = 248, A1R = 579 };
    static float c0l[C0L], c1l[C1L], c2l[C2L], c3l[C3L], a0l[A0L], a1l[A1L];
    static float c0r[C0R], c1r[C1R], c2r[C2R], c3r[C3R], a0r[A0R], a1r[A1R];
    const float damp = 0.55f, damp1 = 1.0f - damp;
#if defined(__aarch64__) || defined(_M_ARM64)
    static float lpL_arr[4], lpR_arr[4];
    static int p0l, p1l, p2l, p3l, pa0l, pa1l, p0r, p1r, p2r, p3r, pa0r, pa1r;
    float32x4_t vdamp = vdupq_n_f32(damp), vdamp1 = vdupq_n_f32(damp1), vfb = vdupq_n_f32(fb);
    float32x4_t lpL = vld1q_f32(lpL_arr), lpR = vld1q_f32(lpR_arr);
    for (int f = 0; f < frames; f++) {
        float inL = out[2 * f], inR = out[2 * f + 1];
        float32x4_t vx = vdupq_n_f32((inL + inR) * 0.125f);
        float yL_arr[4] = {c0l[p0l], c1l[p1l], c2l[p2l], c3l[p3l]};
        float yR_arr[4] = {c0r[p0r], c1r[p1r], c2r[p2r], c3r[p3r]};
        float32x4_t vyL = vld1q_f32(yL_arr), vyR = vld1q_f32(yR_arr);
        lpL = vfmaq_f32(vmulq_f32(vyL, vdamp1), lpL, vdamp);
        lpR = vfmaq_f32(vmulq_f32(vyR, vdamp1), lpR, vdamp);
        float32x4_t wL = vfmaq_f32(vx, lpL, vfb), wR = vfmaq_f32(vx, lpR, vfb);
        float wLa[4], wRa[4];
        vst1q_f32(wLa, wL); vst1q_f32(wRa, wR);
        c0l[p0l] = wLa[0]; c1l[p1l] = wLa[1]; c2l[p2l] = wLa[2]; c3l[p3l] = wLa[3];
        c0r[p0r] = wRa[0]; c1r[p1r] = wRa[1]; c2r[p2r] = wRa[2]; c3r[p3r] = wRa[3];
        p0l = (p0l + 1 < C0L) ? p0l + 1 : 0; p1l = (p1l + 1 < C1L) ? p1l + 1 : 0;
        p2l = (p2l + 1 < C2L) ? p2l + 1 : 0; p3l = (p3l + 1 < C3L) ? p3l + 1 : 0;
        p0r = (p0r + 1 < C0R) ? p0r + 1 : 0; p1r = (p1r + 1 < C1R) ? p1r + 1 : 0;
        p2r = (p2r + 1 < C2R) ? p2r + 1 : 0; p3r = (p3r + 1 < C3R) ? p3r + 1 : 0;

        float sL = vaddvq_f32(vyL);
        float b0l = a0l[pa0l]; a0l[pa0l] = sL + b0l * 0.5f; sL = b0l - sL * 0.5f; pa0l = (pa0l + 1 < A0L) ? pa0l + 1 : 0;
        float b1l = a1l[pa1l]; a1l[pa1l] = sL + b1l * 0.5f; sL = b1l - sL * 0.5f; pa1l = (pa1l + 1 < A1L) ? pa1l + 1 : 0;

        float sR = vaddvq_f32(vyR);
        float b0r = a0r[pa0r]; a0r[pa0r] = sR + b0r * 0.5f; sR = b0r - sR * 0.5f; pa0r = (pa0r + 1 < A0R) ? pa0r + 1 : 0;
        float b1r = a1r[pa1r]; a1r[pa1r] = sR + b1r * 0.5f; sR = b1r - sR * 0.5f; pa1r = (pa1r + 1 < A1R) ? pa1r + 1 : 0;

        out[2 * f]     = inL + sL * wet;
        out[2 * f + 1] = inR + sR * wet;
    }
    vst1q_f32(lpL_arr, lpL);
    vst1q_f32(lpR_arr, lpR);
#else
    static float lp0l, lp1l, lp2l, lp3l, lp0r, lp1r, lp2r, lp3r;
    static int p0l, p1l, p2l, p3l, pa0l, pa1l, p0r, p1r, p2r, p3r, pa0r, pa1r;
    for (int f = 0; f < frames; f++) {
        float inL = out[2 * f], inR = out[2 * f + 1];
        float x = (inL + inR) * 0.5f * 0.25f;
        float y0l = c0l[p0l]; lp0l = y0l * damp1 + lp0l * damp; c0l[p0l] = x + lp0l * fb; if (++p0l >= C0L) p0l = 0;
        float y1l = c1l[p1l]; lp1l = y1l * damp1 + lp1l * damp; c1l[p1l] = x + lp1l * fb; if (++p1l >= C1L) p1l = 0;
        float y2l = c2l[p2l]; lp2l = y2l * damp1 + lp2l * damp; c2l[p2l] = x + lp2l * fb; if (++p2l >= C2L) p2l = 0;
        float y3l = c3l[p3l]; lp3l = y3l * damp1 + lp3l * damp; c3l[p3l] = x + lp3l * fb; if (++p3l >= C3L) p3l = 0;
        float sL = y0l + y1l + y2l + y3l;
        float b0l = a0l[pa0l]; a0l[pa0l] = sL + b0l * 0.5f; sL = b0l - sL * 0.5f; if (++pa0l >= A0L) pa0l = 0;
        float b1l = a1l[pa1l]; a1l[pa1l] = sL + b1l * 0.5f; sL = b1l - sL * 0.5f; if (++pa1l >= A1L) pa1l = 0;

        float y0r = c0r[p0r]; lp0r = y0r * damp1 + lp0r * damp; c0r[p0r] = x + lp0r * fb; if (++p0r >= C0R) p0r = 0;
        float y1r = c1r[p1r]; lp1r = y1r * damp1 + lp1r * damp; c1r[p1r] = x + lp1r * fb; if (++p1r >= C1R) p1r = 0;
        float y2r = c2r[p2r]; lp2r = y2r * damp1 + lp2r * damp; c2r[p2r] = x + lp2r * fb; if (++p2r >= C2R) p2r = 0;
        float y3r = c3r[p3r]; lp3r = y3r * damp1 + lp3r * damp; c3r[p3r] = x + lp3r * fb; if (++p3r >= C3R) p3r = 0;
        float sR = y0r + y1r + y2r + y3r;
        float b0r = a0r[pa0r]; a0r[pa0r] = sR + b0r * 0.5f; sR = b0r - sR * 0.5f; if (++pa0r >= A0R) pa0r = 0;
        float b1r = a1r[pa1r]; a1r[pa1r] = sR + b1r * 0.5f; sR = b1r - sR * 0.5f; if (++pa1r >= A1R) pa1r = 0;

        out[2 * f]     = inL + sL * wet;
        out[2 * f + 1] = inR + sR * wet;
    }
#endif
}

void rt_signal_event(uint32_t handle);

static Buf *buf_of(uint32_t obj) {
    uint32_t i = MEM32(obj + 4);
    return i < MAX_BUFS ? bufs[i] : NULL;
}
#define BUF buf_of(THIS)

static int frame_bytes(Buf *b) { return b->channels * b->bits / 8; }

/* Streaming lookahead: how far ahead of the play cursor the game's write cursor sits.
 * The game refills its circular buffers in small chunks and expects a responsive thread:
 * at the old ~20 ms margin, the scene-load stalls (texture decompression, first shader
 * compiles, ETC2 transcodes) lap the write cursor and the mix callback replays the stale
 * chunk (looped beep) or goes silent. Default 350 ms (v0.5.6: 150 ms starved
 * 961 times in log-24, 300 ms still starved 278 times in log-25, 350 ms gave
 * 0 starved on intro->mirador in log-26); SH2_AUDIO_AHEAD_MS overrides the
 * STREAM margin without a rebuild (clamped 20..2000).
 * The margin is set by SIZE at creation (patch 0018), after two lock-pattern
 * heuristics failed on hardware: v0.5.2 counted >=2 FROMWRITECURSOR locks
 * (log-22: 2,109 real underruns on the 64 KB poll buffers -- SH2's streams
 * refill via explicit-offset locks, not cursor locks) and v0.5.3 counted
 * >=2 locks-while-playing (log-23: 597 underruns, all still 65,536 B --
 * the streams evidently refill while stopped, Stop->Lock->Play, or live
 * too short for the counter). What never failed: v0.5.1 gave every buffer
 * the capped margin -- zero underruns, cutscene voices confirmed good --
 * and only small one-shots broke (placement: the write cursor sits up to
 * size - 20 ms ahead; 146 ms on a 5.3 KB SFX buffer put samples far from
 * the play cursor: menu broken, intro stuck). So buffers >= 32768 B are
 * streams from birth (stream_mode = 1 in new_buffer) and get the
 * configured margin, capped at size - 20 ms so at least 20 ms stays
 * writable, from the first cursor query; smaller buffers keep the 20 ms
 * one-shot contract plus the 0016 lock-while-playing promotion for the
 * small streams that do refill during playback. Log-23 census (new
 * session, 474 buffers): every starving buffer was 65536 B (44 created,
 * flags 0x100e8); the 32-64 KB class held only 4 buffers (0x40290 pool
 * voice/ambience one-shots, the class v0.5.1 already ran at capped
 * margin without complaint) and every placement failure was in the
 * <=14600 B SFX pool (b_Lock's two-part wrap already handles the
 * overflow case). Accepted residual: a small one-shot re-locked while
 * playing (retrigger pattern) promotes after its 2nd retrigger -- later
 * retriggers get placement delay (noise-like retriggers barely audible;
 * menu blips fill-then-Play, unaffected).
 * Pre-filled loops are safe at 20 ms: ahead only affects future writes,
 * loop replay needs no refill.
 * Used identically by GetCurrentPosition and Lock: if the two ever disagree, the
 * game's write cursor and ours diverge. */
static int audio_ahead_ms(void) {
    static int ms = -1;
    if (ms < 0) {
        const char *e = getenv("SH2_AUDIO_AHEAD_MS");
        int v = e ? atoi(e) : 350;
        ms = v < 20 ? 20 : v > 2000 ? 2000 : v;
        rt_log("dsound: audio ahead margin %d ms", ms);
    }
    return ms;
}
static uint32_t audio_ahead_bytes(Buf *b) {
    uint32_t rate = b->freq ? b->freq : b->rate;
    uint32_t fb = frame_bytes(b);
    uint32_t minw = (uint32_t)((uint64_t)rate * 20 / 1000) * fb;  /* the old 20 ms contract */
    if (b->size <= minw) return 0;
    if (!b->stream_mode) return minw;  /* one-shot: write ~ play, samples land at playback start */
    uint32_t want = (uint32_t)((uint64_t)rate * audio_ahead_ms() / 1000) * fb;
    uint32_t cap = b->size - minw;     /* streams keep >= 20 ms of writable room */
    uint32_t half = b->size / 2;       /* never wrap write cursor into [play, write) on circular buffers */
    if (cap > half) cap = half;
    return want < cap ? want : cap;
}

/* Patch 0018: buffers at least this big are streams from birth (see the
 * margin comment above); smaller ones start as one-shots. The primary
 * buffer (size 4) is a one-shot by construction. */
static int is_stream_buffer(const Buf *b) {
    return b->size >= 32768u && b->channels == 2 && !(b->flags & 0x10u);
}

static float sample(Buf *b, uint32_t frame, int ch) {
    uint32_t off = frame * frame_bytes(b) + (b->channels > 1 ? ch : 0) * (b->bits / 8);
    if (b->bits == 16) return *(int16_t *)GPTR(b->mem + off) / 32768.0f;
    return (*(uint8_t *)GPTR(b->mem + off) - 128) / 128.0f;
}

static float sample_lerp(Buf *b, uint32_t p, uint32_t p1, float frac, int ch) {
    float s0 = sample(b, p, ch);
    if (frac == 0.0f) return s0;
    float s1 = sample(b, p1, ch);
    return s0 + (s1 - s0) * frac;
}

static int audio_log_on(void) {
    static int on = -1;
    if (on < 0) on = getenv("SH2_AUDIO_LOG") != NULL;
    return on;
}
static int audio_mono_on(void) {
    static int on = -1;
    if (on < 0) {
        const char *e = getenv("SH2_MONO");
        on = (!e || e[0] != '0') ? 1 : 0;
    }
    return on;
}

static float db_gain(int hundredths) { return hundredths <= -10000 ? 0 : powf(10.0f, hundredths / 2000.0f); }

/* Left/right 3D pan + smooth distance fade toward maxdist.
 * SH2 applies distance attenuation via SetVolume for some ambient sounds (which keep
 * the default maxdist=1e9f), while 3D SFX with a finite maxdist (e.g. footsteps) need
 * a smooth rolloff before hitting maxdist instead of a hard cliff to 0. */
static void gains_3d(Buf *b, float *gl, float *gr) {
    float dx = b->x, dy = b->y, dz = b->z;
    if (b->mode3d == 0) { dx -= lis_pos[0]; dy -= lis_pos[1]; dz -= lis_pos[2]; }
    float dist = sqrtf(dx * dx + dy * dy + dz * dz);
    float eff_max = (b->mode3d == 1 && (b->maxdist <= 0 || b->maxdist > 20.0f)) ? 20.0f : b->maxdist;
    float atten = 1.0f;
    if (eff_max > 0 && eff_max < 1e8f) {
        if (dist >= eff_max) {
            *gl = 0.0f;
            *gr = 0.0f;
            return;
        }
        float start = (b->mindist > 0 && b->mindist < eff_max) ? b->mindist : eff_max * 0.25f;
        if (dist > start) {
            float t = (dist - start) / (eff_max - start);
            float u = 1.0f - (t > 1.0f ? 1.0f : t);
            atten = u * u;
        }
    }
    float rx = lis_top[1] * lis_front[2] - lis_top[2] * lis_front[1];  /* right = up x front (left-handed) */
    float ry = lis_top[2] * lis_front[0] - lis_top[0] * lis_front[2];
    float rz = lis_top[0] * lis_front[1] - lis_top[1] * lis_front[0];
    float side = dist > 1e-4f ? (dx * rx + dy * ry + dz * rz) / dist : 0;
    *gl = atten * sqrtf(0.5f * (1 - side));
    *gr = atten * sqrtf(0.5f * (1 + side));
}

/* The movie soundtrack (bink.c): interleaved stereo at OUT_RATE, queued ahead and mixed over the
 * buffers. A FIFO, so sample k plays k / OUT_RATE after the first one, in step with the video clock. */
#define TRACK_FRAMES (OUT_RATE * 4)
static float track[TRACK_FRAMES * 2];
static uint32_t track_rd, track_wr;  /* frames read / written; wr - rd are queued */
static int track_paused;

void ds_track_write(const float *lr, int frames) {
    if (!mx) return;
    ds_lock();
    for (int f = 0; f < frames && track_wr - track_rd < TRACK_FRAMES; f++, track_wr++) {
        track[2 * (track_wr % TRACK_FRAMES)] = lr[2 * f];
        track[2 * (track_wr % TRACK_FRAMES) + 1] = lr[2 * f + 1];
    }
    ds_unlock();
}
void ds_track_clear(void) { if (mx) { ds_lock(); track_rd = track_wr; ds_unlock(); } }
void ds_track_pause(int on) { track_paused = on; }

/* One-shot sounds from files (the Enhanced Edition's extra WAVs, ee.c), mixed over the buffers. Host side, so
 * they keep playing when the game stops its buffers to load or save. A slot plays one sound at a time. */
static struct { char path[256]; float *pcm; uint32_t frames, pos; float gain; } extra[4];

void ds_play_wav(const char *path, int slot, float gain) {
    if (!mx || slot < 0 || slot >= 4) return;
    float *pcm = NULL;
    uint32_t frames = 0;
    int cached = !strcmp(extra[slot].path, path);
    if (!cached) {
        SDL_AudioSpec spec;
        Uint8 *raw;
        Uint32 len;
        SDL_AudioCVT cvt;
        if (!SDL_LoadWAV(path, &spec, &raw, &len)) { rt_log("dsound: %s: %s", path, SDL_GetError()); return; }
        if (SDL_BuildAudioCVT(&cvt, spec.format, spec.channels, spec.freq, AUDIO_F32SYS, 2, OUT_RATE) < 0) {
            SDL_FreeWAV(raw);
            return;
        }
        cvt.len = (int)len;
        cvt.buf = malloc((size_t)len * cvt.len_mult);
        memcpy(cvt.buf, raw, len);
        SDL_FreeWAV(raw);
        if (cvt.needed) SDL_ConvertAudio(&cvt);
        pcm = (float *)cvt.buf;
        frames = (uint32_t)(cvt.needed ? cvt.len_cvt : cvt.len) / 8;
    }
    ds_lock();
    if (!cached) {
        free(extra[slot].pcm);
        extra[slot].pcm = pcm;
        extra[slot].frames = frames;
        snprintf(extra[slot].path, sizeof extra[slot].path, "%s", path);
    }
    extra[slot].pos = 0;
    extra[slot].gain = gain;
    ds_unlock();
}

static void mix(void *ud, Uint8 *stream, int len) {
    (void)ud;
#ifdef __linux__
    static int aff_reset;
    if (!aff_reset) {
        aff_reset = 1;
        cpu_set_t set;
        CPU_ZERO(&set);
        long ncpu = sysconf(_SC_NPROCESSORS_ONLN);
        if (ncpu >= 4 && !getenv("SH2_NO_PIN")) CPU_SET(2, &set);
        else for (long c = 0; c < ncpu && c < CPU_SETSIZE; c++) CPU_SET(c, &set);
        pthread_setaffinity_np(pthread_self(), sizeof(set), &set);
    }
#endif
    float *out = (float *)stream;
    int frames = len / 8;
    memset(out, 0, len);
    SDL_LockMutex(mx);
    for (int f = 0; f < frames && !track_paused && track_rd != track_wr; f++, track_rd++) {
        out[2 * f] = track[2 * (track_rd % TRACK_FRAMES)];
        out[2 * f + 1] = track[2 * (track_rd % TRACK_FRAMES) + 1];
    }
    for (int i = 0; i < MAX_BUFS; i++) {
        Buf *b = bufs[i];
        if (!b || !b->playing || (b->flags & 1)) continue;
        uint32_t fb = (uint32_t)frame_bytes(b);
        uint32_t nframes = b->size / fb;
        double step = (double)(b->freq ? b->freq : b->rate) / OUT_RATE;
        double play_step = step * fb;
        float vol = db_gain(b->volume), gl = 1, gr = 1;
        if ((b->flags & 0x10) && b->mode3d != 2) gains_3d(b, &gl, &gr);
        else {
            gl = b->pan > 0 ? db_gain(-b->pan) : 1;
            gr = b->pan < 0 ? db_gain(b->pan) : 1;
        }
        float gain_l = vol * gl, gain_r = vol * gr;
        int muted = (gain_l == 0.0f && gain_r == 0.0f);
        int is_16 = (b->bits == 16);
        int mono = (b->channels == 1);
        const uint8_t *base = (const uint8_t *)GPTR(b->mem);
        int f = 0;
        if (muted && b->n_notify == 0 && b->pos + step * (double)frames < (double)nframes) {
            b->pos += step * (double)frames;
            b->play_abs += play_step * (double)frames;
            f = frames;
        }
#if defined(__aarch64__) || defined(_M_ARM64)
        if (!muted && is_16 && b->n_notify == 0 && b->fade_in == 0 && b->fade_out == 0) {
            if (step == 1.0) {
                uint32_t p0 = (uint32_t)b->pos;
                if (p0 + (uint32_t)frames <= nframes) {
                    float32x4_t vgl = vdupq_n_f32(gain_l * (1.0f / 32768.0f));
                    float32x4_t vgr = vdupq_n_f32(gain_r * (1.0f / 32768.0f));
                    const int16_t *src = (const int16_t *)(base + p0 * fb);
                    if (mono) {
                        for (; f + 4 <= frames; f += 4, src += 4) {
                            int32x4_t s32 = vmovl_s16(vld1_s16(src));
                            float32x4_t sf = vcvtq_f32_s32(s32);
                            float32x4x2_t o = vld2q_f32(out + 2 * f);
                            o.val[0] = vfmaq_f32(o.val[0], sf, vgl);
                            o.val[1] = vfmaq_f32(o.val[1], sf, vgr);
                            vst2q_f32(out + 2 * f, o);
                        }
                    } else {
                        for (; f + 4 <= frames; f += 4, src += 8) {
                            int16x4x2_t s16 = vld2_s16(src);
                            float32x4_t sl = vcvtq_f32_s32(vmovl_s16(s16.val[0]));
                            float32x4_t sr = vcvtq_f32_s32(vmovl_s16(s16.val[1]));
                            float32x4x2_t o = vld2q_f32(out + 2 * f);
                            o.val[0] = vfmaq_f32(o.val[0], sl, vgl);
                            o.val[1] = vfmaq_f32(o.val[1], sr, vgr);
                            vst2q_f32(out + 2 * f, o);
                        }
                    }
                    b->pos += f;
                    b->play_abs += play_step * f;
                }
            } else if (nframes > 1 && b->pos + step * (double)frames < (double)(nframes - 1)) {
                double start_pos = b->pos;
                float32x4_t vgl = vdupq_n_f32(gain_l * (1.0f / 32768.0f));
                float32x4_t vgr = vdupq_n_f32(gain_r * (1.0f / 32768.0f));
                const int16_t *src16 = (const int16_t *)base;
                if (mono) {
                    for (; f + 4 <= frames; f += 4) {
                        double pos0 = start_pos + step * (double)f;
                        double pos1 = pos0 + step;
                        double pos2 = pos0 + step * 2.0;
                        double pos3 = pos0 + step * 3.0;
                        uint32_t i0 = (uint32_t)pos0, i1 = (uint32_t)pos1, i2 = (uint32_t)pos2, i3 = (uint32_t)pos3;
                        float fracs[4] = {(float)(pos0 - i0), (float)(pos1 - i1), (float)(pos2 - i2), (float)(pos3 - i3)};
                        int16_t a0[4] = {src16[i0], src16[i1], src16[i2], src16[i3]};
                        int16_t a1[4] = {src16[i0 + 1], src16[i1 + 1], src16[i2 + 1], src16[i3 + 1]};
                        float32x4_t vs0 = vcvtq_f32_s32(vmovl_s16(vld1_s16(a0)));
                        float32x4_t vs1 = vcvtq_f32_s32(vmovl_s16(vld1_s16(a1)));
                        float32x4_t sf = vfmaq_f32(vs0, vsubq_f32(vs1, vs0), vld1q_f32(fracs));
                        float32x4x2_t o = vld2q_f32(out + 2 * f);
                        o.val[0] = vfmaq_f32(o.val[0], sf, vgl);
                        o.val[1] = vfmaq_f32(o.val[1], sf, vgr);
                        vst2q_f32(out + 2 * f, o);
                    }
                } else {
                    for (; f + 4 <= frames; f += 4) {
                        double pos0 = start_pos + step * (double)f;
                        double pos1 = pos0 + step;
                        double pos2 = pos0 + step * 2.0;
                        double pos3 = pos0 + step * 3.0;
                        uint32_t i0 = (uint32_t)pos0, i1 = (uint32_t)pos1, i2 = (uint32_t)pos2, i3 = (uint32_t)pos3;
                        float fracs[4] = {(float)(pos0 - i0), (float)(pos1 - i1), (float)(pos2 - i2), (float)(pos3 - i3)};
                        const int16_t *p_0 = src16 + i0 * 2, *p_1 = src16 + i1 * 2, *p_2 = src16 + i2 * 2, *p_3 = src16 + i3 * 2;
                        int16_t l0[4] = {p_0[0], p_1[0], p_2[0], p_3[0]};
                        int16_t l1[4] = {p_0[2], p_1[2], p_2[2], p_3[2]};
                        int16_t r0[4] = {p_0[1], p_1[1], p_2[1], p_3[1]};
                        int16_t r1[4] = {p_0[3], p_1[3], p_2[3], p_3[3]};
                        float32x4_t vf = vld1q_f32(fracs);
                        float32x4_t vl0 = vcvtq_f32_s32(vmovl_s16(vld1_s16(l0)));
                        float32x4_t vl1 = vcvtq_f32_s32(vmovl_s16(vld1_s16(l1)));
                        float32x4_t vr0 = vcvtq_f32_s32(vmovl_s16(vld1_s16(r0)));
                        float32x4_t vr1 = vcvtq_f32_s32(vmovl_s16(vld1_s16(r1)));
                        float32x4_t sl = vfmaq_f32(vl0, vsubq_f32(vl1, vl0), vf);
                        float32x4_t sr = vfmaq_f32(vr0, vsubq_f32(vr1, vr0), vf);
                        float32x4x2_t o = vld2q_f32(out + 2 * f);
                        o.val[0] = vfmaq_f32(o.val[0], sl, vgl);
                        o.val[1] = vfmaq_f32(o.val[1], sr, vgr);
                        vst2q_f32(out + 2 * f, o);
                    }
                }
                b->pos = start_pos + step * (double)f;
                b->play_abs += play_step * (double)f;
            }
        }
#endif
        for (; f < frames; f++) {
            uint32_t p = (uint32_t)b->pos;
            if (p >= nframes) {
                if (!b->looping) { b->playing = 0; b->pos = 0; break; }
                /* Real underrun only if a streaming buffer was actually refilled (not a pre-filled static loop)
                 * and the play cursor lapped the written data by a full buffer. */
                if (b->stream_mode && (b->written_abs > b->size || b->play_locks > 0) &&
                    b->play_abs >= (double)(b->written_abs + b->size)) b->underruns++;
                b->pos -= nframes;
                p = (uint32_t)b->pos;
            }
            uint32_t prev_byte = p * fb;
            if (!muted) {
                float frac = (float)(b->pos - p);
                uint32_t p1 = (p + 1 < nframes) ? (p + 1) : (b->looping ? 0 : p);
                const uint8_t *a0 = base + p * fb;
                const uint8_t *a1 = base + p1 * fb;
                float l, r;
                if (is_16) {
                    const int16_t *s0 = (const int16_t *)a0, *s1 = (const int16_t *)a1;
                    float l0 = s0[0] * (1.0f / 32768.0f);
                    l = (frac == 0.0f) ? l0 : l0 + (s1[0] * (1.0f / 32768.0f) - l0) * frac;
                    if (mono) {
                        r = l;
                    } else {
                        float r0 = s0[1] * (1.0f / 32768.0f);
                        r = (frac == 0.0f) ? r0 : r0 + (s1[1] * (1.0f / 32768.0f) - r0) * frac;
                    }
                } else {
                    float l0 = ((int)a0[0] - 128) * (1.0f / 128.0f);
                    l = (frac == 0.0f) ? l0 : l0 + (((int)a1[0] - 128) * (1.0f / 128.0f) - l0) * frac;
                    if (mono) {
                        r = l;
                    } else {
                        float r0 = ((int)a0[1] - 128) * (1.0f / 128.0f);
                        r = (frac == 0.0f) ? r0 : r0 + (((int)a1[1] - 128) * (1.0f / 128.0f) - r0) * frac;
                    }
                }
                float fg = 1.0f;
                if (b->fade_in > 0) {
                    fg *= (float)(97 - b->fade_in) * (1.0f / 96.0f);
                    b->fade_in--;
                }
                if (b->fade_out > 0) {
                    fg *= (float)b->fade_out * (1.0f / 96.0f);
                    b->fade_out--;
                    if (b->fade_out == 0) {
                        out[2 * f] += l * gain_l * fg;
                        out[2 * f + 1] += r * gain_r * fg;
                        b->playing = 0;
                        break;
                    }
                }
                out[2 * f] += l * gain_l * fg;
                out[2 * f + 1] += r * gain_r * fg;
            }
            b->pos += step;
            b->play_abs += play_step;
            if (b->n_notify) {
                uint32_t now_byte = ((uint32_t)b->pos % nframes) * fb;
                for (uint32_t n = 0; n < b->n_notify; n++) {  /* cursor crossed a notification offset */
                    uint32_t o = b->notify_off[n];
                    if (o == 0xFFFFFFFFu) continue;
                    if ((prev_byte <= o && o < now_byte) || (now_byte < prev_byte && (o >= prev_byte || o < now_byte)))
                        rt_signal_event(b->notify_ev[n]);
                }
            }
        }
        if (!b->playing)
            for (uint32_t n = 0; n < b->n_notify; n++)
                if (b->notify_off[n] == 0xFFFFFFFFu) rt_signal_event(b->notify_ev[n]);  /* DSBPN_OFFSETSTOP */
    }
    for (int k = 0; k < 4; k++)
        for (int f = 0; f < frames && extra[k].pos < extra[k].frames; f++, extra[k].pos++) {
            out[2 * f] += extra[k].pcm[2 * extra[k].pos] * extra[k].gain;
            out[2 * f + 1] += extra[k].pcm[2 * extra[k].pos + 1] * extra[k].gain;
        }
    SDL_UnlockMutex(mx);
    eax_reverb_process(out, frames);
    cri_adx_mix(out, frames);
    if (audio_mono_on()) {
        int f = 0;
#if defined(__aarch64__) || defined(_M_ARM64)
        float32x4_t vhalf = vdupq_n_f32(0.5f);
        for (; f + 4 <= frames; f += 4) {
            float32x4x2_t lr = vld2q_f32(out + 2 * f);
            float32x4_t m = vmulq_f32(vaddq_f32(lr.val[0], lr.val[1]), vhalf);
            lr.val[0] = m;
            lr.val[1] = m;
            vst2q_f32(out + 2 * f, lr);
        }
#endif
        for (; f < frames; f++) {
            float m = 0.5f * (out[2 * f] + out[2 * f + 1]);
            out[2 * f] = m;
            out[2 * f + 1] = m;
        }
    }
    {
        int total = frames * 2, i = 0;
#if defined(__aarch64__) || defined(_M_ARM64)
        float32x4_t vmin = vdupq_n_f32(-1.0f), vmax = vdupq_n_f32(1.0f);
        for (; i + 4 <= total; i += 4) {
            float32x4_t v = vld1q_f32(out + i);
            vst1q_f32(out + i, vmaxq_f32(vmin, vminq_f32(vmax, v)));
        }
#endif
        for (; i < total; i++) out[i] = out[i] > 1 ? 1 : out[i] < -1 ? -1 : out[i];
    }
    static FILE *wav;  /* debugging: SH2_WAV=file records the mix as raw float32 stereo at OUT_RATE */
    static int wav_checked;
    if (!wav_checked) { wav_checked = 1; if (getenv("SH2_WAV")) wav = fopen(getenv("SH2_WAV"), "wb"); }
    if (wav) fwrite(out, 8, frames, wav);
}

/* ---- IDirectSoundBuffer8 ---- */
static uint32_t new_buffer(uint32_t desc);

METHOD(b_QueryInterface, 3) {
    Buf *b = BUF;
    uint32_t d1 = MEM32(ARG(1));
    uint32_t r = d1 == 0x279AFA86u ? b->obj3d : d1 == 0xB0210783u ? b->objnotify
               : d1 == 0x31EFAC30u ? b->objks
               : d1 == 0x279AFA84u ? listener_obj : (d1 == 0x6825A449u || d1 == 0x279AFA85u) ? b->obj : 0;
    MEM32(ARG(2)) = r;
    if (r) b->refs++;
    return r ? 0 : 0x80004002u;
}

METHOD(ks_Get, 7) {
    uint32_t pdata = ARG(4), len = ARG(5), ret = ARG(6);
    if (pdata && len) memset(GPTR(pdata), 0, len);
    if (ret) MEM32(ret) = len;
    return 0;
}
METHOD(ks_Set, 5) {
    uint32_t prop_id = ARG(1), pdata = ARG(4), len = ARG(5);
    static int ks_logs = 0;
    if (pdata && len >= 4) {
        int32_t iv = (int32_t)MEM32(pdata);
        float fv = *(float *)GPTR(pdata);
        if (ks_logs < 32) {
            ks_logs++;
            rt_log("[eax] IKsPropertySet::Set prop=%u len=%u iv=%d fv=%.3f", prop_id, len, iv, fv);
        }
        if (prop_id == 1 && iv <= 0 && iv >= -10000) {
            float g = powf(10.0f, (float)iv / 2000.0f) * 0.35f;
            eax_wet = g > 0.35f ? 0.35f : (g < 0.04f ? 0.04f : g);
        } else if (prop_id == 5 && fv >= 0.1f && fv <= 20.0f) {
            float fb = 0.55f + (fv / 20.0f) * 0.35f;
            eax_fb = fb > 0.88f ? 0.88f : fb;
        } else if (prop_id == 0 && len >= 24) {
            int32_t room = (int32_t)MEM32(pdata);
            float decay = *(float *)GPTR(pdata + 16);
            if (room <= 0 && room >= -10000) {
                float g = powf(10.0f, (float)room / 2000.0f) * 0.35f;
                eax_wet = g > 0.35f ? 0.35f : (g < 0.04f ? 0.04f : g);
            }
            if (decay >= 0.1f && decay <= 20.0f) {
                float fb = 0.55f + (decay / 20.0f) * 0.35f;
                eax_fb = fb > 0.88f ? 0.88f : fb;
            }
        }
    }
    return 0;
}
METHOD(ks_QuerySupport, 3) {
    if (ARG(2)) MEM32(ARG(2)) = 3;  /* KSPROPERTY_SUPPORT_GET | SET */
    return 0;
}
METHOD(b_AddRef, 1) { return ++BUF->refs; }
METHOD(b_Release, 1) {
    Buf *b = BUF;
    if (!b || --b->refs > 0) return b ? b->refs : 0;
    ds_lock();
    bufs[MEM32(THIS + 4)] = NULL;
    ds_unlock();
    if (!(b->flags & 0x80000001u)) gfree(b->mem);  /* not the primary, not a duplicate */
    free(b);
    return 0;
}
METHOD(ks_AddRef, 1) { return THIS == listener_ks_obj ? 1 : b_AddRef_impl(); }
METHOD(ks_Release, 1) { return THIS == listener_ks_obj ? 1 : b_Release_impl(); }
static const ComEntry ks_vt[] = {
    {"IKsPropertySet::QueryInterface", b_QueryInterface}, {"IKsPropertySet::AddRef", ks_AddRef},
    {"IKsPropertySet::Release", ks_Release}, {"IKsPropertySet::Get", ks_Get},
    {"IKsPropertySet::Set", ks_Set}, {"IKsPropertySet::QuerySupport", ks_QuerySupport},
};
METHOD(b_GetCaps, 2) {
    Buf *b = BUF;
    MEM32(ARG(1) + 4) = b->flags;
    MEM32(ARG(1) + 8) = b->size;
    return 0;
}
METHOD(b_GetCurrentPosition, 3) {
    Buf *b = BUF;
    ds_lock();
    uint32_t play = b->size ? ((uint32_t)b->pos * frame_bytes(b)) % b->size : 0;
    if (b->underruns) {  /* reported from the game thread; the audio callback only counts (rt_log is not thread-safe there) */
        rt_log("dsound: buffer starved x%u (audio underrun, %u bytes)", b->underruns, b->size);
        b->underruns = 0;
    }
    ds_unlock();
    uint32_t ahead = audio_ahead_bytes(b);
    if (ARG(1)) MEM32(ARG(1)) = play;
    if (ARG(2)) MEM32(ARG(2)) = b->size ? (play + ahead) % b->size : 0;
    return 0;
}
METHOD(b_GetFormat, 4) {
    Buf *b = BUF;
    uint32_t w = ARG(1);
    if (ARG(3)) MEM32(ARG(3)) = 18;
    if (!w) return 0;
    *(uint16_t *)GPTR(w) = 1;
    *(uint16_t *)GPTR(w + 2) = b->channels;
    MEM32(w + 4) = b->rate;
    MEM32(w + 8) = b->rate * frame_bytes(b);
    *(uint16_t *)GPTR(w + 12) = frame_bytes(b);
    *(uint16_t *)GPTR(w + 14) = b->bits;
    if (ARG(2) >= 18) *(uint16_t *)GPTR(w + 16) = 0;
    return 0;
}
METHOD(b_GetVolume, 2) { Buf *b = BUF; if (b) MEM32(ARG(1)) = b->volume; return 0; }
METHOD(b_GetPan, 2) { Buf *b = BUF; if (b) MEM32(ARG(1)) = b->pan; return 0; }
METHOD(b_GetFrequency, 2) { Buf *b = BUF; if (b) MEM32(ARG(1)) = b->freq ? b->freq : b->rate; return 0; }
METHOD(b_GetStatus, 2) { Buf *b = BUF; MEM32(ARG(1)) = (b && b->playing && !b->fade_out) ? (1 | (b->looping ? 4 : 0)) : 0; return 0; }
/* Lock may wrap past the end: the second region starts at the buffer's beginning. */
METHOD(b_Lock, 8) {
    Buf *b = BUF;
    uint32_t off = ARG(1), n = ARG(2);
    if (ARG(7) & 2) n = b->size;                         /* DSBLOCK_ENTIREBUFFER */
    if (ARG(7) & 1) {                                    /* DSBLOCK_FROMWRITECURSOR */
        uint32_t ahead = audio_ahead_bytes(b);  /* same margin as GetCurrentPosition: the two must agree */
        off = ((uint32_t)b->pos * frame_bytes(b) + ahead) % (b->size ? b->size : 1);
    }
    if (n > b->size) n = b->size;
    off %= b->size ? b->size : 1;
    /* Adaptive promotion (patch 0016): a lock while the buffer is playing is a
     * streaming refill (see the margin comment above for why FROMWRITECURSOR
     * counting failed in v0.5.2). Placement above already used the
     * pre-promotion margin, so the write cursor never jumps between the game's
     * planning (GetCurrentPosition) and writing (Lock). b->playing is read
     * without mx like the lock_n/written_abs bookkeeping: a benign race at
     * worst promotes one refill early/late -- policy only, playback unaffected. */
    if (!(b->flags & 0x10u) && b->channels == 2 && b->playing && ++b->play_locks >= 2) b->stream_mode = 1;
    b->lock_off = off;  /* consumed by b_Unlock for written-bytes accounting (a second lock without unlock overwrites) */
    b->lock_n = n;
    uint32_t first = n < b->size - off ? n : b->size - off;
    MEM32(ARG(3)) = b->mem + off;
    MEM32(ARG(4)) = first;
    if (ARG(5)) MEM32(ARG(5)) = first < n ? b->mem : 0;
    if (ARG(6)) MEM32(ARG(6)) = n - first;
    return 0;
}
METHOD(b_Play, 4) {
    Buf *b = BUF;
    if (!b) return 0;
    ds_lock();
    if ((!b->playing || b->fade_out > 0) && !b->stream_mode) b->fade_in = 96;
    b->fade_out = 0;
    b->playing = 1;
    b->looping = ARG(3) & 1;
    ds_unlock();
    if (audio_log_on() && b->stream_mode)
        rt_log("[alog] ds_play slot=%u size=%u rate=%d loop=%d written=%llu",
               MEM32(THIS + 4), b->size, b->freq ? b->freq : b->rate, b->looping, (unsigned long long)b->written_abs);
    return 0;
}
METHOD(b_SetCurrentPosition, 2) {
    Buf *b = BUF;
    if (!b) return 0;
    ds_lock();
    uint32_t pos_bytes = b->size ? ARG(1) % b->size : 0;
    double np = (double)(pos_bytes / frame_bytes(b));
    b->play_abs += (np - b->pos) * frame_bytes(b);  /* rebase: keep play_abs in step with pos */
    b->pos = np;
    ds_unlock();
    return 0;
}
METHOD(b_SetFormat, 2) { return 0; }
METHOD(b_SetVolume, 2) { Buf *b = BUF; if (b) b->volume = (int32_t)ARG(1); return 0; }
METHOD(b_SetPan, 2) { Buf *b = BUF; if (b) b->pan = (int32_t)ARG(1); return 0; }
METHOD(b_SetFrequency, 2) { Buf *b = BUF; if (b) b->freq = ARG(1); return 0; }
METHOD(b_Stop, 1) {
    ds_lock();
    Buf *b = BUF;
    int fired = 0;  /* patch 0021: real DS signals DSBPN_OFFSETSTOP on explicit Stop too; ours only did on natural end in mix() -> cinematics waiting on the stop event hung with the voice still playing (WAV-verified on hardware 2026-11-12, bathroom/letter scene) */
    if (b) {
        if (b->playing && !b->stream_mode && b->n_notify == 0) b->fade_out = 96;
        else { b->playing = 0; b->fade_out = 0; }
        for (uint32_t n = 0; n < b->n_notify; n++)
            if (b->notify_off[n] == 0xFFFFFFFFu) { rt_signal_event(b->notify_ev[n]); fired = 1; }
    }
    ds_unlock();
    if (audio_log_on() && b && b->stream_mode)
        rt_log("[alog] ds_stop slot=%u size=%u fired=%d", MEM32(THIS + 4), b->size, fired);
    if (fired) rt_log("dsound: OFFSETSTOP signaled on Stop");
    return 0;
}
METHOD(b_Unlock, 5) {
    Buf *b = BUF;
    if (b) { b->written_abs += b->lock_n; b->lock_n = 0; }  /* no mx: the audio thread only reads it (aligned 64-bit) and Unlock must never wait on the mix */
    return 0;
}
METHOD(b_Restore, 1) { return 0; }

static const ComEntry buf_vt[] = {
    {"IDirectSoundBuffer8::QueryInterface", b_QueryInterface}, {"IDirectSoundBuffer8::AddRef", b_AddRef},
    {"IDirectSoundBuffer8::Release", b_Release}, {"IDirectSoundBuffer8::GetCaps", b_GetCaps},
    {"IDirectSoundBuffer8::GetCurrentPosition", b_GetCurrentPosition}, {"IDirectSoundBuffer8::GetFormat", b_GetFormat},
    {"IDirectSoundBuffer8::GetVolume", b_GetVolume}, {"IDirectSoundBuffer8::GetPan", b_GetPan},
    {"IDirectSoundBuffer8::GetFrequency", b_GetFrequency}, {"IDirectSoundBuffer8::GetStatus", b_GetStatus},
    {"IDirectSoundBuffer8::Initialize", NULL}, {"IDirectSoundBuffer8::Lock", b_Lock},
    {"IDirectSoundBuffer8::Play", b_Play}, {"IDirectSoundBuffer8::SetCurrentPosition", b_SetCurrentPosition},
    {"IDirectSoundBuffer8::SetFormat", b_SetFormat}, {"IDirectSoundBuffer8::SetVolume", b_SetVolume},
    {"IDirectSoundBuffer8::SetPan", b_SetPan}, {"IDirectSoundBuffer8::SetFrequency", b_SetFrequency},
    {"IDirectSoundBuffer8::Stop", b_Stop}, {"IDirectSoundBuffer8::Unlock", b_Unlock},
    {"IDirectSoundBuffer8::Restore", b_Restore}, {"IDirectSoundBuffer8::SetFX", NULL},
    {"IDirectSoundBuffer8::AcquireResources", NULL}, {"IDirectSoundBuffer8::GetObjectInPath", NULL},
};

/* ---- IDirectSound3DBuffer8 and IDirectSoundNotify: share the buffer's slot at +4 ---- */
METHOD(s3_AddRef, 1) { return ++BUF->refs; }
METHOD(s3_Release, 1) { return --BUF->refs; }
METHOD(s3_QueryInterface, 3) { return b_QueryInterface_impl(); }
METHOD(s3_SetPosition, 5) { Buf *b = BUF; b->x = ARGF(1); b->y = ARGF(2); b->z = ARGF(3); return 0; }
METHOD(s3_SetMinDistance, 3) { BUF->mindist = ARGF(1); return 0; }
METHOD(s3_SetMaxDistance, 3) {
    Buf *b = BUF;
    b->maxdist = ARGF(1);
    if (audio_log_on()) rt_log("[alog] ds_3d maxdist slot=%u min=%.2f max=%.2f mode=%d", MEM32(THIS + 4), b->mindist, b->maxdist, b->mode3d);
    return 0;
}
METHOD(s3_SetMode, 3) {
    Buf *b = BUF;
    b->mode3d = ARG(1);
    if (audio_log_on()) rt_log("[alog] ds_3d mode slot=%u mode=%d max=%.2f", MEM32(THIS + 4), b->mode3d, b->maxdist);
    return 0;
}
METHOD(s3_Nop3, 3) { return 0; }
METHOD(s3_Nop4, 4) { return 0; }
METHOD(s3_Nop5, 5) { return 0; }
/* DS3DBUFFER: dwSize, vPosition, vVelocity, dwInsideConeAngle, dwOutsideConeAngle, vConeOrientation,
 * lConeOutsideVolume, flMinDistance, flMaxDistance, dwMode. */
METHOD(s3_SetAllParameters, 3) {
    Buf *b = BUF;
    uint32_t p = ARG(1);
    b->x = MEMF(p + 4); b->y = MEMF(p + 8); b->z = MEMF(p + 12);
    b->mindist = MEMF(p + 52); b->maxdist = MEMF(p + 56); b->mode3d = MEM32(p + 60);
    return 0;
}
static const ComEntry s3_vt[] = {
    {"IDirectSound3DBuffer8::QueryInterface", s3_QueryInterface}, {"IDirectSound3DBuffer8::AddRef", s3_AddRef},
    {"IDirectSound3DBuffer8::Release", s3_Release}, {"IDirectSound3DBuffer8::GetAllParameters", NULL},
    {"IDirectSound3DBuffer8::GetConeAngles", NULL}, {"IDirectSound3DBuffer8::GetConeOrientation", NULL},
    {"IDirectSound3DBuffer8::GetConeOutsideVolume", NULL}, {"IDirectSound3DBuffer8::GetMaxDistance", NULL},
    {"IDirectSound3DBuffer8::GetMinDistance", NULL}, {"IDirectSound3DBuffer8::GetMode", NULL},
    {"IDirectSound3DBuffer8::GetPosition", NULL}, {"IDirectSound3DBuffer8::GetVelocity", NULL},
    {"IDirectSound3DBuffer8::SetAllParameters", s3_SetAllParameters}, {"IDirectSound3DBuffer8::SetConeAngles", s3_Nop4},
    {"IDirectSound3DBuffer8::SetConeOrientation", s3_Nop5}, {"IDirectSound3DBuffer8::SetConeOutsideVolume", s3_Nop3},
    {"IDirectSound3DBuffer8::SetMaxDistance", s3_SetMaxDistance}, {"IDirectSound3DBuffer8::SetMinDistance", s3_SetMinDistance},
    {"IDirectSound3DBuffer8::SetMode", s3_SetMode}, {"IDirectSound3DBuffer8::SetPosition", s3_SetPosition},
    {"IDirectSound3DBuffer8::SetVelocity", s3_Nop5},
};

METHOD(n_SetNotificationPositions, 3) {
    Buf *b = BUF;
    ds_lock();
    b->n_notify = ARG(1) < 32 ? ARG(1) : 32;
    for (uint32_t i = 0; i < b->n_notify; i++) {
        b->notify_off[i] = MEM32(ARG(2) + 8 * i);
        b->notify_ev[i] = MEM32(ARG(2) + 8 * i + 4);
    }
    ds_unlock();
    return 0;
}
static const ComEntry notify_vt[] = {
    {"IDirectSoundNotify::QueryInterface", s3_QueryInterface}, {"IDirectSoundNotify::AddRef", s3_AddRef},
    {"IDirectSoundNotify::Release", s3_Release}, {"IDirectSoundNotify::SetNotificationPositions", n_SetNotificationPositions},
};

/* ---- IDirectSound3DListener8 ---- */
METHOD(l_QueryInterface, 3) {
    uint32_t d1 = MEM32(ARG(1));
    uint32_t r = d1 == 0x31EFAC30u ? listener_ks_obj : d1 == 0x279AFA84u ? listener_obj : 0;
    MEM32(ARG(2)) = r;
    return r ? 0 : 0x80004002u;
}
METHOD(l_AddRef, 1) { return 1; }
METHOD(l_Release, 1) { return 0; }
METHOD(l_SetPosition, 5) { lis_pos[0] = ARGF(1); lis_pos[1] = ARGF(2); lis_pos[2] = ARGF(3); return 0; }
METHOD(l_SetOrientation, 8) {
    for (int i = 0; i < 3; i++) { lis_front[i] = ARGF(1 + i); lis_top[i] = ARGF(4 + i); }
    return 0;
}
METHOD(l_SetRolloffFactor, 3) { rolloff = ARGF(1); return 0; }
METHOD(l_Nop3, 3) { return 0; }
METHOD(l_Nop5, 5) { return 0; }
METHOD(l_Commit, 1) { return 0; }
METHOD(l_SetAllParameters, 3) {
    uint32_t p = ARG(1);  /* DS3DLISTENER: dwSize, vPosition, vVelocity, vOrientFront, vOrientTop, distance, rolloff, doppler */
    for (int i = 0; i < 3; i++) { lis_pos[i] = MEMF(p + 4 + 4 * i); lis_front[i] = MEMF(p + 28 + 4 * i); lis_top[i] = MEMF(p + 40 + 4 * i); }
    rolloff = MEMF(p + 56);
    return 0;
}
static const ComEntry listener_vt[] = {
    {"IDirectSound3DListener8::QueryInterface", l_QueryInterface}, {"IDirectSound3DListener8::AddRef", l_AddRef},
    {"IDirectSound3DListener8::Release", l_Release}, {"IDirectSound3DListener8::GetAllParameters", NULL},
    {"IDirectSound3DListener8::GetDistanceFactor", NULL}, {"IDirectSound3DListener8::GetDopplerFactor", NULL},
    {"IDirectSound3DListener8::GetOrientation", NULL}, {"IDirectSound3DListener8::GetPosition", NULL},
    {"IDirectSound3DListener8::GetRolloffFactor", NULL}, {"IDirectSound3DListener8::GetVelocity", NULL},
    {"IDirectSound3DListener8::SetAllParameters", l_SetAllParameters},
    {"IDirectSound3DListener8::SetDistanceFactor", l_Nop3}, {"IDirectSound3DListener8::SetDopplerFactor", l_Nop3},
    {"IDirectSound3DListener8::SetOrientation", l_SetOrientation}, {"IDirectSound3DListener8::SetPosition", l_SetPosition},
    {"IDirectSound3DListener8::SetRolloffFactor", l_SetRolloffFactor}, {"IDirectSound3DListener8::SetVelocity", l_Nop5},
    {"IDirectSound3DListener8::CommitDeferredSettings", l_Commit},
};

/* ---- IDirectSound8 ---- */

/* DSBUFFERDESC: dwSize, dwFlags, dwBufferBytes, dwReserved, lpwfxFormat. */
static uint32_t new_buffer(uint32_t desc) {
    uint32_t flags = MEM32(desc + 4), wfx = MEM32(desc + 16);
    if ((flags & 1) && primary_obj) return primary_obj;
    Buf *b = calloc(1, sizeof *b);
    b->flags = flags;
    if (flags & 1) {  /* the primary buffer is never mixed; its 3D listener is what matters */
        b->size = 4; b->channels = 2; b->rate = OUT_RATE; b->bits = 16;
    } else {
        b->size = MEM32(desc + 8);
        b->channels = *(uint16_t *)GPTR(wfx + 2);
        b->rate = MEM32(wfx + 4);
        b->bits = *(uint16_t *)GPTR(wfx + 14);
    }
    b->stream_mode = is_stream_buffer(b);  /* big stereo non-3D buffers are streams from birth */
    b->mem = galloc(b->size);
    if (b->bits == 8) memset(GPTR(b->mem), 0x80, b->size);
    if (rt_trace || getenv("SH2_WAV"))
        rt_log("sound buffer: %u bytes, %d ch, %d Hz, %d bit, flags %X", b->size, b->channels, b->rate, b->bits, flags);
    if (rt_trace)
        rt_log("dsound: buffer created size=%u rate=%d ch=%d bits=%d flags=%08x notify=%u", b->size, b->rate, b->channels, b->bits, b->flags, b->n_notify);
    b->refs = 1;
    b->maxdist = 1e9f;
    b->mindist = 1;
    ds_lock();
    int slot = -1;
    for (int i = 0; i < MAX_BUFS && slot < 0; i++) if (!bufs[i]) slot = i;
    if (slot < 0) rt_fatal("too many sound buffers");
    bufs[slot] = b;
    ds_unlock();
    if (audio_log_on())
        rt_log("[alog] ds_create slot=%d size=%u rate=%d ch=%d bits=%d flags=%08X stream=%d",
               slot, b->size, b->rate, b->channels, b->bits, flags, b->stream_mode);
    b->obj = com_new(vt_buf, 16);
    b->obj3d = com_new(vt_3d, 16);
    b->objnotify = com_new(vt_notify, 16);
    b->objks = com_new(vt_ks, 16);
    MEM32(b->obj + 4) = MEM32(b->obj3d + 4) = MEM32(b->objnotify + 4) = MEM32(b->objks + 4) = slot;
    if (flags & 1) primary_obj = b->obj;
    return b->obj;
}

/* IDirectSound and IDirectSound8 are the same object here (the movie player asks for IDirectSound). */
METHOD(ds_QueryInterface, 3) {
    uint32_t d1 = MEM32(ARG(1)), ok = d1 == 0x279AFA83u || d1 == 0xC50A7E93u;
    MEM32(ARG(2)) = ok ? THIS : 0;
    return ok ? 0 : 0x80004002u;
}
METHOD(ds_AddRef, 1) { return 1; }
METHOD(ds_Release, 1) { return 0; }
METHOD(ds_CreateSoundBuffer, 4) { MEM32(ARG(2)) = new_buffer(ARG(1)); return 0; }
METHOD(ds_GetCaps, 2) { memset(GPTR(ARG(1) + 4), 0, 92); MEM32(ARG(1) + 4) = 0xF5F; return 0; }
METHOD(ds_DuplicateSoundBuffer, 3) {
    Buf *src = buf_of(ARG(1));
    if (!src) return 0x80070057u;
    uint32_t wfx = galloc(18), desc = galloc(36);
    *(uint16_t *)GPTR(wfx) = 1;
    *(uint16_t *)GPTR(wfx + 2) = src->channels;
    MEM32(wfx + 4) = src->rate;
    *(uint16_t *)GPTR(wfx + 14) = src->bits;
    MEM32(desc + 4) = src->flags;
    MEM32(desc + 8) = src->size;
    MEM32(desc + 16) = wfx;
    uint32_t o = new_buffer(desc);
    Buf *d = buf_of(o);
    gfree(d->mem);
    d->mem = src->mem;   /* duplicates share the sample memory */
    d->flags |= 1u << 31;
    gfree(wfx);
    gfree(desc);
    MEM32(ARG(2)) = o;
    return 0;
}
METHOD(ds_SetCooperativeLevel, 3) { return 0; }
METHOD(ds_Compact, 1) { return 0; }
METHOD(ds_GetSpeakerConfig, 2) { MEM32(ARG(1)) = audio_mono_on() ? 2 : 4; return 0; }  /* mono or stereo */
METHOD(ds_SetSpeakerConfig, 2) { return 0; }

static const ComEntry ds_vt[] = {
    {"IDirectSound8::QueryInterface", ds_QueryInterface}, {"IDirectSound8::AddRef", ds_AddRef},
    {"IDirectSound8::Release", ds_Release}, {"IDirectSound8::CreateSoundBuffer", ds_CreateSoundBuffer},
    {"IDirectSound8::GetCaps", ds_GetCaps}, {"IDirectSound8::DuplicateSoundBuffer", ds_DuplicateSoundBuffer},
    {"IDirectSound8::SetCooperativeLevel", ds_SetCooperativeLevel}, {"IDirectSound8::Compact", ds_Compact},
    {"IDirectSound8::GetSpeakerConfig", ds_GetSpeakerConfig}, {"IDirectSound8::SetSpeakerConfig", ds_SetSpeakerConfig},
    {"IDirectSound8::Initialize", NULL}, {"IDirectSound8::VerifyCertification", NULL},
};

/* DirectSoundCreate8(guid, out, outer), DSOUND.dll ordinal 11. */
WINAPI(DirectSoundCreate8, "DSOUND#11", 3) {
    if (!ds_obj) {
        mx = SDL_CreateMutex();
        vt_ds = com_vtable(ds_vt, sizeof ds_vt / sizeof *ds_vt);
        vt_buf = com_vtable(buf_vt, sizeof buf_vt / sizeof *buf_vt);
        vt_3d = com_vtable(s3_vt, sizeof s3_vt / sizeof *s3_vt);
        vt_notify = com_vtable(notify_vt, sizeof notify_vt / sizeof *notify_vt);
        vt_listener = com_vtable(listener_vt, sizeof listener_vt / sizeof *listener_vt);
        vt_ks = com_vtable(ks_vt, sizeof ks_vt / sizeof *ks_vt);
        ds_obj = com_new(vt_ds, 8);
        listener_obj = com_new(vt_listener, 8);
        listener_ks_obj = com_new(vt_ks, 8);
        SDL_InitSubSystem(SDL_INIT_AUDIO);
        SDL_AudioSpec want = {.freq = OUT_RATE, .format = AUDIO_F32SYS, .channels = 2, .samples = 512, .callback = mix}, have;
        audio = SDL_OpenAudioDevice(NULL, 0, &want, &have, 0);
        if (audio) SDL_PauseAudioDevice(audio, 0);
        else rt_log("no audio device: %s", SDL_GetError());
    }
    MEM32(ARG(1)) = ds_obj;
    return 0;
}
