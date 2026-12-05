/*
 * mboxd — user-space USB engine for the Digidesign Mbox (1st gen, 0dba:1000)
 *
 * Owns the USB device (via libusb) and bridges audio to the Core Audio plugin
 * (MboxAudioPlugin, loaded by coreaudiod) through the shared-memory ring in
 * MBAudioRing.h. Runs forever: waits for the Mbox to be plugged in, streams,
 * and goes back to waiting when it is unplugged. Meant to run as a LaunchAgent.
 *
 * Protocol (from Linux snd-usb-audio, verified on real hardware with mboxctl):
 *   interface 1 / alt 1, EP 0x81 iso IN, EP 0x02 iso OUT (async, implicit feedback),
 *   2 channels, S24_3BE, 48 kHz only.
 * Ring/playback model adapted from the Eleven Rack Driver by Matt Housley (MIT).
 *
 * Build: clang -O2 -o mboxd mboxd.c $(pkg-config --cflags --libs libusb-1.0)
 */

#include "MBAudioRing.h"
#include <libusb.h>
#include <math.h>
#include <signal.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#ifdef __APPLE__
#include <mach/mach.h>
#include <mach/mach_time.h>
#include <mach/thread_policy.h>
#include <pthread.h>
#include <CoreFoundation/CoreFoundation.h>
#include <IOKit/pwr_mgt/IOPMLib.h>
#include <IOKit/IOMessage.h>
#endif

#define MBOX_VID 0x0dba
#define MBOX_PID 0x1000
#define IFACE_AS 1
#define ALT_STREAM 1
#define EP_OUT 0x02
#define EP_IN 0x81
#define RATE 48000
#define CHANNELS 2
#define FRAME_BYTES 6
#define PKT_FRAMES 48
#define MAX_PKT_BYTES 0x130
#define MAX_PKT_FRAMES (MAX_PKT_BYTES / FRAME_BYTES)
#define MIN_PKT_FRAMES 44
#define PKTS_PER_XFER 8
#define NUM_XFERS 8   /* 8 x 8 ms = 64 ms queued, rides out scheduling hiccups */
#define CTRL_TIMEOUT 1000

/* Playback read head: trails coreaudiod's furthest written sample time. */
#define OUT_TARGET_LAT 1024u
#define OUT_MIN_LAT 128u
#define OUT_MAX_LAT 16384u

static volatile sig_atomic_t g_quit = 0;
static int g_stop = 0, g_unplugged = 0, g_inflight = 0;
static libusb_device_handle *g_dev = NULL;
static MBRing *g_ring = NULL;

static uint64_t g_hw_frames = 0, g_in_err = 0, g_out_err = 0;
static float g_in_ms[CHANNELS], g_out_ms[CHANNELS];
#define METER_A 0.9995f

static uint64_t g_play_head = 0, g_last_wmax = 0, g_prime_start = 0;
static double g_chunk = 512.0;   /* largest recent Core Audio write block (frames) */
static int g_idle_tx = 0, g_win_n = 0, g_prime_writes = 0;  /* per-session playback state (reset in run_session) */
static double g_win_min = 1e18;
static int g_play_init = 0, g_priming = 0;

#define FBQ_LEN 64
static uint8_t g_fbq[FBQ_LEN];
static unsigned g_fb_rd = 0, g_fb_wr = 0;

static void on_sig(int s) { (void)s; g_quit = 1; }

/* System sleep: the power thread sets g_sleep_req before the Mac sleeps and
 * waits (bounded) until the USB session has shut down cleanly (g_in_session 0),
 * so the Mbox is released in an orderly way instead of the transfers being cut
 * off mid-flight. After wake the main loop reopens the device as usual. */
static volatile int g_sleep_req = 0, g_in_session = 0;
static void logmsg(const char *fmt, ...);

/* Glitch diagnostics, reported to the log (rate-limited). */
static uint64_t g_reanchors = 0, g_stalls = 0, g_max_gap_us = 0;
static uint64_t g_rep_err_in = 0, g_rep_err_out = 0, g_rep_reanchor = 0, g_rep_stalls = 0;
static uint32_t g_rep_xrun = 0;
static int64_t g_last_reanchor_lag = 0;
static const char *g_last_reanchor_why = "";

static uint64_t now_us(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000u + (uint64_t)ts.tv_nsec / 1000u;
}

#ifdef __APPLE__
/* Real-time (time-constraint) scheduling for every thread of this process: the
 * main streaming thread AND libusb's internal Darwin event thread, which receives
 * USB completions from IOKit before our callbacks run. */
static void make_realtime(void) {
    mach_timebase_info_data_t tb;
    mach_timebase_info(&tb);
    double ticks_per_ms = 1e6 * (double)tb.denom / (double)tb.numer;
    thread_time_constraint_policy_data_t pol;
    pol.period = (uint32_t)(8.0 * ticks_per_ms);
    pol.computation = (uint32_t)(1.0 * ticks_per_ms);
    pol.constraint = (uint32_t)(4.0 * ticks_per_ms);
    pol.preemptible = 1;
    thread_act_array_t threads = NULL;
    mach_msg_type_number_t n = 0, ok = 0;
    if (task_threads(mach_task_self(), &threads, &n) != KERN_SUCCESS) {
        logmsg("real-time priority: cannot list threads");
        return;
    }
    for (mach_msg_type_number_t i = 0; i < n; i++) {
        if (thread_policy_set(threads[i], THREAD_TIME_CONSTRAINT_POLICY, (thread_policy_t)&pol,
                              THREAD_TIME_CONSTRAINT_POLICY_COUNT) == KERN_SUCCESS) ok++;
        mach_port_deallocate(mach_task_self(), threads[i]);
    }
    vm_deallocate(mach_task_self(), (vm_address_t)threads, n * sizeof(thread_act_t));
    logmsg("real-time priority enabled for %u of %u threads", ok, n);
}
#else
static void make_realtime(void) {}
#endif

static void logmsg(const char *fmt, ...) {
    char ts[32];
    time_t t = time(NULL);
    strftime(ts, sizeof ts, "%Y-%m-%d %H:%M:%S", localtime(&t));
    va_list ap;
    va_start(ap, fmt);
    printf("[%s] ", ts);
    vprintf(fmt, ap);
    printf("\n");
    fflush(stdout);
    va_end(ap);
}

static void fb_push(int frames) {
    if (frames < MIN_PKT_FRAMES || frames > MAX_PKT_FRAMES) return;
    if (g_fb_wr - g_fb_rd >= FBQ_LEN) g_fb_rd++;
    g_fbq[g_fb_wr++ % FBQ_LEN] = (uint8_t)frames;
}
static int fb_pop(void) { return g_fb_wr == g_fb_rd ? PKT_FRAMES : g_fbq[g_fb_rd++ % FBQ_LEN]; }

/* ------------------------------------------------- clock drift compensation
 * The Mbox runs on its own crystal; Core Audio's timeline (in the plugin) runs on
 * the Mac's clock. The two differ by some ppm, which would slowly drain or fill
 * the buffers and eventually force an audible re-anchor. Instead, both directions
 * are resampled by a tiny ratio:
 *  1. Feed-forward: the device's true rate is measured exactly from the number of
 *     frames it delivers per 1 ms USB frame, averaged since the session started
 *     (no timing jitter involved; the estimate only gets more precise over time).
 *  2. Centering: a very slow term keeps the buffer fill at its target, absorbing
 *     any residual difference between the USB frame clock and Core Audio's host
 *     clock. It has a dead band and changes only in slow, smooth ramps, so the
 *     ratio never wobbles: periodic wobble of even 0.2 ppm would be measurable as
 *     sidebands on high frequencies, a smooth ramp is not.
 * Measured in simulation: SINAD > 130 dB at 15 kHz without drift correction
 * active, and no dropouts over 1 h with +-500 ppm drift and any IO buffer size. */

static uint64_t g_rate_frames = 0, g_rate_pkts = 0;
static uint32_t g_rate_tick = 0;
static int g_rate_have = 0;
static double g_dev_ratio = 1.0;      /* device rate / 48000, as applied */
#define RATE_SLEW 0.05e-6             /* max change of the applied ratio per second */

static void rate_account(int frames, int ok) {
    if (ok) { g_rate_frames += (uint64_t)frames; g_rate_pkts++; }
    if (++g_rate_tick < 1000) return;        /* once per second */
    g_rate_tick = 0;
    if (g_rate_pkts < 5000) return;          /* need 5 s of data for a first estimate */
    double est = (double)g_rate_frames / (48.0 * (double)g_rate_pkts);
    if (est < 0.99 || est > 1.01) return;    /* sanity */
    if (!g_rate_have) { g_dev_ratio = est; g_rate_have = 1; return; }
    double d = est - g_dev_ratio;
    if (d > RATE_SLEW) d = RATE_SLEW; else if (d < -RATE_SLEW) d = -RATE_SLEW;
    g_dev_ratio += d;
}

#define CENTER_LIMIT    300e-6        /* centering term: at most +-300 ppm (0.5 cent) */
#define CENTER_KP       0.02          /* 1/s: proportional (fill error of 1 s -> 2 % ...) */
#define CENTER_KI       1e-4          /* 1/s^2: integral, critically damped with KP */
#define CENTER_DEADBAND 64.0          /* frames: inside this, hold the current term */
#define CENTER_SLEW     10e-6         /* max change of the term per second (a smooth ramp) */

typedef struct {
    double fill_f;     /* long-term average fill level (frames) */
    double integ;      /* integral of the error (s * s) */
    double c;          /* current centering term */
    int    have;
} drift_ctl_t;

/* PI controller on the ~10 s average fill level. alpha: EMA weight per call;
 * dt: seconds per call. Returns the (slew-limited) correction term. */
static double center_update(drift_ctl_t *d, double fill, double target, double alpha, double dt) {
    if (!d->have) { d->fill_f = fill; d->have = 1; }
    d->fill_f += alpha * (fill - d->fill_f);
    double err = d->fill_f - target, ct = d->c;
    if (fabs(err) > CENTER_DEADBAND) {
        double es = err / 48000.0;                       /* error in seconds of audio */
        d->integ += es * dt;
        double lim = CENTER_LIMIT / CENTER_KI;           /* anti-windup */
        if (d->integ > lim) d->integ = lim; else if (d->integ < -lim) d->integ = -lim;
        ct = CENTER_KP * es + CENTER_KI * d->integ;
        if (ct > CENTER_LIMIT) ct = CENTER_LIMIT; else if (ct < -CENTER_LIMIT) ct = -CENTER_LIMIT;
    }
    double step = CENTER_SLEW * dt, delta = ct - d->c;
    if (delta > step) delta = step; else if (delta < -step) delta = -step;
    d->c += delta;
    return d->c;
}

/* Band-limited interpolation: 64-tap Kaiser-windowed sinc (beta 7, cutoff 0.95 x
 * Nyquist = 22.8 kHz), 512 polyphase rows with linear interpolation between rows.
 * Magnitude is flat within +-0.003 dB up to 21 kHz at every fractional phase, so
 * the tiny drift correction never colours the sound. */
#define SINC_TAPS 64
#define SINC_HALF (SINC_TAPS / 2 - 1)      /* taps before x0 */
#define SINC_PHASES 512
static float g_sinc[SINC_PHASES + 1][SINC_TAPS];

static double bessel_i0(double x) {
    double sum = 1.0, term = 1.0, q = x * x / 4.0;
    for (int k = 1; k < 50; k++) { term *= q / ((double)k * k); sum += term; if (term < 1e-12 * sum) break; }
    return sum;
}

static void sinc_init(void) {
    const double beta = 7.0, fc = 0.95, L = SINC_TAPS / 2.0, i0b = bessel_i0(beta);
    for (int p = 0; p <= SINC_PHASES; p++) {
        double t = (double)p / SINC_PHASES, sum = 0.0, h[SINC_TAPS];
        for (int k = 0; k < SINC_TAPS; k++) {
            double x = (double)(k - SINC_HALF) - t, r = x / L;
            double w = fabs(r) <= 1.0 ? bessel_i0(beta * sqrt(1.0 - r * r)) / i0b : 0.0;
            double sx = fc * x;
            double sinc = fabs(sx) < 1e-12 ? 1.0 : sin(M_PI * sx) / (M_PI * sx);
            h[k] = fc * sinc * w;
            sum += h[k];
        }
        for (int k = 0; k < SINC_TAPS; k++) g_sinc[p][k] = (float)(h[k] / sum);
    }
}

/* x points at the oldest of SINC_TAPS frames (interleaved, CHANNELS wide); x0 is
 * frame SINC_HALF. Returns channel c at position x0 + t, t in [0,1). */
static inline float sinc_at(const float *x, int c, double t) {
    double pf = t * SINC_PHASES;
    int pi = (int)pf;
    if (pi >= SINC_PHASES) pi = SINC_PHASES - 1;
    float a = (float)(pf - pi);
    const float *r0 = g_sinc[pi], *r1 = g_sinc[pi + 1];
    float acc = 0.f;
    for (int k = 0; k < SINC_TAPS; k++) acc += x[k * CHANNELS + c] * (r0[k] + a * (r1[k] - r0[k]));
    return acc;
}

/* Capture side: push resampler (device frames in -> Core Audio frames out). */
typedef struct {
    float  h[SINC_TAPS * CHANNELS];   /* last SINC_TAPS input frames, oldest first */
    double phase;                     /* position between x0 and x1, in [0,1) */
} push_rs_t;

/* step = input frames per output frame (1.0 = passthrough). Returns frames written. */
static int push_rs_process(push_rs_t *r, const float *in, int n, double step, float *out, int max_out) {
    int o = 0;
    for (int i = 0; i < n; i++) {
        memmove(r->h, r->h + CHANNELS, sizeof(float) * (SINC_TAPS - 1) * CHANNELS);
        for (int c = 0; c < CHANNELS; c++) r->h[(SINC_TAPS - 1) * CHANNELS + c] = in[i * CHANNELS + c];
        while (r->phase < 1.0 && o < max_out) {
            for (int c = 0; c < CHANNELS; c++) out[o * CHANNELS + c] = sinc_at(r->h, c, r->phase);
            o++;
            r->phase += step;
        }
        r->phase -= 1.0;
    }
    return o;
}

static drift_ctl_t g_in_ctl, g_out_ctl;
static push_rs_t g_in_rs;
static double g_in_corr = 0.0, g_out_corr = 0.0;
static uint64_t g_in_last_rd = 0, g_in_rd_change_us = 0;
static double g_play_pos = 0.0;
static double g_in_chunk = 2048.0;       /* app's capture read block size (frames); starts at the max */
static uint64_t g_in_active_since = 0;     /* fractional playback position (Core Audio sample time) */
#define OUT_MIN_TARGET 768.0   /* target for the minimum lag behind Core Audio's writes */

/* ---------------------------------------------------------------- capture */

static void handle_in(const uint8_t *p, int bytes) {
    int frames = bytes / FRAME_BYTES;
    float buf[MAX_PKT_FRAMES * CHANNELS];
    for (int i = 0; i < frames; i++)
        for (int c = 0; c < CHANNELS; c++) {
            const uint8_t *s = p + (i * CHANNELS + c) * 3;
            int32_t v = ((int32_t)s[0] << 16) | ((int32_t)s[1] << 8) | s[2];
            if (v & 0x800000) v |= ~0xffffff;
            float f = (float)v / 8388608.0f;
            buf[i * CHANNELS + c] = f;
            g_in_ms[c] = g_in_ms[c] * METER_A + f * f * (1.0f - METER_A);
        }
    g_hw_frames += frames;
    fb_push(frames);
    if (g_ring && frames > 0) {
        uint64_t w = mb_load(&g_ring->inWrite), rd = mb_load(&g_ring->inRead);
        uint64_t tnow = g_hw_frames;   /* device clock: frames, 48 per ms */
        if (rd != g_in_last_rd) {
            uint64_t jump = rd - g_in_last_rd;
            if (g_in_last_rd && jump < 8192) {     /* learn the app's read block size */
                double j = (double)jump;
                g_in_chunk = j > g_in_chunk * 0.995 ? j : g_in_chunk * 0.995;
            }
            g_in_last_rd = rd; g_in_rd_change_us = tnow ? tnow : 1;
        }
        int reader_active = g_in_rd_change_us && tnow - g_in_rd_change_us < 9600;      /* 200 ms */
        /* Steer the fill level only while an app is actually recording, and start
         * measuring 300 ms after recording begins (once the plugin's first reads
         * have trimmed the backlog), so the controller never acts on a stale fill. */
        if (!reader_active) { g_in_active_since = 0; g_in_ctl.have = 0; g_in_ctl.integ = 0; }
        else if (!g_in_active_since) g_in_active_since = tnow;
        /* The plugin accepts a fill between one read block and block + 2048 frames
         * just before each read; aim for the middle of that window. */
        if (reader_active && tnow - g_in_active_since > 14400)                         /* 300 ms */
            g_in_corr = center_update(&g_in_ctl, (double)(w - rd), 1024.0 + g_in_chunk / 2.0, 0.0001, 0.001);
        float rs[(MAX_PKT_FRAMES + 4) * CHANNELS];
        int n = push_rs_process(&g_in_rs, buf, frames, g_dev_ratio * (1.0 + g_in_corr), rs, MAX_PKT_FRAMES + 4);
        if (w - rd + (uint64_t)n > MB_RING_FRAMES)                 /* safety net */
            mb_store(&g_ring->inRead, w + (uint64_t)n - MB_RING_FRAMES / 2);
        if (n > 0) mb_in_write(g_ring, rs, (uint32_t)n);
        /* While no app is recording, keep the ring trimmed to exactly the target
         * fill (dropping the oldest audio), so recording always starts settled
         * instead of at the top of the plugin's window. */
        if (!reader_active) {
            uint64_t w2 = w + (uint64_t)n, keep = (uint64_t)(1024.0 + g_in_chunk / 2.0);
            if (w2 - mb_load(&g_ring->inRead) > keep) mb_store(&g_ring->inRead, w2 - keep);
            g_in_last_rd = mb_load(&g_ring->inRead);   /* our own trim is not app activity */
        }
        mb_store(&g_ring->hwFrames, g_hw_frames);
        for (int c = 0; c < CHANNELS; c++) g_ring->inLevel[c] = sqrtf(g_in_ms[c]);
    }
}

/* --------------------------------------------------------------- playback */

static void anchor_play_head(uint64_t *wmax_out) {
    uint64_t wmax = mb_load(&g_ring->outWriteMax);
    int active = (wmax != g_last_wmax);
    /* A re-anchor right after Core Audio was idle (playback starting/resuming, or a
     * fresh StartIO timeline) is a normal start, not a glitch. */
    int was_idle = g_idle_tx >= 12;                    /* >= ~100 ms without writes */
    g_idle_tx = active ? 0 : (g_idle_tx < 1000 ? g_idle_tx + 1 : g_idle_tx);
    if (active && g_last_wmax && wmax > g_last_wmax && wmax - g_last_wmax < 8192) {
        double jump = (double)(wmax - g_last_wmax);
        g_chunk = jump > g_chunk * 0.995 ? jump : g_chunk * 0.995;
        if (g_chunk > 4096.0) g_chunk = 4096.0;
    }
    if (!g_play_init || g_play_head + OUT_MAX_LAT < wmax ||
        (active && !g_priming && g_play_head + OUT_MIN_LAT > wmax)) {
        if (g_play_init && active && !was_idle && wmax + OUT_MAX_LAT > g_last_wmax) {
            g_reanchors++;
            g_last_reanchor_lag = (int64_t)wmax - (int64_t)g_play_head;
            g_last_reanchor_why = g_play_head + OUT_MAX_LAT < wmax ? "Core Audio ran ahead"
                                                                     : "Core Audio fell behind / jumped back";
        }
        g_priming = 1;
        g_prime_writes = 0;
        g_prime_start = wmax;
        g_play_head = wmax;
        g_play_init = 1;
    }
    if (g_priming) {
        /* Watch a few Core Audio writes to learn its block size, then start with
         * enough margin that reading can never catch up with writing:
         * lag = minimum target + two blocks (covers doubled / late blocks). */
        if (active) g_prime_writes++;
        double need = OUT_MIN_TARGET + 2.0 * g_chunk;
        if (active && g_prime_writes >= 3 && (double)wmax >= (double)g_prime_start + need) {
            g_play_head = wmax - (uint64_t)need;
            g_priming = 0;
        } else if (g_play_head > wmax) {
            g_play_head = wmax;
        }
    } else if (g_play_head > wmax) {
        g_play_head = wmax;
    }
    g_last_wmax = wmax;
    mb_store(&g_ring->outPlayHead, g_play_head);
    *wmax_out = wmax;
}

static void prepare_out(struct libusb_transfer *t) {
    int frames[PKTS_PER_XFER];
    uint64_t wmax = 0;
    if (g_ring) anchor_play_head(&wmax);
    for (int i = 0; i < t->num_iso_packets; i++) {
        frames[i] = fb_pop();
        t->iso_packet_desc[i].length = frames[i] * FRAME_BYTES;
    }
    /* Drift control: hold the lag behind Core Audio's write head at target. */
    if (g_ring) {
        if ((uint64_t)g_play_pos != g_play_head) g_play_pos = (double)g_play_head; /* re-anchored */
    }
    double ratio = (1.0 / g_dev_ratio) * (1.0 + g_out_corr);   /* Core Audio frames per device frame */
    for (int i = 0; i < t->num_iso_packets; i++) {
        uint8_t *dst = libusb_get_iso_packet_buffer(t, i);
        float buf[MAX_PKT_FRAMES * CHANNELS];
        int nf = frames[i];
        if (g_ring && g_priming) {
            /* Prebuffering: play silence and do not advance, so playback later starts
             * exactly at the prime point instead of jumping back over audio. */
            memset(buf, 0, sizeof buf);
            g_play_pos = (double)g_play_head;
        } else if (g_ring) {
            /* Read the Core Audio frames this packet spans plus the filter's reach. */
            enum { SRC_MAX = MAX_PKT_FRAMES * 2 + SINC_TAPS + 4 };
            float src[SRC_MAX * CHANNELS];
            int64_t ip = (int64_t)g_play_pos;
            int64_t base = ip - SINC_HALF;
            int64_t last = (int64_t)(g_play_pos + nf * ratio) + (SINC_TAPS - SINC_HALF) + 1;
            uint32_t span = (uint32_t)(last - base + 1);
            if (span > SRC_MAX) span = SRC_MAX;
            int64_t pre = base < 0 ? -base : 0;                  /* frames before time 0: silence */
            if (pre > (int64_t)span) pre = span;
            memset(src, 0, (size_t)pre * CHANNELS * sizeof(float));
            if ((uint32_t)pre < span)
                mb_out_read_at(g_ring, (uint64_t)(base + pre), wmax, src + pre * CHANNELS, span - (uint32_t)pre);
            for (int f = 0; f < nf; f++) {
                double p = g_play_pos + f * ratio;
                int64_t fp = (int64_t)p;
                int64_t off = fp - SINC_HALF - base;             /* oldest tap index in src */
                if (off < 0) off = 0;
                if (off + SINC_TAPS > (int64_t)span) off = (int64_t)span - SINC_TAPS;
                for (int c = 0; c < CHANNELS; c++)
                    buf[f * CHANNELS + c] = sinc_at(src + off * CHANNELS, c, p - (double)fp);
            }
            g_play_pos += nf * ratio;
            if (g_play_pos > (double)wmax) g_play_pos = (double)wmax;  /* never read past what CA wrote */
            g_play_head = (uint64_t)g_play_pos;
        } else {
            memset(buf, 0, sizeof buf);
        }
        for (int f = 0; f < nf; f++)
            for (int c = 0; c < CHANNELS; c++) {
                float v = buf[f * CHANNELS + c];
                if (v > 1.f) v = 1.f; else if (v < -1.f) v = -1.f;
                g_out_ms[c] = g_out_ms[c] * METER_A + v * v * (1.0f - METER_A);
                int32_t s = (int32_t)lrintf(v * 8388607.0f);
                uint8_t *d = dst + (f * CHANNELS + c) * 3;
                d[0] = (uint8_t)(s >> 16); d[1] = (uint8_t)(s >> 8); d[2] = (uint8_t)s;
            }
    }
    /* Centering: steer the *minimum* lag over ~250 ms (the moment just before
     * Core Audio's next block arrives) to OUT_MIN_TARGET, so the read position
     * never gets close to unwritten audio, whatever the IO buffer size. */
    if (g_idle_tx >= 12) {
        /* Nothing is playing: there is no lag to steer. Reset the centering so it
         * cannot wind up against the empty buffer, and so playback restarts clean
         * (it re-primes anyway when Core Audio writes again). */
        memset(&g_out_ctl, 0, sizeof g_out_ctl);
        g_out_corr = 0.0;
        g_win_min = 1e18; g_win_n = 0;
    } else if (g_ring && !g_priming && g_play_init && wmax >= g_play_head) {
        double lag = (double)wmax - g_play_pos;
        if (lag < g_win_min) g_win_min = lag;
        if (++g_win_n >= 32) {
            g_out_corr = center_update(&g_out_ctl, g_win_min, OUT_MIN_TARGET + g_chunk, 0.025, 0.256);
            g_win_min = 1e18; g_win_n = 0;
        }
    } else {
        g_win_min = 1e18; g_win_n = 0;
    }
    if (g_ring)
        for (int c = 0; c < CHANNELS; c++) g_ring->outLevel[c] = sqrtf(g_out_ms[c]);
}

/* -------------------------------------------------------------- callbacks */

static int finished(struct libusb_transfer *t) {
    if (t->status == LIBUSB_TRANSFER_NO_DEVICE) { g_unplugged = 1; g_stop = 1; }
    if (t->status == LIBUSB_TRANSFER_CANCELLED || t->status == LIBUSB_TRANSFER_NO_DEVICE || g_stop || g_quit) {
        g_inflight--;
        return 1;
    }
    return 0;
}

static void LIBUSB_CALL in_cb(struct libusb_transfer *t) {
    if (finished(t)) return;
    for (int i = 0; i < t->num_iso_packets; i++) {
        struct libusb_iso_packet_descriptor *d = &t->iso_packet_desc[i];
        if (d->status != LIBUSB_TRANSFER_COMPLETED) { g_in_err++; rate_account(0, 0); continue; }
        rate_account((int)d->actual_length / FRAME_BYTES, 1);
        handle_in(libusb_get_iso_packet_buffer_simple(t, i), d->actual_length);
    }
    if (libusb_submit_transfer(t) < 0) { g_inflight--; g_stop = 1; }
}

static uint64_t g_last_out_cb = 0;
static void LIBUSB_CALL out_cb(struct libusb_transfer *t) {
    if (finished(t)) return;
    uint64_t n = now_us();
    if (g_last_out_cb) {
        uint64_t gap = n - g_last_out_cb;
        if (gap > g_max_gap_us) g_max_gap_us = gap;
        if (gap > (uint64_t)(NUM_XFERS - 2) * 8000u) g_stalls++; /* USB queue nearly drained */
    }
    g_last_out_cb = n;
    for (int i = 0; i < t->num_iso_packets; i++)
        if (t->iso_packet_desc[i].status != LIBUSB_TRANSFER_COMPLETED) g_out_err++;
    prepare_out(t);
    if (libusb_submit_transfer(t) < 0) { g_inflight--; g_stop = 1; }
}

/* ---------------------------------------------------------------- session */

static int set_ep_rate(uint8_t ep, int rate) {
    uint8_t d[3] = { rate & 0xff, (rate >> 8) & 0xff, (rate >> 16) & 0xff };
    return libusb_control_transfer(g_dev, LIBUSB_ENDPOINT_OUT | LIBUSB_REQUEST_TYPE_CLASS | LIBUSB_RECIPIENT_ENDPOINT,
                                   0x01, 0x0100, ep, d, 3, CTRL_TIMEOUT);
}

/* One streaming session with a connected Mbox. Returns when unplugged or quitting. */
static void run_session(void) {
    struct libusb_transfer *outs[NUM_XFERS] = {0}, *ins[NUM_XFERS] = {0};
    uint8_t *obuf[NUM_XFERS] = {0}, *ibuf[NUM_XFERS] = {0};
    int r;

    libusb_set_auto_detach_kernel_driver(g_dev, 1);
    if ((r = libusb_claim_interface(g_dev, IFACE_AS)) < 0) {
        logmsg("cannot claim the audio interface: %s (is mboxctl running?)", libusb_strerror(r));
        sleep(2);
        return;
    }
    if ((r = libusb_set_interface_alt_setting(g_dev, IFACE_AS, ALT_STREAM)) < 0) {
        logmsg("SET_INTERFACE failed: %s", libusb_strerror(r));
        libusb_release_interface(g_dev, IFACE_AS);
        sleep(2);
        return;
    }
    if ((r = set_ep_rate(EP_IN, RATE)) < 0) logmsg("warning: setting 48 kHz on EP 0x81 failed: %s", libusb_strerror(r));
    set_ep_rate(EP_OUT, RATE);

    g_stop = g_unplugged = 0;
    g_in_err = g_out_err = 0;
    g_reanchors = g_stalls = g_max_gap_us = 0;
    g_rep_err_in = g_rep_err_out = g_rep_reanchor = g_rep_stalls = 0;
    g_rep_xrun = g_ring ? g_ring->xrunCount : 0;
    g_last_out_cb = 0;
    memset(&g_in_ctl, 0, sizeof g_in_ctl); memset(&g_out_ctl, 0, sizeof g_out_ctl);
    memset(&g_in_rs, 0, sizeof g_in_rs);
    g_in_corr = g_out_corr = 0.0; g_play_pos = 0.0; g_chunk = 512.0;
    g_idle_tx = 0; g_win_n = 0; g_win_min = 1e18; g_prime_writes = 0;
    g_in_chunk = 2048.0; g_in_active_since = 0;
    g_rate_frames = g_rate_pkts = 0; g_rate_tick = 0; g_rate_have = 0; g_dev_ratio = 1.0; g_in_last_rd = 0; g_in_rd_change_us = 0;
    g_fb_rd = g_fb_wr = 0;
    g_play_init = g_priming = 0;
    g_play_head = g_last_wmax = 0;
    if (g_ring) {
        mb_store(&g_ring->outWriteMax, 0);
        mb_store(&g_ring->outPlayHead, 0);
        mb_store32(&g_ring->sampleRate, RATE);
        mb_store32(&g_ring->engineRunning, 1);
    }

    for (int i = 0; i < NUM_XFERS; i++) {
        outs[i] = libusb_alloc_transfer(PKTS_PER_XFER);
        ins[i] = libusb_alloc_transfer(PKTS_PER_XFER);
        obuf[i] = calloc(PKTS_PER_XFER, MAX_PKT_BYTES);
        ibuf[i] = calloc(PKTS_PER_XFER, MAX_PKT_BYTES);
        if (!outs[i] || !ins[i] || !obuf[i] || !ibuf[i]) { logmsg("out of memory"); g_stop = 1; break; }
        libusb_fill_iso_transfer(outs[i], g_dev, EP_OUT, obuf[i], PKTS_PER_XFER * MAX_PKT_BYTES, PKTS_PER_XFER, out_cb, NULL, 1000);
        libusb_fill_iso_transfer(ins[i], g_dev, EP_IN, ibuf[i], PKTS_PER_XFER * MAX_PKT_BYTES, PKTS_PER_XFER, in_cb, NULL, 1000);
        libusb_set_iso_packet_lengths(ins[i], MAX_PKT_BYTES);
    }
    for (int i = 0; i < NUM_XFERS && !g_stop; i++) {
        prepare_out(outs[i]);
        if ((r = libusb_submit_transfer(ins[i])) == 0) g_inflight++;
        else { logmsg("IN transfer: %s", libusb_strerror(r)); g_stop = 1; break; }
        if ((r = libusb_submit_transfer(outs[i])) == 0) g_inflight++;
        else { logmsg("OUT transfer: %s", libusb_strerror(r)); g_stop = 1; break; }
    }
    if (!g_stop) logmsg("Mbox connected, streaming 2 in / 2 out @ 48 kHz");

    time_t last_stat = time(NULL);
    while (!g_stop && !g_quit && !g_sleep_req) {
        struct timeval tv = { 0, 100000 };
        libusb_handle_events_timeout_completed(NULL, &tv, NULL);
        time_t now = time(NULL);
        static time_t last_event = 0;
        uint32_t xr = g_ring ? g_ring->xrunCount : 0;
        if (now != last_event && (g_in_err != g_rep_err_in || g_out_err != g_rep_err_out ||
                                  g_reanchors != g_rep_reanchor || g_stalls != g_rep_stalls || xr != g_rep_xrun)) {
            if (g_stalls != g_rep_stalls)
                logmsg("STALL: engine was not scheduled in time (%llux, longest gap %.1f ms)",
                       (unsigned long long)(g_stalls - g_rep_stalls), g_max_gap_us / 1000.0);
            if (g_reanchors != g_rep_reanchor)
                logmsg("REANCHOR: %s (%llux, lag %lld frames)", g_last_reanchor_why,
                       (unsigned long long)(g_reanchors - g_rep_reanchor), (long long)g_last_reanchor_lag);
            if (g_in_err != g_rep_err_in || g_out_err != g_rep_err_out)
                logmsg("USB: packet errors in +%llu, out +%llu",
                       (unsigned long long)(g_in_err - g_rep_err_in), (unsigned long long)(g_out_err - g_rep_err_out));
            if (xr != g_rep_xrun) logmsg("capture buffer overrun (+%u)", xr - g_rep_xrun);  /* should not happen now */
            g_rep_err_in = g_in_err; g_rep_err_out = g_out_err; g_rep_reanchor = g_reanchors;
            g_rep_stalls = g_stalls; g_rep_xrun = xr; g_max_gap_us = 0;
            last_event = now;
        }
        if (now - last_stat >= 600) { /* status line every 10 minutes */
            logmsg("running%s: Mbox crystal %+.1f ppm, centering out %+.1f / in %+.1f ppm, packet errors in/out %llu/%llu",
                   g_idle_tx >= 12 ? " (nothing playing)" : "", (g_dev_ratio - 1.0) * 1e6, g_out_corr * 1e6, g_in_corr * 1e6,
                   (unsigned long long)g_in_err, (unsigned long long)g_out_err);
            last_stat = now;
        }
    }
    g_stop = 1;
    for (int i = 0; i < NUM_XFERS; i++) {
        if (outs[i]) libusb_cancel_transfer(outs[i]);
        if (ins[i]) libusb_cancel_transfer(ins[i]);
    }
    for (int guard = 0; g_inflight > 0 && guard < 300; guard++) {
        struct timeval tv = { 0, 10000 };
        libusb_handle_events_timeout_completed(NULL, &tv, NULL);
    }
    if (g_inflight == 0)
        for (int i = 0; i < NUM_XFERS; i++) {
            if (outs[i]) libusb_free_transfer(outs[i]);
            if (ins[i]) libusb_free_transfer(ins[i]);
            free(obuf[i]); free(ibuf[i]);
        }
    else
        logmsg("warning: %d transfers did not finish", g_inflight); /* leak rather than free in-flight memory */
    g_inflight = 0;
    if (g_ring) {
        mb_store32(&g_ring->engineRunning, 0);
        for (int c = 0; c < CHANNELS; c++) { g_ring->inLevel[c] = g_ring->outLevel[c] = 0.f; g_in_ms[c] = g_out_ms[c] = 0.f; }
    }
    if (!g_unplugged) {
        libusb_set_interface_alt_setting(g_dev, IFACE_AS, 0);
        libusb_release_interface(g_dev, IFACE_AS);
    }
    logmsg(g_unplugged ? "Mbox disconnected, waiting for it to return"
                       : g_sleep_req ? "Mac is going to sleep: streaming stopped, Mbox released"
                                     : "streaming stopped");
}

#ifdef __APPLE__
static io_connect_t g_pm_root = MACH_PORT_NULL;

static void pm_cb(void *ref, io_service_t svc, natural_t msg, void *arg) {
    (void)ref; (void)svc;
    switch (msg) {
    case kIOMessageCanSystemSleep:          /* idle sleep request: never veto it */
        IOAllowPowerChange(g_pm_root, (long)arg);
        break;
    case kIOMessageSystemWillSleep:
        g_sleep_req = 1;
        for (int i = 0; g_in_session && i < 400; i++) usleep(10000);   /* <= 4 s */
        IOAllowPowerChange(g_pm_root, (long)arg);
        break;
    case kIOMessageSystemHasPoweredOn:
        if (g_sleep_req) logmsg("Mac woke up: reconnecting the Mbox");
        g_sleep_req = 0;
        break;
    default:
        break;
    }
}

static void *pm_thread(void *unused) {
    (void)unused;
    IONotificationPortRef port = NULL;
    io_object_t notifier = 0;
    g_pm_root = IORegisterForSystemPower(NULL, &port, pm_cb, &notifier);
    if (g_pm_root == MACH_PORT_NULL) { logmsg("warning: cannot watch system sleep"); return NULL; }
    CFRunLoopAddSource(CFRunLoopGetCurrent(), IONotificationPortGetRunLoopSource(port), kCFRunLoopCommonModes);
    CFRunLoopRun();
    return NULL;
}
#endif

#ifndef MBOXD_VERSION
#define MBOXD_VERSION "dev"
#endif

int main(int argc, char **argv) {
    if (argc > 1 && (!strcmp(argv[1], "--version") || !strcmp(argv[1], "-v"))) {
        printf("mboxd %s\n", MBOXD_VERSION);
        return 0;
    }
    /* Log to ~/Library/Logs/mboxd.log when started by launchd (no terminal). */
    if (!isatty(STDOUT_FILENO) && getenv("HOME") && !getenv("MBOXD_NO_LOGFILE")) {
        char path[1024];
        snprintf(path, sizeof path, "%s/Library/Logs/mboxd.log", getenv("HOME"));
        FILE *lf = fopen(path, "a");          /* only redirect if the file can be opened */
        if (lf) { fflush(stdout); dup2(fileno(lf), STDOUT_FILENO); dup2(fileno(lf), STDERR_FILENO); fclose(lf); }
    }
    signal(SIGINT, on_sig);
    signal(SIGTERM, on_sig);
    signal(SIGPIPE, SIG_IGN);

    int created = 0;
    g_ring = mb_ring_create(&created);
    if (!g_ring) logmsg("WARNING: shared memory unavailable - audio cannot reach Core Audio");
    else logmsg("mboxd %s started (shared ring %s)", MBOXD_VERSION, created ? "created" : "attached");

    int r = libusb_init(NULL);
    if (r < 0) { logmsg("libusb_init: %s", libusb_strerror(r)); return 1; }
    sinc_init();
    make_realtime();
#ifdef __APPLE__
    {   /* created after make_realtime(), so it stays an ordinary-priority thread */
        pthread_t th;
        if (pthread_create(&th, NULL, pm_thread, NULL) == 0) pthread_detach(th);
    }
#endif

    int waiting_logged = 0;
    while (!g_quit) {
        if (g_sleep_req) { usleep(100000); continue; }      /* Mac asleep / going to sleep */
        g_in_session = 1;
        g_dev = libusb_open_device_with_vid_pid(NULL, MBOX_VID, MBOX_PID);
        if (!g_dev) {
            g_in_session = 0;
            if (!waiting_logged) { logmsg("waiting for the Mbox to be connected..."); waiting_logged = 1; }
            sleep(1);
            continue;
        }
        waiting_logged = 0;
        run_session();
        libusb_close(g_dev);
        g_dev = NULL;
        g_in_session = 0;
        if (!g_quit && !g_sleep_req) sleep(1);
    }
    libusb_exit(NULL);
    if (g_ring) { mb_store32(&g_ring->engineRunning, 0); mb_ring_close(g_ring, 0); }
    logmsg("stopped");
    return 0;
}
