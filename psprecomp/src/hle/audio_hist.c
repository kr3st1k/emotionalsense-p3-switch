/* psprecomp — audio content histogram + the guest audio sink.
 *
 * Diagnosis aid for partial/absent audio in a static recompile. While a guest
 * thread feeds a channel's mixer, we bucket every interleave's sample
 * magnitudes into a global distribution. Two questions the game's audio never
 * tells the host on its own become answerable from here:
 *
 *   1. Is anything actually reaching a channel at all? A channel that only ever
 *      sees zeroed buffers (stub decoders) has a flat histogram; a real BGM or
 *      preview track fills it.
 *   2. Is the sample rate / block pacing in sync? Compare the bucket spacing
 *      (frames) against the rate the game expects: 44100 Hz here.
 *
 * psp_audio_output is the one host sink every guest audio path funnels into.
 * It owns ONE SDL2 device at 44.1 kHz / int16 / stereo and a ring per guest
 * channel; the device callback sums the rings and saturates to int16. That is
 * what lets two guest threads (keysounds and BGM) mix instead of queueing one
 * after the other, and what keeps the host from inserting silence between two
 * blocks of sound: silence only leaves the callback when a ring is empty.
 * On the Switch the device is instead the console's audout output (fixed
 * 48 kHz stereo S16) fed by a thread of our own that resamples the 44.1 kHz
 * rings; see the Switch section in this file.
 *
 * The histogram is deliberate dead weight on the hot path: sascore.c already
 * counts liveness via g_samples_nonzero. This is a separate, opt-in
 * proof-of-content hook.
 */
#include "psprecomp/audio_hist.h"
#include "psprecomp/log.h"
#include "psprecomp/mem.h"
#include "psprecomp/hle.h"

#include <SDL2/SDL.h>
#include <SDL2/SDL_audio.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <stddef.h>
#include <string.h>
#include <stdatomic.h>
#include <pthread.h>
#include <time.h>
#include "host_clock.h"
#include "psprecomp/perf.h"
#ifdef __SWITCH__
#include <switch.h>
#include <malloc.h>
#endif

#define HIST_BINS   512        /* magnitude buckets */
#define FULL_SCALE 32767u       /* int16 peak; dBFS reference */
#define INT_GRAN   8u           /* quantise magnitude before bucketing */

/* --- psp_audio_output: the guest audio sink -------------------------------- */

#define AUDIO_OUT_FREQ 44100    /* the PSP's 44.1 kHz soundtrack rate */
#define AUDIO_OUT_CH   2        /* the PSP output is stereo */
#define AUDIO_OUT_FMT  AUDIO_S16SYS
#define AUDIO_CHANNELS 9        /* sceAudio 0-7 plus sceVaudio's channel 8 */
#define RING_SAMPLES   AUDIO_OUT_FREQ   /* 1 s per channel; the guest paces */
#define JITTER_SAMPLES (AUDIO_OUT_FREQ * 8 / 1000)   /* measured thread jitter */
#define MARGIN_SAMPLES (AUDIO_OUT_FREQ * 10 / 1000)  /* safety margin */
#define END_TIMEOUT_US 100000u  /* a silent channel is considered finished */

typedef struct {
    int16_t *buf;               /* RING_SAMPLES stereo frames */
    uint32_t head, tail, count;
    int active;                 /* prefill done, callback may consume */
    int stopping;               /* released; drain, then stop */
    int dry;                    /* already counted the current empty episode */
    uint32_t target;            /* prefill level in frames */
    uint32_t block;             /* last block size in frames */
    uint32_t trim;              /* extra frames this channel may queue past the target */
    double lat_sum;             /* sum over samples of the queue ahead of each, frames */
    uint64_t lat_n;             /* samples counted in lat_sum (trace window) */
    uint64_t last_fill_us;
    uint64_t blocks, underruns, silence, dropped;
    uint64_t level_sum, level_n;
    uint32_t level_min, level_max;
} audio_ring;

static audio_ring g_ring[AUDIO_CHANNELS];
static audio_ring g_host_ring;
static int g_host_override;
static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;
static SDL_AudioDeviceID g_dev;
static int g_dev_state;         /* 0 untried, 1 ok, -1 failed */
static int64_t g_skip_left[AUDIO_CHANNELS];
static uint64_t g_skip_until_us[AUDIO_CHANNELS];
static int g_skip_aborted[AUDIO_CHANNELS];
static int g_dev_samples = 1024;
static uint32_t g_target;       /* common prefill for every channel, frames */

static uint64_t g_audio_blocks;   /* guest frames handed to the sink */
static uint64_t g_audio_maxblocks;
static uint64_t g_mag_min = FULL_SCALE;
static uint64_t g_mag_max;
static uint64_t g_mag_sum;
static uint64_t g_calls;

/* --- trace and pacing state (S1/S2) --------------------------------------- */

static int g_trace = -1;                    /* -1 unread, 0 off, 1 on */
static uint64_t g_last_cb_us;               /* last device callback */
static uint64_t g_last_report_us;
static uint64_t g_start_us;
static uint32_t g_cb_min[AUDIO_CHANNELS], g_cb_max[AUDIO_CHANNELS];
static uint32_t g_cb_n[AUDIO_CHANNELS];
static uint64_t g_underruns_play[AUDIO_CHANNELS], g_underruns_other[AUDIO_CHANNELS];
static uint64_t g_due_us[AUDIO_CHANNELS];   /* host-clock grid, the fallback */

static uint64_t host_now_us(void) {
    return host_clock_us();
}

static int trace_on(void) {
    if (g_trace < 0) {
        const char *e = getenv("EMOTIONALSENSE_TRACE_AUDIO");
        g_trace = e && e[0] && e[0] != '0';
    }
    return g_trace;
}

static uint32_t g_scene_last;
static uint64_t g_scene_changed_us;

/* Reads the scene word and remembers when it changed: an underrun in the
 * first second of a scene is the scene starting, not the song losing audio. */
static uint32_t scene_now(uint64_t now) {
    uint32_t s = psp_scene_now();
    if (s != g_scene_last) {
        g_scene_last = s;
        g_scene_changed_us = now;
    }
    return s;
}

static int16_t clamp16(int32_t v) {
    return v > 32767 ? 32767 : v < -32768 ? -32768 : (int16_t)v;
}

static atomic_int g_mono;           /* psp_audio_mono */
void psp_audio_mono(int on) { atomic_store(&g_mono, on); }

/* One line per second (and per active channel) when the audio trace is on:
 * the ring level against the prefill target, callback sizes, underruns, the
 * queue latency in frames and the scene. With no active channel a single
 * "idle" line still proves the device keeps calling, which is how a stalled
 * output thread shows up. Device clock only -- never called with the lock. */
static void audio_trace_tick(uint64_t now, uint32_t scene) {
    if (!trace_on()) return;
    if (!g_start_us) g_start_us = now;
    if (!g_last_report_us) g_last_report_us = now;
    if (now - g_last_report_us < 1000000u) return;
    g_last_report_us = now;
    /* Counts read outside the lock: this is a diagnostic line, not a
     * measurement that has to be exact to the frame. */
    int any = 0;
    for (int ch = 0; ch < AUDIO_CHANNELS; ch++) {
        if (!g_cb_n[ch]) continue;
        any = 1;
        psp_log(
                "audio[%llus] ch%d level=%u/%u cb=%u/%u n=%u underruns=%llu scene=%u lat=%.1f\n",
                (unsigned long long)((now - g_start_us) / 1000000u), ch,
                g_ring[ch].count, g_target,
                g_cb_min[ch], g_cb_max[ch], g_cb_n[ch],
                (unsigned long long)g_ring[ch].underruns, scene,
                g_ring[ch].lat_n ? g_ring[ch].lat_sum / (double)g_ring[ch].lat_n : 0.0);
        g_ring[ch].lat_sum = 0;
        g_ring[ch].lat_n = 0;
        g_cb_n[ch] = 0;
    }
    if (!any)
        psp_log("audio[%llus] cb idle (no guest channel active); rings=%u,%u,%u,%u\n",
                (unsigned long long)((now - g_start_us) / 1000000u),
                g_ring[0].count, g_ring[1].count, g_ring[2].count, g_ring[3].count);
}

/* The device callback: sum every active ring into the output, saturating.
 * A ring is consumed only after its prefill target; if it runs dry while the
 * guest is still feeding it, that is a real underrun and the channel re-arms.
 * A ring that stops receiving blocks drains silently and is then retired. */
static void audio_callback(void *userdata, Uint8 *stream, int len) {
    (void)userdata;
    int16_t *out = (int16_t *)stream;
    int frames = len / 4;
    memset(out, 0, (size_t)len);
    uint64_t now = host_now_us();
    uint32_t scene = scene_now(now);
    if (psp_perf_on) psp_perf_audio_cb(g_last_cb_us ? now - g_last_cb_us : 0);

    pthread_mutex_lock(&g_lock);
    for (int ch = 0; ch < AUDIO_CHANNELS; ch++) {
        audio_ring *r = &g_ring[ch];
        if (!r->active) continue;
        for (int i = 0; i < frames; i++) {
            if (r->count == 0) {
                if (r->stopping || now - r->last_fill_us > END_TIMEOUT_US) {
                    r->active = 0;
                    r->stopping = 0;
                    r->dry = 0;
                } else {
                    r->silence += (uint64_t)(frames - i);
                    if (!r->dry) {
                        /* One line per dry episode, and the channel stays
                         * armed: the next block plays at once instead of
                         * waiting for the whole prefill again. That wait was
                         * the click in the middle of a long keysound. */
                        r->dry = 1;
                        r->underruns++;
                        if (scene == 3u && now - g_scene_changed_us > 1000000u)
                            g_underruns_play[ch]++;
                        else g_underruns_other[ch]++;
                        if (trace_on())
                            psp_log(
                                    "audio: underrun ch%d vblank=%llu scene=%u level=%u target=%u\n",
                                    ch, (unsigned long long)psp_display_vblanks(),
                                    scene,
                                    r->count, r->target);
                    }
                }
                break;
            }
            int32_t l = (int32_t)out[2 * i] + r->buf[2 * r->tail];
            int32_t rr = (int32_t)out[2 * i + 1] + r->buf[2 * r->tail + 1];
            out[2 * i] = clamp16(l);
            out[2 * i + 1] = clamp16(rr);
            r->tail = (r->tail + 1) % RING_SAMPLES;
            r->count--;
        }
        if (r->level_n == 0 || r->count < r->level_min) r->level_min = r->count;
        if (r->count > r->level_max) r->level_max = r->count;
        r->level_sum += r->count;
        r->level_n++;
        if (trace_on()) {
            uint32_t f = (uint32_t)frames;
            if (!g_cb_n[ch]) { g_cb_min[ch] = f; g_cb_max[ch] = f; }
            if (f < g_cb_min[ch]) g_cb_min[ch] = f;
            if (f > g_cb_max[ch]) g_cb_max[ch] = f;
            g_cb_n[ch]++;
        }
    }
    if (g_host_override) {
        memset(out, 0, (size_t)len);
        audio_ring *hr = &g_host_ring;
        if (hr->active && hr->buf) {
            for (int i = 0; i < frames; i++) {
                if (hr->count == 0) break;
                out[2 * i] = hr->buf[2 * hr->tail];
                out[2 * i + 1] = hr->buf[2 * hr->tail + 1];
                hr->tail = (hr->tail + 1) % RING_SAMPLES;
                hr->count--;
            }
        }
    }
    pthread_mutex_unlock(&g_lock);

    /* Last step, over whatever is going out: a device with one speaker may play only one of the two channels. */
    if (atomic_load(&g_mono))
        for (int i = 0; i < frames; i++)
            out[2 * i] = out[2 * i + 1] = (int16_t)(((int32_t)out[2 * i] + out[2 * i + 1]) / 2);

    g_last_cb_us = now;
    audio_trace_tick(now, scene);
}

static int audio_buf_ms_cfg(void) {
    const char *e = getenv("EMOTIONALSENSE_AUDIO_BUF_MS");
    if (!e || !*e || !strcmp(e, "auto")) {
#ifdef __ANDROID__
        return 40;
#else
        return 32;
#endif
    }
    if (!strcmp(e, "low")) return 16;
    if (!strcmp(e, "normal")) return 32;
    if (!strcmp(e, "high")) return 40;
    int v = atoi(e);
    return v > 0 ? v : 32;
}

static uint16_t audio_want_samples(int buf_ms) {
    if (buf_ms <= 16) return 256;
    if (buf_ms <= 32) return 512;
    return 1024;
}

#ifdef __SWITCH__
/* ---- Switch: audout output thread -----------------------------------------
 * The console's audio output (audout) is fixed at 48 kHz stereo S16. SDL's
 * Switch audio driver ("switch", audren) put a 44.1 kHz voice on the 48 kHz
 * renderer with two small wave buffers and polled the service from the audio
 * thread; under load (and in Ryujinx) its callback stalled while the opening
 * video was reading the disc, and every late buffer was an audible gap.
 *
 * This sink is a thread of our own. It drains the mixed 44.1 kHz guest rings,
 * resamples to 48 kHz (4-point Catmull-Rom: a linear interpolator at this
 * ratio rolls the highs off) and keeps three page-aligned audout buffers in
 * flight. audout itself paces the loop: audoutWaitPlayFinish hands a buffer
 * back once the hardware has played it, so the guest-side ring pacing in
 * psp_audio_wait sees one steady consumer and keysounds stay with the song. */
#define SW_RATE    48000
#define SW_FRAMES  512                   /* 10.67 ms per buffer */
#define SW_BUFS    3                     /* up to 32 ms in flight */
static pthread_t g_sw_thr;
static int g_sw_started, g_sw_failed;
static volatile int g_sw_quit, g_sw_booted;
static AudioOutBuffer g_sw_buf[SW_BUFS];
static int16_t *g_sw_mem[SW_BUFS];

/* Resampler state: pump thread only. g_sw_f holds mixed source frames
 * n-1, n, n+1, n+2; g_sw_frac is the position of the next output sample
 * between frame n (0.0) and n+1 (1.0). */
static double g_sw_frac;
static float g_sw_f[4][2];
static int g_sw_warm;

static float sw_cubic(float p0, float p1, float p2, float p3, float t) {
    const float a = -0.5f * p0 + 1.5f * p1 - 1.5f * p2 + 0.5f * p3;
    const float b = p0 - 2.5f * p1 + 2.0f * p2 - 0.5f * p3;
    const float c = -0.5f * p0 + 0.5f * p2;
    return ((a * t + b) * t + c) * t + p1;
}

/* One mixed 44.1 kHz frame from the rings (caller holds g_lock). Same ring
 * state machine as audio_callback: a channel is consumed only once active,
 * an empty ring is an underrun (counted once per dry episode) or retirement. */
static void sw_pop(uint64_t now, uint32_t scene, float out[2]) {
    int32_t l = 0, r = 0;
    for (int ch = 0; ch < AUDIO_CHANNELS; ch++) {
        audio_ring *q = &g_ring[ch];
        if (!q->active) continue;
        if (q->count == 0) {
            if (q->stopping || now - q->last_fill_us > END_TIMEOUT_US) {
                q->active = 0; q->stopping = 0; q->dry = 0;
            } else {
                q->silence++;
                if (!q->dry) {
                    q->dry = 1;
                    q->underruns++;
                    if (scene == 3u && now - g_scene_changed_us > 1000000u) g_underruns_play[ch]++;
                    else g_underruns_other[ch]++;
                    if (trace_on())
                        psp_log("audio: underrun ch%d vblank=%llu scene=%u level=%u target=%u\n",
                                ch, (unsigned long long)psp_display_vblanks(), scene, q->count, q->target);
                }
            }
            continue;
        }
        l += q->buf[2 * q->tail];
        r += q->buf[2 * q->tail + 1];
        q->tail = (q->tail + 1) % RING_SAMPLES;
        q->count--;
    }
    out[0] = (float)clamp16(l);
    out[1] = (float)clamp16(r);
}

/* Fill one device buffer of SW_FRAMES 48 kHz frames (caller holds g_lock). */
static void sw_fill(int16_t *dst) {
    const double step = (double)AUDIO_OUT_FREQ / (double)SW_RATE;
    uint64_t now = host_now_us();
    uint32_t scene = scene_now(now);
    const int mono = atomic_load(&g_mono);
    if (g_host_override) { memset(dst, 0, SW_FRAMES * 4); return; }
    for (int i = 0; i < SW_FRAMES; i++) {
        if (!g_sw_warm) {
            for (int k = 0; k < 4; k++) sw_pop(now, scene, g_sw_f[k]);
            g_sw_warm = 1;
            g_sw_frac = 0.0;
        }
        const float t = (float)g_sw_frac;
        float l = sw_cubic(g_sw_f[0][0], g_sw_f[1][0], g_sw_f[2][0], g_sw_f[3][0], t);
        float r = sw_cubic(g_sw_f[0][1], g_sw_f[1][1], g_sw_f[2][1], g_sw_f[3][1], t);
        if (mono) { l = r = 0.5f * (l + r); }
        dst[2 * i]     = clamp16((int32_t)(l >= 0 ? l + 0.5f : l - 0.5f));
        dst[2 * i + 1] = clamp16((int32_t)(r >= 0 ? r + 0.5f : r - 0.5f));
        g_sw_frac += step;
        if (g_sw_frac >= 1.0) {
            g_sw_frac -= 1.0;
            for (int k = 0; k < 3; k++) { g_sw_f[k][0] = g_sw_f[k + 1][0]; g_sw_f[k][1] = g_sw_f[k + 1][1]; }
            sw_pop(now, scene, g_sw_f[3]);
        }
    }
}

static void sw_fill_stats(uint64_t now, uint32_t scene) {
    for (int ch = 0; ch < AUDIO_CHANNELS; ch++) {
        audio_ring *q = &g_ring[ch];
        if (!q->active) continue;
        if (q->level_n == 0 || q->count < q->level_min) q->level_min = q->count;
        if (q->count > q->level_max) q->level_max = q->count;
        q->level_sum += q->count;
        q->level_n++;
        if (trace_on()) {
            const uint32_t f = SW_FRAMES;
            if (!g_cb_n[ch]) { g_cb_min[ch] = f; g_cb_max[ch] = f; }
            if (f < g_cb_min[ch]) g_cb_min[ch] = f;
            if (f > g_cb_max[ch]) g_cb_max[ch] = f;
            g_cb_n[ch]++;
        }
    }
}

static int sw_buf_index(const AudioOutBuffer *b) {
    for (int i = 0; i < SW_BUFS; i++) if (b == &g_sw_buf[i]) return i;
    return -1;
}

static void *sw_audio_thread(void *arg) {
    (void)arg;
    Result rc = audoutInitialize();
    if (R_FAILED(rc)) { psp_log("audio(switch): audoutInitialize failed (0x%x)\n", rc); g_sw_failed = 1; g_sw_booted = 1; return NULL; }
    const u32 rate = audoutGetSampleRate(), chans = audoutGetChannelCount();
    if (rate != SW_RATE || chans != 2 || audoutGetPcmFormat() != PcmFormat_Int16) {
        psp_log("audio(switch): unexpected audout format %u Hz %u ch fmt %d\n", rate, chans, (int)audoutGetPcmFormat());
        g_sw_failed = 1; g_sw_booted = 1; audoutExit(); return NULL;
    }
    for (int i = 0; i < SW_BUFS; i++) {
        g_sw_mem[i] = (int16_t *)memalign(0x1000, 0x1000);
        if (!g_sw_mem[i]) { g_sw_failed = 1; g_sw_booted = 1; return NULL; }
        memset(g_sw_mem[i], 0, 0x1000);
        g_sw_buf[i].next = NULL;
        g_sw_buf[i].buffer = g_sw_mem[i];
        g_sw_buf[i].buffer_size = 0x1000;
        g_sw_buf[i].data_size = SW_FRAMES * 4;
        g_sw_buf[i].data_offset = 0;
    }
    if (R_FAILED(audoutStartAudioOut())) { psp_log("audio(switch): audoutStartAudioOut failed\n"); g_sw_failed = 1; g_sw_booted = 1; return NULL; }
    for (int i = 0; i < SW_BUFS; i++) {
        uint64_t now = host_now_us();
        uint32_t scene = scene_now(now);
        if (psp_perf_on) psp_perf_audio_cb(g_last_cb_us ? now - g_last_cb_us : 0);
        pthread_mutex_lock(&g_lock);
        sw_fill(g_sw_mem[i]);
        sw_fill_stats(now, scene);
        pthread_mutex_unlock(&g_lock);
        armDCacheFlush(g_sw_mem[i], SW_FRAMES * 4);
        audoutAppendAudioOutBuffer(&g_sw_buf[i]);
        g_last_cb_us = now;
        audio_trace_tick(now, scene);
    }
    g_sw_booted = 1;
    while (!g_sw_quit) {
        AudioOutBuffer *rel[SW_BUFS];
        u32 cnt = 0;
        rc = audoutWaitPlayFinish(rel, &cnt, UINT64_MAX);
        if (R_FAILED(rc)) { svcSleepThread(2000000ULL); continue; }
        for (u32 k = 0; k < cnt && k < SW_BUFS; k++) {
            const int idx = sw_buf_index(rel[k]);
            if (idx < 0) continue;
            uint64_t now = host_now_us();
            uint32_t scene = scene_now(now);
            if (psp_perf_on) psp_perf_audio_cb(g_last_cb_us ? now - g_last_cb_us : 0);
            pthread_mutex_lock(&g_lock);
            sw_fill(g_sw_mem[idx]);
            sw_fill_stats(now, scene);
            pthread_mutex_unlock(&g_lock);
            armDCacheFlush(g_sw_mem[idx], SW_FRAMES * 4);
            audoutAppendAudioOutBuffer(&g_sw_buf[idx]);
            g_last_cb_us = now;
            audio_trace_tick(now, scene);
        }
    }
    audoutStopAudioOut();
    audoutExit();
    return NULL;
}

static int sw_audio_open(void) {
    if (g_sw_started) return !g_sw_failed;
    g_sw_quit = 0; g_sw_failed = 0; g_sw_booted = 0; g_sw_warm = 0;
    if (pthread_create(&g_sw_thr, NULL, sw_audio_thread, NULL) != 0) { g_sw_failed = 1; return 0; }
    g_sw_started = 1;
    for (int i = 0; i < 500 && !g_sw_booted; i++) svcSleepThread(2000000ULL);
    return !g_sw_failed;
}
#endif

static int audio_open(void) {
#ifdef __SWITCH__
    static int sw_tried, sw_ok;
    if (!sw_tried) {
        sw_tried = 1;
        sw_ok = sw_audio_open();
        pthread_mutex_lock(&g_lock);
        if (sw_ok) {
            g_dev_samples = (int)((uint32_t)SW_FRAMES * AUDIO_OUT_FREQ / SW_RATE);
            psp_report("audio: driver=audout %d Hz/%d frames (%d frames of 44.1 kHz per period, %d buffers in flight)\n",
                       SW_RATE, SW_FRAMES, g_dev_samples, SW_BUFS);
            psp_perf_note("audio: driver=audout %d Hz/%d frames (device buffer %.1f ms); guest 44.1 kHz resampled 4-point cubic\n",
                          SW_RATE, SW_FRAMES, SW_FRAMES * 1000.0 / SW_RATE);
            g_dev_state = 1;
        } else {
            psp_log("psprecomp: audout audio output unavailable; running without sound\n");
            g_dev_state = -1;
        }
        pthread_mutex_unlock(&g_lock);
    }
    return sw_ok;
#else
    pthread_mutex_lock(&g_lock);
    if (g_dev_state == 0) {
        g_dev_state = -1;
        if (SDL_InitSubSystem(SDL_INIT_AUDIO) != 0) {
            psp_log("psprecomp: SDL_InitSubSystem(AUDIO) failed (%s)\n", SDL_GetError());
        } else {
            int buf_ms = audio_buf_ms_cfg();
            SDL_AudioSpec want = {
                .freq = AUDIO_OUT_FREQ,
                .format = AUDIO_OUT_FMT,
                .channels = AUDIO_OUT_CH,
                .samples = audio_want_samples(buf_ms),
                .callback = audio_callback,
            };
            SDL_AudioSpec got = { 0 };
            g_dev = SDL_OpenAudioDevice(NULL, 0, &want, &got, 0);
            if (!g_dev) {
                psp_log("psprecomp: SDL_OpenAudioDevice failed (%s)\n", SDL_GetError());
            } else {
                g_dev_samples = got.samples > 0 ? got.samples : want.samples;
                psp_report(
                        "audio: driver=%s asked %d Hz/%d frames, got %d Hz/%d frames fmt %d ch %d\n",
                        SDL_GetCurrentAudioDriver() ? SDL_GetCurrentAudioDriver() : "?",
                        AUDIO_OUT_FREQ, want.samples, got.freq, got.samples,
                        (int)got.format, (int)got.channels);
                psp_perf_note("audio: driver=%s asked %d Hz/%d frames, got %d Hz/%d frames (device buffer %.1f ms)\n",
                              SDL_GetCurrentAudioDriver() ? SDL_GetCurrentAudioDriver() : "?",
                              AUDIO_OUT_FREQ, want.samples, got.freq, got.samples, got.samples * 1000.0 / (got.freq ? got.freq : 1));
                SDL_PauseAudioDevice(g_dev, 0);   /* devices open paused */
                g_dev_state = 1;
            }
        }
    }
    int ok = g_dev_state == 1;
    pthread_mutex_unlock(&g_lock);
    return ok;
#endif
}

/* Closes the output (SDL waits for a callback in flight): the module is about to be unloaded. */
void psprecomp_audio_shutdown(void) {
#ifdef __SWITCH__
    if (g_sw_started) {
        g_sw_quit = 1;
        pthread_join(g_sw_thr, NULL);
        g_sw_started = 0;
        for (int i = 0; i < SW_BUFS; i++) { free(g_sw_mem[i]); g_sw_mem[i] = NULL; }
    }
    g_dev_state = -1;
#else
    pthread_mutex_lock(&g_lock);
    const SDL_AudioDeviceID d = g_dev;
    const int opened = g_dev_state != 0;
    g_dev = 0;
    g_dev_state = -1;               /* nothing reopens it */
    pthread_mutex_unlock(&g_lock);
    if (d) SDL_CloseAudioDevice(d);        /* the callback is over once this returns */
    if (opened) SDL_QuitSubSystem(SDL_INIT_AUDIO);
#endif
    pthread_mutex_lock(&g_lock);
    for (int c = 0; c < AUDIO_CHANNELS; c++) { free(g_ring[c].buf); g_ring[c].buf = NULL; }
    free(g_host_ring.buf);
    memset(&g_host_ring, 0, sizeof g_host_ring);
    g_host_override = 0;
    pthread_mutex_unlock(&g_lock);
}

void psp_audio_channel_stop(int channel) {
    if (channel < 0 || channel >= AUDIO_CHANNELS) return;
    pthread_mutex_lock(&g_lock);
    audio_ring *r = &g_ring[channel];
    g_skip_left[channel] = 0;
    g_skip_aborted[channel] = 0;
    r->stopping = 1;
    if (r->count == 0) {
        r->active = 0;
        r->stopping = 0;
    }
    pthread_mutex_unlock(&g_lock);
}

void psprecomp_audio_reset(void) {
    pthread_mutex_lock(&g_lock);
    g_dev = 0;
    g_dev_state = 0;
    for (int c = 0; c < AUDIO_CHANNELS; c++) {
        audio_ring *r = &g_ring[c];
        r->head = r->tail = r->count = 0;
        r->active = r->stopping = r->dry = 0;
        r->target = r->block = r->trim = 0;
        r->lat_sum = 0;
        r->lat_n = 0;
        r->last_fill_us = 0;
        r->blocks = r->underruns = r->silence = r->dropped = 0;
        r->level_sum = r->level_n = 0;
        r->level_min = UINT32_MAX;
        r->level_max = 0;
        g_cb_min[c] = g_cb_max[c] = g_cb_n[c] = 0;
        g_underruns_play[c] = g_underruns_other[c] = 0;
        g_due_us[c] = 0;
        g_skip_left[c] = 0;
        g_skip_aborted[c] = 0;
    }
    g_host_ring.head = g_host_ring.tail = g_host_ring.count = 0;
    g_host_ring.active = g_host_ring.stopping = g_host_ring.dry = 0;
    g_host_ring.target = 0;
    g_host_override = 0;
#ifdef __SWITCH__
    g_sw_warm = 0;
#endif
    g_last_cb_us = 0;
    g_last_report_us = 0;
    g_start_us = 0;
    g_audio_blocks = 0;
    g_audio_maxblocks = 0;
    g_target = 0;
    g_mag_min = FULL_SCALE;
    g_mag_max = 0;
    g_mag_sum = 0;
    g_calls = 0;
    pthread_mutex_unlock(&g_lock);
}

void psp_audio_perf(uint64_t *blocks, uint64_t *underruns, uint32_t *level_min, uint32_t *level_max) {
    uint64_t u = 0, b = 0;
    uint32_t lo = UINT32_MAX, hi = 0;
    pthread_mutex_lock(&g_lock);
    for (int c = 0; c < AUDIO_CHANNELS; c++) {
        audio_ring *r = &g_ring[c];
        u += r->underruns;
        b += r->blocks;
        if (r->active) {
            if (r->count < lo) lo = r->count;
            if (r->count > hi) hi = r->count;
        }
    }
    pthread_mutex_unlock(&g_lock);
    *blocks = b; *underruns = u;
    *level_min = lo == UINT32_MAX ? 0 : lo;
    *level_max = hi;
}

void psprecomp_audio_report(void) {
    double mean = g_calls ? (double)g_mag_sum / (double)g_calls : 0.0;
    pthread_mutex_lock(&g_lock);
    for (int c = 0; c < AUDIO_CHANNELS; c++) {
        audio_ring *r = &g_ring[c];
        if (!r->blocks) continue;
        double avg = r->level_n ? (double)r->level_sum / (double)r->level_n : 0.0;
        psp_log(
                "psprecomp_audio_report: ch%d blocks=%llu samples/block=%u underruns=%llu "
                "(play=%llu other=%llu) silence=%llu dropped=%llu "
                "ring_min=%u ring_avg=%.0f ring_max=%u avg_ms=%.1f\n",
                c, (unsigned long long)r->blocks, r->block,
                (unsigned long long)r->underruns,
                (unsigned long long)g_underruns_play[c],
                (unsigned long long)g_underruns_other[c],
                (unsigned long long)r->silence,
                (unsigned long long)r->dropped,
                r->level_min == UINT32_MAX ? 0 : r->level_min, avg, r->level_max,
                avg * 1000.0 / AUDIO_OUT_FREQ);
    }
    pthread_mutex_unlock(&g_lock);
    psp_log("psprecomp_audio_report: blocks=%llu maxblocks=%llu frames=%llu "
                "mean_dBFS=%.1f max_dBFS=%.1f min_dBFS=%.1f\n",
            (unsigned long long)g_audio_blocks,
            (unsigned long long)g_audio_maxblocks,
            (unsigned long long)g_calls,
            mean > 0.0 ? 20.0 * log10(mean / (double)FULL_SCALE) : -INFINITY,
            g_mag_max ? 20.0 * log10((double)g_mag_max / (double)FULL_SCALE) : -INFINITY,
            g_mag_min ? 20.0 * log10((double)g_mag_min / (double)FULL_SCALE) : -INFINITY);
}

/* PSP volumes run 0..0x8000 (unity). */
static int scale_vol(int v) { return v < 0 ? 0 : v > 0x8000 ? 0x8000 : v; }

/* Channels that deliver small blocks (the keysounds, 256 frames) sit about
 * half a big block closer to the speaker than the music (2048 frames), because
 * latency per sample is the level at enqueue plus (block - 1) / 2. Letting
 * them queue a little more evens it out. The criterion is the block size, not
 * the channel number. EMOTIONALSENSE_KEY_TRIM=<frames> adjusts it. */
static uint32_t key_trim_for(uint32_t block) {
    if (block > 256) return 0;
    static int init;
    static uint32_t trim = 512;
    if (!init) {
        init = 1;
        const char *e = getenv("EMOTIONALSENSE_KEY_TRIM");
        if (e && e[0]) { int v = atoi(e); trim = v > 0 ? (uint32_t)v : 0; }
    }
    return trim;
}

/* A host asks to drop the next `ms` of one channel's output (a song whose silent lead-in is skipped together with the score clock): the
 * blocks are consumed unplayed and unpaced, so the game's own decoder runs through them fast. psp_audio_skip_left says how much is still to
 * drop, so the host can move its own clock when the stream has arrived. Expires after 5 s, so a channel the game does not use does not
 * keep it for later. */
static uint64_t skip_now_us(void) { struct timespec ts; clock_gettime(CLOCK_MONOTONIC, &ts); return (uint64_t)ts.tv_sec * 1000000u + (uint64_t)ts.tv_nsec / 1000u; }
void psp_audio_skip_ms(int channel, int ms) {
    if (channel < 0 || channel >= AUDIO_CHANNELS) return;
    g_skip_left[channel] = (int64_t)ms * 44100 / 1000;
    g_skip_until_us[channel] = skip_now_us() + 5000000u;
    g_skip_aborted[channel] = 0;
}
int psp_audio_skip_left(int channel) {
    if (channel < 0 || channel >= AUDIO_CHANNELS || g_skip_left[channel] <= 0) return 0;
    if (skip_now_us() > g_skip_until_us[channel]) { g_skip_left[channel] = 0; g_skip_aborted[channel] = 1; return 0; }
    return (int)(g_skip_left[channel] * 1000 / 44100) + 1;
}
int psp_audio_skip_expired(int channel) {
    return channel >= 0 && channel < AUDIO_CHANNELS ? g_skip_aborted[channel] : 0;
}
static int skipping(int ci) { return psp_audio_skip_left(ci) > 0; }

static atomic_int g_mute;
void psp_audio_mute(int on) { atomic_store(&g_mute, on); }

void psp_audio_output(int channel, int leftvol, int rightvol,
                      const int16_t *buf, int samples) {
    if (!buf || samples <= 0) return;
    const int ci = channel < 0 ? 0 : channel >= AUDIO_CHANNELS ? AUDIO_CHANNELS - 1 : channel;
    if (skipping(ci)) { g_skip_left[ci] -= samples; return; }
    if (!audio_open()) return;
    const int mute = atomic_load(&g_mute);
    const int lv = mute ? 0 : scale_vol(leftvol), rv = mute ? 0 : scale_vol(rightvol);
    uint64_t peak = 0, sum = 0;

    pthread_mutex_lock(&g_lock);
    audio_ring *r = &g_ring[ci];
    if (!r->buf) r->buf = calloc((size_t)RING_SAMPLES * 2, sizeof(int16_t));
    if (!r->buf) { pthread_mutex_unlock(&g_lock); return; }

    if ((uint32_t)samples > RING_SAMPLES - r->count) {
        r->dropped++;
        pthread_mutex_unlock(&g_lock);
        return;
    }

    for (int i = 0; i < samples; i++) {
        int l = ((int)buf[2 * i]     * lv) >> 15;
        int rr = ((int)buf[2 * i + 1] * rv) >> 15;
        r->buf[2 * r->head]     = (int16_t)l;
        r->buf[2 * r->head + 1] = (int16_t)rr;
        r->head = (r->head + 1) % RING_SAMPLES;
        uint64_t m = (uint64_t)abs(l), mr = (uint64_t)abs(rr);
        if (mr > m) m = mr;
        sum += m;
        if (m > peak) peak = m;
    }
    /* Latency per sample: a block that enters behind `count` frames has
     * samples with count .. count+block-1 frames in front of them. */
    r->lat_sum += (double)samples * ((double)r->count + ((double)samples - 1.0) / 2.0);
    r->lat_n += (uint64_t)samples;
    r->count += (uint32_t)samples;
    r->block = (uint32_t)samples;
    r->trim = key_trim_for(r->block);
    r->last_fill_us = host_now_us();
    r->blocks++;
    r->dry = 0;                 /* the ring is fed again: next dry is a new one */

    /* Prefill: one target for every channel, so keysounds and BGM have the
     * same latency. The largest guest block sets the floor (2048 frames =
     * 46 ms), plus the device period, measured jitter and margin. */
    if (!g_target) {
        const char *e = getenv("EMOTIONALSENSE_AUDIO_LATENCY_MS");
        int ms = e ? atoi(e) : audio_buf_ms_cfg();
        uint32_t cfg = ms > 0 ? (uint32_t)ms * AUDIO_OUT_FREQ / 1000 : 0;
        uint32_t base = (uint32_t)g_dev_samples + JITTER_SAMPLES + (ms < 20 ? 0u : (uint32_t)MARGIN_SAMPLES);
        g_target = base > cfg ? base : cfg;
        psp_perf_note("audio: prefill target %u frames (%.1f ms): option %d ms, device %d frames\n", g_target,
                      g_target * 1000.0 / AUDIO_OUT_FREQ, ms, g_dev_samples);
    }
    uint32_t blk_cap = r->block > (uint32_t)g_dev_samples * 2u ? (uint32_t)g_dev_samples * 2u : r->block;
    int ms_opt = audio_buf_ms_cfg();
    uint32_t floor = blk_cap + JITTER_SAMPLES + (ms_opt < 20 ? 0u : (uint32_t)MARGIN_SAMPLES);
    if (floor > g_target) {
        g_target = floor;
        for (int c = 0; c < AUDIO_CHANNELS; c++) {
            audio_ring *o = &g_ring[c];
            if (o->target && o->target < g_target) {
                o->target = g_target;
                o->active = 0;   /* re-prefill to the new common target */
            }
        }
    }
    if (g_target > RING_SAMPLES / 2) g_target = RING_SAMPLES / 2;
    if (!r->target) r->target = g_target;
    if (!r->active && !r->stopping && r->count >= r->target) r->active = 1;
    pthread_mutex_unlock(&g_lock);

    /* Histogram (diagnostic only; racy counters are fine across threads). */
    g_mag_sum += sum;
    g_calls += (uint64_t)samples;
    if (peak > g_mag_max) g_mag_max = peak;
    if (peak < g_mag_min) g_mag_min = peak;
    g_audio_blocks++;
    if (peak > g_audio_maxblocks) g_audio_maxblocks = peak;
}

static void ensure_target_locked(uint32_t block_frames) {
    if (!g_target) {
        const char *e = getenv("EMOTIONALSENSE_AUDIO_LATENCY_MS");
        int ms = e ? atoi(e) : audio_buf_ms_cfg();
        uint32_t cfg = ms > 0 ? (uint32_t)ms * AUDIO_OUT_FREQ / 1000 : 0;
        uint32_t base = (uint32_t)g_dev_samples + JITTER_SAMPLES + (ms < 20 ? 0u : (uint32_t)MARGIN_SAMPLES);
        g_target = base > cfg ? base : cfg;
        psp_perf_note("audio: prefill target %u frames (%.1f ms): option %d ms, device %d frames\n", g_target,
                      g_target * 1000.0 / AUDIO_OUT_FREQ, ms, g_dev_samples);
    }
    uint32_t blk_cap = block_frames > (uint32_t)g_dev_samples * 2u ? (uint32_t)g_dev_samples * 2u : block_frames;
    int ms_opt = audio_buf_ms_cfg();
    uint32_t floor = blk_cap + JITTER_SAMPLES + (ms_opt < 20 ? 0u : (uint32_t)MARGIN_SAMPLES);
    if (floor > g_target) {
        g_target = floor;
        for (int c = 0; c < AUDIO_CHANNELS; c++) {
            audio_ring *o = &g_ring[c];
            if (o->target && o->target < g_target) {
                o->target = g_target;
                o->active = 0;   /* re-prefill to the new common target */
            }
        }
    }
    if (g_target > RING_SAMPLES / 2) g_target = RING_SAMPLES / 2;
}

void psp_audio_host_override(int on) {
    if (on && !audio_open()) return;
    pthread_mutex_lock(&g_lock);
    if (on) {
        ensure_target_locked(2048u);
        if (!g_host_ring.buf) g_host_ring.buf = calloc((size_t)RING_SAMPLES * 2, sizeof(int16_t));
        g_host_ring.head = g_host_ring.tail = g_host_ring.count = 0;
        g_host_ring.active = g_host_ring.stopping = g_host_ring.dry = 0;
        g_host_ring.target = g_target;
        g_host_override = 1;
    } else {
        g_host_override = 0;
        g_host_ring.head = g_host_ring.tail = g_host_ring.count = 0;
        g_host_ring.active = g_host_ring.stopping = g_host_ring.dry = 0;
    }
    pthread_mutex_unlock(&g_lock);
}

void psp_audio_host_push(const int16_t *pcm, int frames) {
    if (!pcm || frames <= 0) return;
    pthread_mutex_lock(&g_lock);
    if (!g_host_override) { pthread_mutex_unlock(&g_lock); return; }
    if (!g_host_ring.buf) g_host_ring.buf = calloc((size_t)RING_SAMPLES * 2, sizeof(int16_t));
    if (!g_host_ring.buf) { pthread_mutex_unlock(&g_lock); return; }
    uint32_t space = RING_SAMPLES - g_host_ring.count;
    uint32_t n = (uint32_t)frames < space ? (uint32_t)frames : space;
    for (uint32_t i = 0; i < n; i++) {
        g_host_ring.buf[2 * g_host_ring.head]     = pcm[2 * i];
        g_host_ring.buf[2 * g_host_ring.head + 1] = pcm[2 * i + 1];
        g_host_ring.head = (g_host_ring.head + 1) % RING_SAMPLES;
    }
    g_host_ring.count += n;
    g_host_ring.last_fill_us = host_now_us();
    if (!g_host_ring.target) g_host_ring.target = g_target;
    if (!g_host_ring.active && g_host_ring.count >= g_host_ring.target) g_host_ring.active = 1;
    pthread_mutex_unlock(&g_lock);
}

uint32_t psp_audio_host_queued_frames(void) {
    pthread_mutex_lock(&g_lock);
    uint32_t c = g_host_ring.count;
    pthread_mutex_unlock(&g_lock);
    return c;
}

uint32_t psp_audio_host_target_frames(void) {
    pthread_mutex_lock(&g_lock);
    uint32_t t = g_target ? g_target : (uint32_t)g_dev_samples;
    pthread_mutex_unlock(&g_lock);
    return t;
}

int audio_passing_blocks(void) {
    return (int)g_audio_blocks;
}

/* --- S1: the device sets the pace -----------------------------------------
 *
 * Every blocking output waits until its channel's ring has room again, which is
 * what the hardware queue does on a PSP. The level of the ring IS that
 * channel's latency, so following it keeps keysounds and BGM at the same
 * distance from the speaker instead of letting each drift on its own clock. */

static int device_consuming(void) {
    if (g_dev_state != 1) return 0;
    return g_last_cb_us && host_now_us() - g_last_cb_us < 200000u;
}

/* The host-clock grid, kept as the fallback: virtual clock, no audio device
 * opened, or a callback that stopped for longer than 200 ms. */
static void audio_grid(int ch, uint64_t play_us) {
    static int ahead_init;
    static uint64_t ahead_us;
    if (!ahead_init) {
        ahead_init = 1;
        const char *e = getenv("EMOTIONALSENSE_AUDIO_AHEAD_MS");
        int ms = e ? atoi(e) : 0;
        ahead_us = (uint64_t)(ms > 0 ? ms : 0) * 1000u;
    }
    uint64_t now = host_now_us();
    if (g_due_us[ch] + 100000u < now) g_due_us[ch] = now;
    g_due_us[ch] += play_us;
    uint64_t t = host_now_us();
    if (t + ahead_us < g_due_us[ch])
        psp_threadman_sleep_real(g_due_us[ch] - ahead_us - t);
}

void psp_audio_wait(int channel, uint64_t play_us) {
    if (channel >= 0 && channel < AUDIO_CHANNELS && skipping(channel)) return;
    if (psp_threadman_clock_virtual()) {
        /* Deterministic runs cannot pace against the device: how much audio is
         * queued would differ from run to run. The frame wait owns the virtual
         * clock, so only hand over here. */
        psp_threadman_sleep_real(play_us);
        return;
    }
    if (channel < 0 || channel >= AUDIO_CHANNELS) return;
    if (!device_consuming()) { audio_grid(channel, play_us); return; }
    for (;;) {
        pthread_mutex_lock(&g_lock);
        uint32_t level = g_ring[channel].count;
        uint32_t target = g_target;
        if (target) target += g_ring[channel].trim;
        pthread_mutex_unlock(&g_lock);
        if (!target || level <= target) break;
        if (!device_consuming()) break;   /* the device stopped: do not hang */
        uint64_t excess_us = (uint64_t)(level - target) * 1000000u / AUDIO_OUT_FREQ;
        psp_threadman_sleep_real(excess_us ? excess_us : 1000u);
    }
}
