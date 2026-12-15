/* Native CRI ADX / AIXP / AFS decoder & mixer for SH2 (bypasses x86 CRI + DirectSound 64KB ring buffers). */
#define _GNU_SOURCE
#include "cri_adx.h"
#include "../runtime/rt.h"
#include <math.h>
#include <pthread.h>
#include <sched.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#ifdef __ARM_NEON
#include <arm_neon.h>
#endif

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif
#ifndef M_SQRT2
#define M_SQRT2 1.41421356237309504880
#endif

#define OUT_RATE       44100
#define MAX_ADX_SLOTS  16
#define MAX_AIXP_TRACKS 8
#define MAX_AFS_PARTS  4
#define RING_FRAMES    65536u
#define RING_MASK      (RING_FRAMES - 1u)

#define ADXT_STAT_STOP     0
#define ADXT_STAT_DECINFO  1
#define ADXT_STAT_PREP     2
#define ADXT_STAT_PLAYING  3
#define ADXT_STAT_DECEND   4
#define ADXT_STAT_PLAYEND  5

typedef struct {
    int in_use;
    int active;
    int stat;               /* ADXT_STAT_* */
    int is_pcm;             /* 1 = RIFF WAVE PCM inside voice.afs (sh2e) */
    int bits;               /* 8 or 16 when is_pcm */
    int channels;
    int rate;
    int32_t c1, c2;
    int32_t prev1[2], prev2[2];
    uint32_t total_samples;
    uint32_t decoded_samples;
    uint32_t data_off;      /* file offset where ADX blocks start (standalone ADX/AFS) */
    uint32_t file_base;     /* partition base offset (0 for standalone files) */
    uint32_t file_end;      /* partition end offset (or file size) */
    uint32_t cur_off;       /* current file read offset */
    int loop_enabled;
    uint32_t loop_start_sample;
    uint32_t loop_start_byte;
    uint32_t loop_end_sample;
    uint32_t loop_end_byte;
    int vol_db;             /* tenths of dB, [-999, 0] */
    float gain;
    FILE *fp;               /* non-NULL for standalone ADX/AFS streams */
    int aixp_owner;         /* >=0 if fed by AixpState[aixp_owner] */

    /* SPSC-like stereo int16 ring buffer protected by adx_mx */
    int16_t *ring;          /* RING_FRAMES * 2 */
    uint64_t wr_frames;
    uint64_t rd_frames;
    double rd_frac;
    int eof_reached;
} AdxSlot;

typedef struct {
    int in_use;
    int active;
    int stat;               /* 0=stop, 1=playing, 3=stopped/end (SH2 waits for 3 or 0) */
    int loop_sw;
    int num_tracks;
    int track_slot[MAX_AIXP_TRACKS];
    FILE *fp;
    uint32_t first_chunk_off;
    uint32_t cur_off;
    uint32_t file_size;
    int eof_reached;
} AixpState;

typedef struct {
    uint32_t off;
    uint32_t size;
} AfsEntry;

typedef struct {
    int loaded;
    char path[512];
    uint32_t count;
    AfsEntry *entries;
} AfsPart;

static AdxSlot g_slots[MAX_ADX_SLOTS];
static AixpState g_aixp;
static AfsPart g_afs[MAX_AFS_PARTS];

static pthread_mutex_t g_mx = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t g_cv = PTHREAD_COND_INITIALIZER;
static pthread_t g_worker;
static int g_worker_started;
static int g_worker_quit;

static inline uint16_t be16(const uint8_t *p) { return ((uint16_t)p[0] << 8) | p[1]; }
static inline uint32_t be32(const uint8_t *p) {
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | p[3];
}
static inline uint16_t le16(const uint8_t *p) { return (uint16_t)p[0] | ((uint16_t)p[1] << 8); }
static inline uint32_t le32(const uint8_t *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

int cri_adx_enabled(void) {
    static int enabled = -1;
    if (enabled < 0) {
        const char *e = getenv("SH2_LEGACY_ADX");
        enabled = !(e && atoi(e) != 0);
    }
    return enabled;
}

static float adx_vol_to_gain(int vol_db) {
    if (vol_db <= -999) return 0.0f;
    if (vol_db >= 0) return 1.0f;
    return powf(10.0f, (float)vol_db / 200.0f);
}

static void adx_compute_coeffs(AdxSlot *s, int hp_freq) {
    if (s->rate <= 0 || hp_freq <= 0) {
        s->c1 = 0;
        s->c2 = 0;
        return;
    }
    double z = cos(2.0 * M_PI * (double)hp_freq / (double)s->rate);
    double a = M_SQRT2 - z;
    double b = M_SQRT2 - 1.0;
    double disc = (a + b) * (a - b);
    double c = (disc > 0.0) ? (a - sqrt(disc)) / b : 0.0;
    s->c1 = (int32_t)floor(2.0 * c * 4096.0);
    s->c2 = -(int32_t)floor(c * c * 4096.0);
}

static int wav_parse_header(AdxSlot *s, FILE *fp, uint32_t base, uint32_t size) {
    uint8_t buf[256];
    fseek(fp, (long)base, SEEK_SET);
    size_t got = fread(buf, 1, size < sizeof(buf) ? size : sizeof(buf), fp);
    if (got < 44 || memcmp(buf, "RIFF", 4) != 0 || memcmp(buf + 8, "WAVE", 4) != 0) return 0;
    uint32_t pos = 12;
    int fmt_ok = 0;
    uint16_t ch = 0, bits = 0;
    uint32_t rate = 0, data_off = 0, data_sz = 0;
    while (pos + 8 <= got) {
        const uint8_t *c = buf + pos;
        uint32_t csz = le32(c + 4);
        if (memcmp(c, "fmt ", 4) == 0 && pos + 8 + 16 <= got) {
            uint16_t tag = le16(c + 8);
            ch = le16(c + 10);
            rate = le32(c + 12);
            bits = le16(c + 22);
            if (tag == 1 && (ch == 1 || ch == 2) && rate > 0 && (bits == 8 || bits == 16))
                fmt_ok = 1;
        } else if (memcmp(c, "data", 4) == 0) {
            data_off = pos + 8u;
            data_sz = csz;
            break;
        }
        pos += 8u + csz + (csz & 1u);
    }
    if (!fmt_ok || !data_off || data_off >= size) return 0;
    if (data_off + data_sz > size) data_sz = size - data_off;
    s->is_pcm = 1;
    s->channels = (int)ch;
    s->bits = (int)bits;
    s->rate = (int)rate;
    s->data_off = data_off;
    s->total_samples = data_sz / ((uint32_t)ch * ((uint32_t)bits / 8u));
    s->loop_enabled = 0;
    s->decoded_samples = 0;
    return 1;
}

static int adx_parse_header(AdxSlot *s, const uint8_t *hdr, size_t len) {
    if (len < 24 || hdr[0] != 0x80 || hdr[1] != 0x00) return 0;
    s->is_pcm = 0;
    s->bits = 4;
    uint32_t copyright_off = be16(hdr + 2) + 4u;
    if (hdr[4] != 3 || hdr[5] != 18 || hdr[6] != 4) return 0;  /* ADX standard 18-byte 4-bit blocks */
    int ch = hdr[7];
    if (ch < 1 || ch > 2) return 0;
    uint32_t rate = be32(hdr + 8);
    if (rate == 0) return 0;
    s->channels = ch;
    s->rate = (int)rate;
    s->total_samples = be32(hdr + 12);
    int hp_freq = be16(hdr + 16);
    int ver = hdr[18];
    s->data_off = copyright_off;
    s->loop_enabled = 0;
    s->loop_start_sample = 0;
    s->loop_start_byte = copyright_off;
    s->loop_end_sample = s->total_samples;
    s->loop_end_byte = 0;
    if (ver == 3 && len >= 0x2C && copyright_off >= 0x2C) {
        if (be32(hdr + 0x18)) {
            s->loop_enabled = 1;
            s->loop_start_sample = be32(hdr + 0x1C);
            s->loop_start_byte = be32(hdr + 0x20);
            s->loop_end_sample = be32(hdr + 0x24);
            s->loop_end_byte = be32(hdr + 0x28);
        }
    } else if (ver == 4 && len >= 0x38 && copyright_off >= 0x38) {
        if (be32(hdr + 0x24)) {
            s->loop_enabled = 1;
            s->loop_start_sample = be32(hdr + 0x28);
            s->loop_start_byte = be32(hdr + 0x2C);
            s->loop_end_sample = be32(hdr + 0x30);
            s->loop_end_byte = be32(hdr + 0x34);
        }
    }
    adx_compute_coeffs(s, hp_freq);
    s->prev1[0] = s->prev2[0] = 0;
    s->prev1[1] = s->prev2[1] = 0;
    s->decoded_samples = 0;
    return 1;
}

static void adx_decode_block(AdxSlot *s, const uint8_t *blk, int ch, int16_t out[32]) {
    int32_t scale = ((int16_t)be16(blk)) + 1;
    int32_t p1 = s->prev1[ch], p2 = s->prev2[ch];
    int32_t c1 = s->c1, c2 = s->c2;
    const uint8_t *nib = blk + 2;
    for (int i = 0; i < 16; i++) {
        uint8_t b = nib[i];
        int32_t d0 = (int32_t)(b >> 4);
        if (d0 >= 8) d0 -= 16;
        int32_t v0 = d0 * scale + ((c1 * p1 + c2 * p2) >> 12);
        if (v0 > 32767) v0 = 32767; else if (v0 < -32768) v0 = -32768;
        p2 = p1; p1 = v0;
        out[i * 2] = (int16_t)v0;

        int32_t d1 = (int32_t)(b & 0x0F);
        if (d1 >= 8) d1 -= 16;
        int32_t v1 = d1 * scale + ((c1 * p1 + c2 * p2) >> 12);
        if (v1 > 32767) v1 = 32767; else if (v1 < -32768) v1 = -32768;
        p2 = p1; p1 = v1;
        out[i * 2 + 1] = (int16_t)v1;
    }
    s->prev1[ch] = p1;
    s->prev2[ch] = p2;
}

static void adx_push_blocks(AdxSlot *s, const uint8_t *data, uint32_t nblocks) {
    int16_t ch_pcm[2][32];
    int16_t *ring = s->ring;
    uint32_t bstride = (uint32_t)s->channels * 18u;
    for (uint32_t b = 0; b < nblocks; b++) {
        const uint8_t *blk = data + b * bstride;
        for (int c = 0; c < s->channels; c++)
            adx_decode_block(s, blk + c * 18, c, ch_pcm[c]);
        uint32_t take = 32;
        if (s->total_samples && s->decoded_samples < s->total_samples) {
            uint32_t rem = s->total_samples - s->decoded_samples;
            if (rem < take) take = rem;
        } else if (s->total_samples && s->decoded_samples >= s->total_samples) {
            take = 0;
        }
        uint64_t wr = s->wr_frames;
        for (uint32_t i = 0; i < take; i++) {
            uint32_t idx = (uint32_t)((wr + i) & RING_MASK) * 2u;
            ring[idx] = ch_pcm[0][i];
            ring[idx + 1] = (s->channels == 2) ? ch_pcm[1][i] : ch_pcm[0][i];
        }
        s->wr_frames = wr + take;
        s->decoded_samples += take;
    }
}

static void slot_reset_stream(AdxSlot *s) {
    if (s->fp) { fclose(s->fp); s->fp = NULL; }
    s->active = 0;
    s->eof_reached = 0;
    s->wr_frames = 0;
    s->rd_frames = 0;
    s->rd_frac = 0.0;
    s->decoded_samples = 0;
    s->prev1[0] = s->prev2[0] = 0;
    s->prev1[1] = s->prev2[1] = 0;
}

static void ensure_slot_ring(AdxSlot *s) {
    if (!s->ring) s->ring = calloc(RING_FRAMES * 2u, sizeof(int16_t));
}

static void worker_pump_slot(int idx) {
    AdxSlot *s = &g_slots[idx];
    if (!s->active || !s->fp || s->eof_reached || s->aixp_owner >= 0) return;

    uint64_t buffered = s->wr_frames - s->rd_frames;
    if (buffered >= RING_FRAMES - 4096u) return;

    if (s->is_pcm) {
        uint32_t fbytes = (uint32_t)s->channels * ((uint32_t)s->bits / 8u);
        uint32_t end_off = s->file_base + s->data_off + s->total_samples * fbytes;
        if (end_off > s->file_end) end_off = s->file_end;
        if (s->cur_off >= end_off) { s->eof_reached = 1; return; }
        uint32_t avail_frames = (end_off - s->cur_off) / fbytes;
        if (avail_frames == 0) { s->eof_reached = 1; return; }
        uint32_t want = avail_frames < 2048u ? avail_frames : 2048u;
        uint8_t pbuf[2048 * 4];
        FILE *fp = s->fp;
        uint32_t cur_off = s->cur_off;
        pthread_mutex_unlock(&g_mx);
        fseek(fp, (long)cur_off, SEEK_SET);
        size_t got = fread(pbuf, 1, (size_t)want * fbytes, fp);
        pthread_mutex_lock(&g_mx);
        if (!s->active || s->fp != fp) return;
        uint32_t got_frames = (uint32_t)(got / fbytes);
        if (got_frames == 0) { s->eof_reached = 1; return; }
        int16_t *ring = s->ring;
        uint64_t wr = s->wr_frames;
        if (s->bits == 16) {
            const int16_t *src = (const int16_t *)pbuf;
            if (s->channels == 2) {
                for (uint32_t i = 0; i < got_frames; i++) {
                    uint32_t idx = (uint32_t)((wr + i) & RING_MASK) * 2u;
                    ring[idx] = src[i * 2];
                    ring[idx + 1] = src[i * 2 + 1];
                }
            } else {
                for (uint32_t i = 0; i < got_frames; i++) {
                    uint32_t idx = (uint32_t)((wr + i) & RING_MASK) * 2u;
                    ring[idx] = ring[idx + 1] = src[i];
                }
            }
        } else {
            for (uint32_t i = 0; i < got_frames; i++) {
                uint32_t idx = (uint32_t)((wr + i) & RING_MASK) * 2u;
                int16_t l = (int16_t)(((int)pbuf[i * s->channels] - 128) << 8);
                int16_t r = (s->channels == 2) ? (int16_t)(((int)pbuf[i * 2 + 1] - 128) << 8) : l;
                ring[idx] = l;
                ring[idx + 1] = r;
            }
        }
        s->wr_frames = wr + got_frames;
        s->decoded_samples += got_frames;
        s->cur_off = cur_off + got_frames * fbytes;
        if (s->cur_off >= end_off) s->eof_reached = 1;
        return;
    }

    uint32_t bstride = (uint32_t)s->channels * 18u;
    uint32_t want_blocks = 64u;  /* 2048 samples per pump */
    uint8_t buf[64 * 36];

    FILE *fp = s->fp;
    uint32_t cur_off = s->cur_off;
    uint32_t end_off = s->file_end;
    if (s->loop_enabled && s->loop_end_byte > s->loop_start_byte && s->file_base + s->loop_end_byte < end_off)
        end_off = s->file_base + s->loop_end_byte;

    if (cur_off >= end_off) {
        if (s->loop_enabled && s->loop_start_byte >= s->data_off) {
            cur_off = s->file_base + s->loop_start_byte;
            s->decoded_samples = s->loop_start_sample;
        } else {
            s->eof_reached = 1;
            return;
        }
    }

    uint32_t avail_bytes = end_off - cur_off;
    uint32_t avail_blocks = avail_bytes / bstride;
    if (avail_blocks == 0) {
        if (s->loop_enabled && s->loop_start_byte >= s->data_off) {
            cur_off = s->file_base + s->loop_start_byte;
            s->decoded_samples = s->loop_start_sample;
            avail_bytes = end_off - cur_off;
            avail_blocks = avail_bytes / bstride;
        }
        if (avail_blocks == 0) {
            s->eof_reached = 1;
            return;
        }
    }
    if (want_blocks > avail_blocks) want_blocks = avail_blocks;

    pthread_mutex_unlock(&g_mx);
    fseek(fp, (long)cur_off, SEEK_SET);
    size_t got = fread(buf, 1, (size_t)want_blocks * bstride, fp);
    pthread_mutex_lock(&g_mx);

    if (!s->active || s->fp != fp) return;
    uint32_t got_blocks = (uint32_t)(got / bstride);
    if (got_blocks == 0) {
        s->eof_reached = 1;
        return;
    }
    adx_push_blocks(s, buf, got_blocks);
    s->cur_off = cur_off + got_blocks * bstride;
    if (!s->loop_enabled && s->total_samples && s->decoded_samples >= s->total_samples)
        s->eof_reached = 1;
}

static void worker_pump_aixp(void) {
    AixpState *ax = &g_aixp;
    if (!ax->active || !ax->fp || ax->eof_reached) return;

    /* Only advance AIXP if ALL active tracks have >= 4096 frames free in their ring buffers. */
    for (int t = 0; t < ax->num_tracks; t++) {
        AdxSlot *s = &g_slots[ax->track_slot[t]];
        if (s->wr_frames - s->rd_frames >= RING_FRAMES - 4096u) return;
    }

    FILE *fp = ax->fp;
    uint32_t cur_off = ax->cur_off;
    uint8_t chdr[8];
    uint8_t payload[8192];

    for (int iter = 0; iter < 64; iter++) {
        int full = 0;
        for (int t = 0; t < ax->num_tracks; t++) {
            AdxSlot *s = &g_slots[ax->track_slot[t]];
            if (s->wr_frames - s->rd_frames >= RING_FRAMES - 4096u) { full = 1; break; }
        }
        if (full) break;

        if (cur_off + 8 > ax->file_size) {
            if (ax->loop_sw) {
                cur_off = ax->first_chunk_off;
                for (int t = 0; t < ax->num_tracks; t++) {
                    AdxSlot *s = &g_slots[ax->track_slot[t]];
                    s->prev1[0] = s->prev2[0] = 0;
                    s->prev1[1] = s->prev2[1] = 0;
                    s->decoded_samples = 0;
                }
                continue;
            } else {
                ax->eof_reached = 1;
                break;
            }
        }

        pthread_mutex_unlock(&g_mx);
        fseek(fp, (long)cur_off, SEEK_SET);
        size_t r0 = fread(chdr, 1, 8, fp);
        uint32_t csz = (r0 == 8) ? be32(chdr + 4) : 0;
        size_t r1 = (r0 == 8 && !memcmp(chdr, "AIXP", 4) && csz >= 8 && csz <= sizeof(payload))
                        ? fread(payload, 1, csz, fp)
                        : 0;
        pthread_mutex_lock(&g_mx);

        if (!ax->active || ax->fp != fp) return;
        if (r0 != 8) { ax->eof_reached = 1; break; }
        if (!memcmp(chdr, "AIXE", 4)) {
            if (ax->loop_sw) {
                cur_off = ax->first_chunk_off;
                for (int t = 0; t < ax->num_tracks; t++) {
                    AdxSlot *s = &g_slots[ax->track_slot[t]];
                    s->prev1[0] = s->prev2[0] = 0;
                    s->prev1[1] = s->prev2[1] = 0;
                    s->decoded_samples = 0;
                }
                continue;
            }
            ax->eof_reached = 1;
            break;
        }
        if (memcmp(chdr, "AIXP", 4) != 0 || r1 != csz) {
            ax->eof_reached = 1;
            break;
        }

        int tid = payload[0];
        int ntr = payload[1];
        uint16_t adx_sz = be16(payload + 2);
        int32_t fnum = (int32_t)be32(payload + 4);
        if (ntr > 0 && ntr <= MAX_AIXP_TRACKS)
            ax->num_tracks = ntr;

        if (tid < MAX_AIXP_TRACKS && 8u + adx_sz <= csz) {
            AdxSlot *s = &g_slots[ax->track_slot[tid]];
            if (fnum == -1) {
                if (s->rate == 0) {
                    adx_parse_header(s, payload + 8, adx_sz);
                    s->total_samples = 0;  /* AIXP streams until AIXE/EOF */
                }
            } else if (s->rate > 0) {
                uint32_t bstride = (uint32_t)s->channels * 18u;
                uint32_t nb = adx_sz / bstride;
                if (nb > 0) adx_push_blocks(s, payload + 8, nb);
            }
        }
        cur_off += 8u + csz;
    }

    ax->cur_off = cur_off;
    if (ax->eof_reached) {
        rt_log("cri_adx: AIXP EOF loop_sw=%d off=%u/%u", ax->loop_sw, cur_off, ax->file_size);
        for (int t = 0; t < ax->num_tracks; t++)
            g_slots[ax->track_slot[t]].eof_reached = 1;
    }
}

static void *worker_main(void *arg) {
    (void)arg;
    cpu_set_t all;
    CPU_ZERO(&all);
    long ncpu = sysconf(_SC_NPROCESSORS_ONLN);
    for (long c = 0; c < ncpu && c < CPU_SETSIZE; c++) CPU_SET(c, &all);
    pthread_setaffinity_np(pthread_self(), sizeof(all), &all);
    pthread_mutex_lock(&g_mx);
    while (!g_worker_quit) {
        for (int i = 0; i < MAX_ADX_SLOTS; i++)
            worker_pump_slot(i);
        worker_pump_aixp();
        int any_active = g_aixp.active;
        for (int i = 0; !any_active && i < MAX_ADX_SLOTS; i++)
            if (g_slots[i].active) any_active = 1;
        if (!any_active) {
            pthread_cond_wait(&g_cv, &g_mx);
        } else {
            struct timespec ts;
            clock_gettime(CLOCK_REALTIME, &ts);
            ts.tv_nsec += 10 * 1000000L;
            if (ts.tv_nsec >= 1000000000L) { ts.tv_sec++; ts.tv_nsec -= 1000000000L; }
            pthread_cond_timedwait(&g_cv, &g_mx, &ts);
        }
    }
    pthread_mutex_unlock(&g_mx);
    return NULL;
}

static void ensure_worker(void) {
    if (!g_worker_started) {
        g_worker_started = 1;
        g_worker_quit = 0;
        pthread_create(&g_worker, NULL, worker_main, NULL);
    }
}

static void mix_stereo_1to1(float * __restrict out, const int16_t * __restrict src, uint32_t nframes, float scale) {
    uint32_t i = 0;
#ifdef __ARM_NEON
    float32x4_t vscale = vdupq_n_f32(scale);
    for (; i + 4 <= nframes; i += 4) {
        int16x8_t s16 = vld1q_s16(src + i * 2u);
        int32x4_t s32_lo = vmovl_s16(vget_low_s16(s16));
        int32x4_t s32_hi = vmovl_high_s16(s16);
        float32x4_t f_lo = vcvtq_f32_s32(s32_lo);
        float32x4_t f_hi = vcvtq_f32_s32(s32_hi);
        float32x4_t o_lo = vld1q_f32(out + i * 2u);
        float32x4_t o_hi = vld1q_f32(out + i * 2u + 4u);
        o_lo = vfmaq_f32(o_lo, f_lo, vscale);
        o_hi = vfmaq_f32(o_hi, f_hi, vscale);
        vst1q_f32(out + i * 2u, o_lo);
        vst1q_f32(out + i * 2u + 4u, o_hi);
    }
#endif
    for (; i < nframes; i++) {
        out[2u * i] += (float)src[2u * i] * scale;
        out[2u * i + 1u] += (float)src[2u * i + 1u] * scale;
    }
}

void cri_adx_mix(float *out, int frames) {
    if (!cri_adx_enabled() || !g_worker_started) return;
    pthread_mutex_lock(&g_mx);
    for (int i = 0; i < MAX_ADX_SLOTS; i++) {
        AdxSlot *s = &g_slots[i];
        if (!s->active || s->stat != ADXT_STAT_PLAYING || s->rate <= 0 || !s->ring) continue;

        double step = (double)s->rate / (double)OUT_RATE;
        float gain = s->gain;
        const int16_t *ring = s->ring;
        uint64_t wr = s->wr_frames;
        uint64_t rd = s->rd_frames;
        uint64_t avail = wr - rd;
        int starved = 0;

        if (gain <= 0.0f) {
            double tot = s->rd_frac + step * (double)frames;
            uint64_t adv = (uint64_t)tot;
            if (avail == 0 || adv > avail) {
                s->rd_frames = wr;
                s->rd_frac = 0.0;
                starved = 1;
            } else {
                s->rd_frames = rd + adv;
                s->rd_frac = tot - (double)adv;
            }
        } else if (s->rate == OUT_RATE && s->rd_frac == 0.0) {
            uint64_t take = avail < (uint64_t)frames ? avail : (uint64_t)frames;
            float scale = gain * (1.0f / 32768.0f);
            uint64_t rem = take;
            float *dst = out;
            while (rem > 0) {
                uint32_t ridx = (uint32_t)(rd & RING_MASK);
                uint32_t chunk = (uint32_t)(RING_FRAMES - ridx);
                if ((uint64_t)chunk > rem) chunk = (uint32_t)rem;
                mix_stereo_1to1(dst, ring + ridx * 2u, chunk, scale);
                rd += chunk;
                dst += (size_t)chunk * 2u;
                rem -= chunk;
            }
            s->rd_frames = rd;
            if (take < (uint64_t)frames) starved = 1;
        } else {
            double frac_d = s->rd_frac;
            float scale = gain * (1.0f / 32768.0f);
            for (int f = 0; f < frames; f++) {
                avail = wr - rd;
                if (avail == 0) { starved = 1; break; }
                uint32_t i0 = (uint32_t)(rd & RING_MASK) * 2u;
                uint32_t i1 = (avail > 1) ? ((uint32_t)((rd + 1u) & RING_MASK) * 2u) : i0;
                float frac = (float)frac_d;
                float l0 = ring[i0] * scale;
                float r0 = ring[i0 + 1] * scale;
                float l = (frac == 0.0f || i1 == i0) ? l0 : l0 + (ring[i1] * scale - l0) * frac;
                float r = (frac == 0.0f || i1 == i0) ? r0 : r0 + (ring[i1 + 1] * scale - r0) * frac;
                out[2 * f] += l;
                out[2 * f + 1] += r;
                frac_d += step;
                uint64_t adv = (uint64_t)frac_d;
                if (adv) {
                    frac_d -= (double)adv;
                    if (adv > avail) adv = avail;
                    rd += adv;
                }
            }
            s->rd_frames = rd;
            s->rd_frac = frac_d;
        }

        if (starved) {
            if (i >= 8 && gain > 0.01f) {
                static uint32_t starve_cnt;
                if ((starve_cnt++ & 127u) == 0)
                    rt_log("cri_adx: AIXP empty slot=%d eof=%d stat=%d", i, s->eof_reached, s->stat);
            }
            if (s->eof_reached) {
                s->active = 0;
                s->stat = ADXT_STAT_PLAYEND;
            }
        }
    }
    if (g_aixp.active && g_aixp.eof_reached) {
        int any_playing = 0;
        for (int t = 0; t < g_aixp.num_tracks; t++)
            if (g_slots[g_aixp.track_slot[t]].active) any_playing = 1;
        if (!any_playing) {
            g_aixp.active = 0;
            g_aixp.stat = 3;
        }
    }
    pthread_mutex_unlock(&g_mx);
}

void cri_adx_shutdown(void) {
    if (!g_worker_started) return;
    pthread_mutex_lock(&g_mx);
    g_worker_quit = 1;
    for (int i = 0; i < MAX_ADX_SLOTS; i++) {
        slot_reset_stream(&g_slots[i]);
        free(g_slots[i].ring);
        g_slots[i].ring = NULL;
        g_slots[i].in_use = 0;
    }
    if (g_aixp.fp) { fclose(g_aixp.fp); g_aixp.fp = NULL; }
    g_aixp.active = 0;
    g_aixp.in_use = 0;
    for (int i = 0; i < MAX_AFS_PARTS; i++) {
        free(g_afs[i].entries);
        g_afs[i].entries = NULL;
        g_afs[i].loaded = 0;
    }
    pthread_cond_signal(&g_cv);
    pthread_mutex_unlock(&g_mx);
    pthread_join(g_worker, NULL);
    g_worker_started = 0;
}

static int slot_from_handle(uint32_t h) {
    if (h >= 0x52490001u && h < 0x52490001u + MAX_ADX_SLOTS)
        return (int)(h - 0x52490001u);
    return -1;
}

static void start_stream_file(int idx, FILE *fp, uint32_t base, uint32_t size) {
    uint8_t hdr[64];
    fseek(fp, (long)base, SEEK_SET);
    size_t got = fread(hdr, 1, sizeof(hdr), fp);
    pthread_mutex_lock(&g_mx);
    AdxSlot *s = &g_slots[idx];
    slot_reset_stream(s);
    ensure_slot_ring(s);
    s->aixp_owner = -1;
    if (!adx_parse_header(s, hdr, got) && !wav_parse_header(s, fp, base, size)) {
        fclose(fp);
        s->stat = ADXT_STAT_PLAYEND;
        pthread_mutex_unlock(&g_mx);
        return;
    }
    s->fp = fp;
    s->file_base = base;
    s->file_end = base + size;
    s->cur_off = base + s->data_off;
    s->active = 1;
    s->stat = ADXT_STAT_PLAYING;
    ensure_worker();
    pthread_cond_signal(&g_cv);
    pthread_mutex_unlock(&g_mx);
}

/* Guest ABI overrides: direct symbols sub_0055xxxx replacing *_gen when cri_adx_enabled(). */
void sub_0055BE80_gen(void); void sub_0055BF60_gen(void); void sub_0055C170_gen(void);
void sub_0055C6A0_gen(void); void sub_0055C720_gen(void); void sub_0055CC60_gen(void);
void sub_0055D4C0_gen(void); void sub_0055D540_gen(void); void sub_0055D740_gen(void);
void sub_0055D840_gen(void); void sub_0055D8E0_gen(void); void sub_0055D960_gen(void);
void sub_0055D970_gen(void); void sub_0055D9A0_gen(void); void sub_0055DCE0_gen(void);
void sub_0055E400_gen(void); void sub_0055F740_gen(void); void sub_0055F7C0_gen(void);
void sub_0055F7F0_gen(void); void sub_0055F800_gen(void); void sub_0055F850_gen(void);
void sub_0055F860_gen(void); void sub_0055F890_gen(void); void sub_0055F8F0_gen(void);
void sub_0055FD70_gen(void); void sub_0055FFB0_gen(void); void sub_0055FFD0_gen(void);
void sub_005604A0_gen(void); void sub_00560580_gen(void);

#define CARG(i) MEM32(g_esp + 4u + (uint32_t)(i) * 4u)
#define CRET()  do { g_esp += 4u; return; } while (0)

void sub_0055C170(void) {
    if (!cri_adx_enabled()) { sub_0055C170_gen(); return; }
    pthread_mutex_lock(&g_mx);
    ensure_worker();
    int found = -1;
    for (int i = 0; i < 8; i++) {
        if (!g_slots[i].in_use) { found = i; break; }
    }
    if (found < 0) found = 0;
    AdxSlot *s = &g_slots[found];
    slot_reset_stream(s);
    ensure_slot_ring(s);
    s->in_use = 1;
    s->stat = ADXT_STAT_STOP;
    s->vol_db = 0;
    s->gain = 1.0f;
    s->aixp_owner = -1;
    pthread_mutex_unlock(&g_mx);
    g_eax = 0x52490001u + (uint32_t)found;
    CRET();
}

void sub_0055BE80(void) {
    if (!cri_adx_enabled()) { sub_0055BE80_gen(); return; }
    uint32_t h = CARG(0), ptid = CARG(1), fid = CARG(2);
    int idx = slot_from_handle(h);
    if (idx < 0 || ptid >= MAX_AFS_PARTS || !g_afs[ptid].loaded || fid >= g_afs[ptid].count) {
        rt_log("cri_adx: StartAfs SKIP h=%08X idx=%d ptid=%u fid=%u (loaded=%d cnt=%u)",
               h, idx, ptid, fid, ptid < MAX_AFS_PARTS ? g_afs[ptid].loaded : -1,
               ptid < MAX_AFS_PARTS ? g_afs[ptid].count : 0);
        if (idx >= 0) g_slots[idx].stat = ADXT_STAT_PLAYEND;
        CRET();
    }
    AfsEntry e = g_afs[ptid].entries[fid];
    FILE *fp = fopen(g_afs[ptid].path, "rb");
    if (!fp) {
        rt_log("cri_adx: StartAfs fopen FAILED %s", g_afs[ptid].path);
        g_slots[idx].stat = ADXT_STAT_PLAYEND;
        CRET();
    }
    start_stream_file(idx, fp, e.off, e.size);
#ifdef CRI_ADX_DEBUG
    rt_log("cri_adx: StartAfs slot=%d fid=%u pcm=%d rate=%d ch=%d", idx, fid, g_slots[idx].is_pcm, g_slots[idx].rate, g_slots[idx].channels);
#endif
    CRET();
}

void sub_0055BF60(void) {
    if (!cri_adx_enabled()) { sub_0055BF60_gen(); return; }
    uint32_t h = CARG(0), fname_va = CARG(1);
    int idx = slot_from_handle(h);
    if (idx < 0 || !fname_va) CRET();
    char path[512];
    rt_path(GSTR(fname_va), path, sizeof(path));
    FILE *fp = fopen(path, "rb");
    if (!fp) {
        rt_log("cri_adx: StartFname FAILED slot=%d %s", idx, path);
        g_slots[idx].stat = ADXT_STAT_PLAYEND;
        CRET();
    }
    fseek(fp, 0, SEEK_END);
    uint32_t sz = (uint32_t)ftell(fp);
    start_stream_file(idx, fp, 0, sz);
#ifdef CRI_ADX_DEBUG
    rt_log("cri_adx: StartFname slot=%d %s rate=%d ch=%d stat=%d", idx, GSTR(fname_va), g_slots[idx].rate, g_slots[idx].channels, g_slots[idx].stat);
#endif
    CRET();
}

void sub_0055C6A0(void) {
    if (!cri_adx_enabled()) { sub_0055C6A0_gen(); return; }
    int idx = slot_from_handle(CARG(0));
    if (idx >= 0) {
        pthread_mutex_lock(&g_mx);
        slot_reset_stream(&g_slots[idx]);
        g_slots[idx].stat = ADXT_STAT_PLAYEND;
        pthread_mutex_unlock(&g_mx);
    }
    CRET();
}

void sub_0055C720(void) {
    if (!cri_adx_enabled()) { sub_0055C720_gen(); return; }
    int idx = slot_from_handle(CARG(0));
    if (idx < 0) { g_eax = (uint32_t)-1; CRET(); }
    g_eax = (uint32_t)g_slots[idx].stat;
    CRET();
}

void sub_0055CC60(void) {
    if (!cri_adx_enabled()) { sub_0055CC60_gen(); return; }
    int idx = slot_from_handle(CARG(0));
    int32_t vol = (int32_t)CARG(1);
    if (idx >= 0) {
        if (vol > 0) vol = 0;
        if (vol < -999) vol = -999;
        g_slots[idx].vol_db = vol;
        g_slots[idx].gain = adx_vol_to_gain(vol);
    }
    CRET();
}

void sub_0055D4C0(void) {
    if (!cri_adx_enabled()) { sub_0055D4C0_gen(); return; }
    CRET();
}

void sub_0055D540(void) {
    if (!cri_adx_enabled()) { sub_0055D540_gen(); return; }
    pthread_mutex_lock(&g_mx);
    ensure_worker();
    if (g_aixp.fp) { fclose(g_aixp.fp); g_aixp.fp = NULL; }
    g_aixp.in_use = 1;
    g_aixp.active = 0;
    g_aixp.stat = 0;
    g_aixp.loop_sw = 1;
    g_aixp.num_tracks = MAX_AIXP_TRACKS;
    for (int t = 0; t < MAX_AIXP_TRACKS; t++) {
        int sidx = 8 + t;
        g_aixp.track_slot[t] = sidx;
        AdxSlot *s = &g_slots[sidx];
        slot_reset_stream(s);
        ensure_slot_ring(s);
        s->in_use = 1;
        s->stat = ADXT_STAT_STOP;
        s->vol_db = (t == 0) ? 0 : -999;
        s->gain = (t == 0) ? 1.0f : 0.0f;
        s->aixp_owner = 0;
    }
    pthread_mutex_unlock(&g_mx);
    g_eax = 0x52490100u;
    CRET();
}

void sub_0055D740(void) {
    if (!cri_adx_enabled()) { sub_0055D740_gen(); return; }
    pthread_mutex_lock(&g_mx);
    if (g_aixp.fp) { fclose(g_aixp.fp); g_aixp.fp = NULL; }
    g_aixp.active = 0;
    g_aixp.stat = 3;
    g_aixp.in_use = 0;
    for (int t = 0; t < MAX_AIXP_TRACKS; t++) {
        AdxSlot *s = &g_slots[8 + t];
        slot_reset_stream(s);
        s->stat = ADXT_STAT_PLAYEND;
    }
    pthread_mutex_unlock(&g_mx);
    CRET();
}

void sub_0055D9A0(void) {
    if (!cri_adx_enabled()) { sub_0055D9A0_gen(); return; }
    g_aixp.loop_sw = (int)CARG(1);
    CRET();
}

void sub_0055D840(void) {
    if (!cri_adx_enabled()) { sub_0055D840_gen(); return; }
    uint32_t fname_va = CARG(1);
    if (!fname_va) CRET();
    char path[512];
    rt_path(GSTR(fname_va), path, sizeof(path));
    FILE *fp = fopen(path, "rb");
    if (!fp) {
        g_aixp.stat = 3;
        CRET();
    }
    uint8_t hdr[16];
    fseek(fp, 0, SEEK_END);
    uint32_t fsize = (uint32_t)ftell(fp);
    fseek(fp, 0, SEEK_SET);
    if (fread(hdr, 1, 8, fp) != 8 || memcmp(hdr, "AIXF", 4) != 0) {
        fclose(fp);
        g_aixp.stat = 3;
        CRET();
    }
    uint32_t first_off = be32(hdr + 4) + 8u;
    pthread_mutex_lock(&g_mx);
    if (g_aixp.fp) fclose(g_aixp.fp);
    g_aixp.fp = fp;
    g_aixp.file_size = fsize;
    g_aixp.first_chunk_off = first_off;
    g_aixp.cur_off = first_off;
    g_aixp.eof_reached = 0;
    g_aixp.num_tracks = 1;
    g_aixp.active = 1;
    g_aixp.stat = 1;
    for (int t = 0; t < MAX_AIXP_TRACKS; t++) {
        AdxSlot *s = &g_slots[8 + t];
        slot_reset_stream(s);
        ensure_slot_ring(s);
        s->rate = 0;
        s->aixp_owner = 0;
        s->vol_db = (t == 0) ? 0 : -999;
        s->gain = (t == 0) ? 1.0f : 0.0f;
        s->active = 1;
        s->stat = ADXT_STAT_PLAYING;
    }
    ensure_worker();
    pthread_cond_signal(&g_cv);
    pthread_mutex_unlock(&g_mx);
#ifdef CRI_ADX_DEBUG
    rt_log("cri_adx: AIXP_StartFname %s ntr=%d rate0=%d", GSTR(fname_va), g_aixp.num_tracks, g_slots[8].rate);
#endif
    CRET();
}

void sub_0055D8E0(void) {
    if (!cri_adx_enabled()) { sub_0055D8E0_gen(); return; }
    pthread_mutex_lock(&g_mx);
    if (g_aixp.fp) { fclose(g_aixp.fp); g_aixp.fp = NULL; }
    g_aixp.active = 0;
    g_aixp.stat = 3;
    for (int t = 0; t < MAX_AIXP_TRACKS; t++) {
        AdxSlot *s = &g_slots[8 + t];
        slot_reset_stream(s);
        s->stat = ADXT_STAT_PLAYEND;
    }
    pthread_mutex_unlock(&g_mx);
    CRET();
}

void sub_0055D960(void) {
    if (!cri_adx_enabled()) { sub_0055D960_gen(); return; }
    g_eax = (uint32_t)g_aixp.stat;
    CRET();
}

void sub_0055D970(void) {
    if (!cri_adx_enabled()) { sub_0055D970_gen(); return; }
    int t = (int)CARG(1);
    if (t < 0 || t >= MAX_AIXP_TRACKS) { g_eax = 0; CRET(); }
    g_eax = 0x52490001u + (uint32_t)(8 + t);
    CRET();
}

void sub_0055DCE0(void) {
    if (!cri_adx_enabled()) { sub_0055DCE0_gen(); return; }
    CRET();
}

void sub_0055E400(void) {
    if (!cri_adx_enabled()) { sub_0055E400_gen(); return; }
    uint32_t ptid = CARG(0), fname_va = CARG(1);
    if (ptid >= MAX_AFS_PARTS || !fname_va) { g_eax = (uint32_t)-1; CRET(); }
    char path[512];
    rt_path(GSTR(fname_va), path, sizeof(path));
    FILE *fp = fopen(path, "rb");
    if (!fp) { g_eax = (uint32_t)-1; CRET(); }
    uint8_t hdr[8];
    if (fread(hdr, 1, 8, fp) != 8 || memcmp(hdr, "AFS\0", 4) != 0) {
        fclose(fp);
        g_eax = (uint32_t)-1;
        CRET();
    }
    uint32_t count = le32(hdr + 4);
    AfsEntry *ent = count ? calloc(count, sizeof(AfsEntry)) : NULL;
    if (count && (!ent || fread(ent, sizeof(AfsEntry), count, fp) != count)) {
        free(ent);
        fclose(fp);
        g_eax = (uint32_t)-1;
        CRET();
    }
    fclose(fp);
    free(g_afs[ptid].entries);
    g_afs[ptid].entries = ent;
    g_afs[ptid].count = count;
    snprintf(g_afs[ptid].path, sizeof(g_afs[ptid].path), "%s", path);
    g_afs[ptid].loaded = 1;
#ifdef CRI_ADX_DEBUG
    rt_log("cri_adx: loaded AFS partition %u (%s, %u entries)", ptid, path, count);
#endif
    g_eax = 0;
    CRET();
}

void cri_adxf_get_pt_stat(void) {
    uint32_t ptid = CARG(0);
    g_eax = (ptid < MAX_AFS_PARTS && g_afs[ptid].loaded) ? 3u : (uint32_t)-3;
}

void sub_0055F740(void) { if (!cri_adx_enabled()) { sub_0055F740_gen(); return; } g_eax = 0; CRET(); }
void sub_0055F7C0(void) { if (!cri_adx_enabled()) { sub_0055F7C0_gen(); return; } g_eax = 0; CRET(); }
void sub_0055F7F0(void) { if (!cri_adx_enabled()) { sub_0055F7F0_gen(); return; } CRET(); }
void sub_0055F800(void) { if (!cri_adx_enabled()) { sub_0055F800_gen(); return; } CRET(); }
void sub_0055F850(void) { if (!cri_adx_enabled()) { sub_0055F850_gen(); return; } g_eax = 0; CRET(); }
void sub_0055F860(void) { if (!cri_adx_enabled()) { sub_0055F860_gen(); return; } CRET(); }
void sub_0055F890(void) { if (!cri_adx_enabled()) { sub_0055F890_gen(); return; } g_eax = 0; CRET(); }
void sub_0055F8F0(void) { if (!cri_adx_enabled()) { sub_0055F8F0_gen(); return; } g_eax = 0; CRET(); }
void sub_0055FD70(void) { if (!cri_adx_enabled()) { sub_0055FD70_gen(); return; } g_eax = 1; CRET(); }
void sub_0055FFB0(void) { if (!cri_adx_enabled()) { sub_0055FFB0_gen(); return; } CRET(); }
void sub_0055FFD0(void) { if (!cri_adx_enabled()) { sub_0055FFD0_gen(); return; } cri_adx_shutdown(); g_eax = 0; CRET(); }
void sub_005604A0(void) { if (!cri_adx_enabled()) { sub_005604A0_gen(); return; } g_eax = 1; CRET(); }
void sub_00560580(void) { if (!cri_adx_enabled()) { sub_00560580_gen(); return; } CRET(); }
