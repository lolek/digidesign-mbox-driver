/*
 * mboxctl — user-space driver/test tool for the original Digidesign Mbox (Mbox 1)
 *
 * USB ID 0dba:1000, USB 1.1 full speed, 2 in / 2 out, 24-bit, 48 kHz.
 * Protocol taken from the Linux kernel (sound/usb/quirks-table.h and
 * sound/usb/mixer_quirks.c, work by Clemens Ladisch and Damien Zammit):
 *   - interface 1, alt setting 1 carries both audio streams
 *   - EP 0x02 isochronous OUT (async per the device descriptor) -> playback;
 *     packet sizes follow the capture stream (implicit feedback)
 *   - EP 0x81 isochronous IN  (asynchronous) -> capture
 *   - sample format S24_3BE (3-byte big endian), 2 channels interleaved
 *   - sample rate set with UAC1 SET_CUR on the endpoint (48000 only)
 *   - clock source: SET_CUR on EP 0x81 with rate (internal) or 0 (S/PDIF sync)
 *   - input source: SET_CUR on interface 0, entity 5: 1 = analog, 2 = S/PDIF
 *
 * MIT License. Build: make   (needs libusb-1.0: brew install libusb pkg-config)
 */

#include <libusb.h>
#include <math.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#define MBOX_VID 0x0dba
#define MBOX_PID 0x1000
#define IFACE_AC 0
#define IFACE_AS 1
#define ALT_STREAM 1
#define EP_OUT 0x02
#define EP_IN 0x81
#define RATE 48000
#define CHANNELS 2
#define BYTES_PER_SAMPLE 3
#define FRAME_BYTES (CHANNELS * BYTES_PER_SAMPLE)   /* 6 */
#define OUT_PKT_FRAMES 48                           /* 48 kHz / 1000 packets/s */
#define OUT_PKT_BYTES (OUT_PKT_FRAMES * FRAME_BYTES) /* 288 */
#define IN_PKT_BYTES 0x130                          /* 304 = max packet size */
#define MAX_PKT_FRAMES (IN_PKT_BYTES / FRAME_BYTES) /* 50 */
#define MIN_PKT_FRAMES 44
#define PKTS_PER_XFER 8
#define NUM_XFERS 4
#define CTRL_TIMEOUT 1000

#define UAC_SET_CUR 0x01
#define UAC_GET_CUR 0x81

/* ------------------------------------------------------------------ */
/* Simple single-threaded ring buffer of interleaved int32 samples      */
/* (libusb callbacks and the main loop run in the same thread).         */

typedef struct {
    int32_t *buf;
    size_t cap;   /* in frames */
    size_t rd, wr; /* in frames, monotonically increasing */
} ring_t;

static int ring_init(ring_t *r, size_t frames) {
    r->buf = calloc(frames * CHANNELS, sizeof(int32_t));
    r->cap = frames;
    r->rd = r->wr = 0;
    return r->buf ? 0 : -1;
}
static size_t ring_fill(const ring_t *r) { return r->wr - r->rd; }
static size_t ring_space(const ring_t *r) { return r->cap - ring_fill(r); }
static void ring_push(ring_t *r, const int32_t *frames, size_t n) {
    for (size_t i = 0; i < n; i++) {
        size_t idx = (r->wr % r->cap) * CHANNELS;
        for (int c = 0; c < CHANNELS; c++) r->buf[idx + c] = frames[i * CHANNELS + c];
        r->wr++;
    }
}
static size_t ring_pop(ring_t *r, int32_t *frames, size_t n) {
    size_t avail = ring_fill(r);
    if (n > avail) n = avail;
    for (size_t i = 0; i < n; i++) {
        size_t idx = (r->rd % r->cap) * CHANNELS;
        for (int c = 0; c < CHANNELS; c++) frames[i * CHANNELS + c] = r->buf[idx + c];
        r->rd++;
    }
    return n;
}

/* ------------------------------------------------------------------ */
/* Sample conversion: int32 holds a sign-extended 24-bit value.        */

static inline void put_s24be(uint8_t *p, int32_t v) {
    p[0] = (uint8_t)((v >> 16) & 0xff);
    p[1] = (uint8_t)((v >> 8) & 0xff);
    p[2] = (uint8_t)(v & 0xff);
}
static inline int32_t get_s24be(const uint8_t *p) {
    int32_t v = ((int32_t)p[0] << 16) | ((int32_t)p[1] << 8) | p[2];
    if (v & 0x800000) v |= ~0xffffff;
    return v;
}

/* ------------------------------------------------------------------ */
/* Global state                                                         */

typedef enum { SRC_SILENCE, SRC_TONE, SRC_RING } source_t;
typedef enum { SINK_NONE, SINK_FILE, SINK_MONITOR } sink_t;

static volatile sig_atomic_t g_stop = 0;
static libusb_device_handle *g_dev = NULL;
static int g_inflight = 0;

static source_t g_source = SRC_SILENCE;
static sink_t g_sink = SINK_NONE;
static double g_tone_freq = 440.0, g_tone_phase = 0.0, g_tone_gain = 0.25;
static ring_t g_play;     /* frames waiting to be played */
static int g_play_eof = 0; /* no more data will be pushed into g_play */
static FILE *g_rec = NULL;
static uint64_t g_rec_frames = 0, g_rec_limit = 0;

static uint64_t g_out_frames = 0, g_in_frames = 0;
static uint64_t g_in_err_pkts = 0, g_out_err_pkts = 0;
static int32_t g_peak[CHANNELS];
static int g_meter = 0;

static void on_sigint(int s) { (void)s; g_stop = 1; }

/* Implicit feedback: the Mbox runs on its own crystal, so every OUT packet
 * carries as many frames as the device delivered in a recent IN packet. */
#define FBQ_LEN 64
static uint8_t g_fbq[FBQ_LEN];
static unsigned g_fb_rd = 0, g_fb_wr = 0;
static int g_feedback = 1;
static void fb_push(int frames) {
    if (frames < MIN_PKT_FRAMES || frames > MAX_PKT_FRAMES) return;
    if (g_fb_wr - g_fb_rd >= FBQ_LEN) g_fb_rd++; /* drop oldest */
    g_fbq[g_fb_wr++ % FBQ_LEN] = (uint8_t)frames;
}
static int fb_pop(void) {
    if (!g_feedback || g_fb_wr == g_fb_rd) return OUT_PKT_FRAMES;
    return g_fbq[g_fb_rd++ % FBQ_LEN];
}

/* ------------------------------------------------------------------ */
/* WAV helpers                                                          */

static void wr16(FILE *f, uint16_t v) { fputc(v & 0xff, f); fputc(v >> 8, f); }
static void wr32(FILE *f, uint32_t v) { wr16(f, v & 0xffff); wr16(f, v >> 16); }

static void wav_write_header(FILE *f, uint32_t data_bytes) {
    fseek(f, 0, SEEK_SET);
    fwrite("RIFF", 1, 4, f); wr32(f, 36 + data_bytes); fwrite("WAVE", 1, 4, f);
    fwrite("fmt ", 1, 4, f); wr32(f, 16); wr16(f, 1); wr16(f, CHANNELS);
    wr32(f, RATE); wr32(f, RATE * CHANNELS * 3); wr16(f, CHANNELS * 3); wr16(f, 24);
    fwrite("data", 1, 4, f); wr32(f, data_bytes);
}

typedef struct {
    FILE *f;
    int channels, bits;
    uint32_t remaining; /* bytes of sample data left */
} wav_in_t;

static uint32_t rd32(const uint8_t *p) { return p[0] | (p[1] << 8) | (p[2] << 16) | ((uint32_t)p[3] << 24); }
static uint16_t rd16(const uint8_t *p) { return p[0] | (p[1] << 8); }

static int wav_open(wav_in_t *w, const char *path) {
    uint8_t hdr[12], ch[8];
    int have_fmt = 0;
    uint32_t rate = 0;
    uint16_t fmt_tag = 0;
    memset(w, 0, sizeof(*w));
    w->f = fopen(path, "rb");
    if (!w->f) { perror(path); return -1; }
    if (fread(hdr, 1, 12, w->f) != 12 || memcmp(hdr, "RIFF", 4) || memcmp(hdr + 8, "WAVE", 4)) {
        fprintf(stderr, "%s: not a WAV file\n", path); return -1;
    }
    while (fread(ch, 1, 8, w->f) == 8) {
        uint32_t sz = rd32(ch + 4);
        if (!memcmp(ch, "fmt ", 4)) {
            uint8_t fmt[40] = {0};
            size_t n = sz < sizeof(fmt) ? sz : sizeof(fmt);
            if (fread(fmt, 1, n, w->f) != n) return -1;
            if (sz > n) fseek(w->f, sz - n, SEEK_CUR);
            fmt_tag = rd16(fmt); w->channels = rd16(fmt + 2); rate = rd32(fmt + 4); w->bits = rd16(fmt + 14);
            if (fmt_tag == 0xFFFE && n >= 26) fmt_tag = rd16(fmt + 24); /* WAVE_FORMAT_EXTENSIBLE */
            have_fmt = 1;
        } else if (!memcmp(ch, "data", 4)) {
            w->remaining = sz;
            break;
        } else {
            fseek(w->f, sz + (sz & 1), SEEK_CUR);
        }
    }
    if (!have_fmt || !w->remaining) { fprintf(stderr, "%s: missing fmt/data chunk\n", path); return -1; }
    if (fmt_tag != 1 || rate != RATE || (w->channels != 1 && w->channels != 2) ||
        (w->bits != 16 && w->bits != 24 && w->bits != 32)) {
        fprintf(stderr,
                "%s: only PCM WAV at 48000 Hz, mono/stereo, 16/24/32-bit is supported (file: tag %u, %u Hz, %d ch, %d bit).\n"
                "Convert it on a Mac with:  afconvert -f WAVE -d LEI24@48000 input.mp3 output.wav\n",
                path, fmt_tag, rate, w->channels, w->bits);
        return -1;
    }
    return 0;
}

/* Reads up to n frames as int32 (24-bit range). Returns frames read. */
static size_t wav_read(wav_in_t *w, int32_t *out, size_t n) {
    int bps = w->bits / 8, fb = bps * w->channels;
    uint8_t buf[4 * 2 * 1024];
    size_t done = 0;
    while (done < n && w->remaining >= (uint32_t)fb) {
        size_t want = n - done;
        if (want > 1024) want = 1024;
        if (want * fb > w->remaining) want = w->remaining / fb;
        size_t got = fread(buf, fb, want, w->f);
        if (!got) { w->remaining = 0; break; }
        w->remaining -= got * fb;
        for (size_t i = 0; i < got; i++) {
            for (int c = 0; c < CHANNELS; c++) {
                const uint8_t *p = buf + i * fb + (w->channels == 2 ? c : 0) * bps;
                int32_t v;
                if (bps == 2) v = (int16_t)rd16(p) * 256;
                else if (bps == 3) { v = p[0] | (p[1] << 8) | (p[2] << 16); if (v & 0x800000) v |= ~0xffffff; }
                else v = (int32_t)rd32(p) >> 8;
                out[(done + i) * CHANNELS + c] = v;
            }
        }
        done += got;
    }
    return done;
}

/* ------------------------------------------------------------------ */
/* Control requests                                                     */

static int set_ep_rate(uint8_t ep, int rate) {
    uint8_t d[3] = { rate & 0xff, (rate >> 8) & 0xff, (rate >> 16) & 0xff };
    return libusb_control_transfer(g_dev, LIBUSB_ENDPOINT_OUT | LIBUSB_REQUEST_TYPE_CLASS | LIBUSB_RECIPIENT_ENDPOINT,
                                   UAC_SET_CUR, 0x0100, ep, d, 3, CTRL_TIMEOUT);
}
static int get_ep_rate(uint8_t ep) {
    uint8_t d[3] = {0};
    int r = libusb_control_transfer(g_dev, LIBUSB_ENDPOINT_IN | LIBUSB_REQUEST_TYPE_CLASS | LIBUSB_RECIPIENT_ENDPOINT,
                                    UAC_GET_CUR, 0x0100, ep, d, 3, CTRL_TIMEOUT);
    if (r < 0) return r;
    return d[0] | (d[1] << 8) | (d[2] << 16);
}
static int get_input_source(void) { /* 1 analog, 2 spdif */
    uint8_t d = 0;
    int r = libusb_control_transfer(g_dev, LIBUSB_ENDPOINT_IN | LIBUSB_REQUEST_TYPE_CLASS | LIBUSB_RECIPIENT_INTERFACE,
                                    UAC_GET_CUR, 0x0000, 0x0500, &d, 1, CTRL_TIMEOUT);
    return r < 0 ? r : d;
}
static int set_input_source(int spdif) {
    uint8_t d = spdif ? 2 : 1;
    return libusb_control_transfer(g_dev, LIBUSB_ENDPOINT_OUT | LIBUSB_REQUEST_TYPE_CLASS | LIBUSB_RECIPIENT_INTERFACE,
                                   UAC_SET_CUR, 0x0000, 0x0500, &d, 1, CTRL_TIMEOUT);
}

/* ------------------------------------------------------------------ */
/* Device open/close                                                    */

static int dev_open(int claim_stream) {
    int r = libusb_init(NULL);
    if (r < 0) { fprintf(stderr, "libusb_init: %s\n", libusb_strerror(r)); return -1; }
    g_dev = libusb_open_device_with_vid_pid(NULL, MBOX_VID, MBOX_PID);
    if (!g_dev) {
        fprintf(stderr, "Mbox (0dba:1000) not found. Is it plugged in and is its USB LED lit?\n"
                        "Check with: system_profiler SPUSBDataType | grep -A8 -i mbox\n"
                        "If macOS sees it, the installed driver engine (mboxd) may own it - stop it first (see mboxctl usage).\n");
        return -1;
    }
    libusb_set_auto_detach_kernel_driver(g_dev, 1);
    if (!claim_stream) return 0;
    r = libusb_claim_interface(g_dev, IFACE_AS);
    if (r < 0) {
        fprintf(stderr, "Cannot claim interface %d: %s\n", IFACE_AS, libusb_strerror(r));
        if (r == LIBUSB_ERROR_ACCESS || r == LIBUSB_ERROR_BUSY)
            fprintf(stderr, "Another driver holds it (the installed mboxd engine?) - stop it, or run with sudo.\n");
        return -1;
    }
    r = libusb_set_interface_alt_setting(g_dev, IFACE_AS, ALT_STREAM);
    if (r < 0) { fprintf(stderr, "SET_INTERFACE %d/%d: %s\n", IFACE_AS, ALT_STREAM, libusb_strerror(r)); return -1; }
    if ((r = set_ep_rate(EP_IN, RATE)) < 0)
        fprintf(stderr, "Warning: setting 48 kHz on EP 0x81 failed (%s)\n", libusb_strerror(r));
    set_ep_rate(EP_OUT, RATE); /* optional, ignore errors */
    return 0;
}

static void dev_close(int claimed) {
    if (g_dev) {
        if (claimed) {
            libusb_set_interface_alt_setting(g_dev, IFACE_AS, 0);
            libusb_release_interface(g_dev, IFACE_AS);
        }
        libusb_close(g_dev);
    }
    libusb_exit(NULL);
}

/* ------------------------------------------------------------------ */
/* Isochronous streaming                                                */

static void fill_out(uint8_t *dst, int frames) {
    int32_t tmp[MAX_PKT_FRAMES * CHANNELS];
    int n = 0;
    if (g_source == SRC_TONE) {
        double inc = 2.0 * M_PI * g_tone_freq / RATE;
        for (int i = 0; i < frames; i++) {
            int32_t v = (int32_t)(sin(g_tone_phase) * g_tone_gain * 8388607.0);
            g_tone_phase += inc;
            if (g_tone_phase > 2.0 * M_PI) g_tone_phase -= 2.0 * M_PI;
            tmp[i * 2] = tmp[i * 2 + 1] = v;
        }
        n = frames;
    } else if (g_source == SRC_RING) {
        n = (int)ring_pop(&g_play, tmp, frames);
    }
    for (int i = 0; i < frames; i++)
        for (int c = 0; c < CHANNELS; c++)
            put_s24be(dst + (i * CHANNELS + c) * 3, i < n ? tmp[i * CHANNELS + c] : 0);
    g_out_frames += frames;
}

static void consume_in(const uint8_t *src, int bytes) {
    int frames = bytes / FRAME_BYTES;
    int32_t tmp[(IN_PKT_BYTES / FRAME_BYTES) * CHANNELS];
    for (int i = 0; i < frames; i++)
        for (int c = 0; c < CHANNELS; c++) {
            int32_t v = get_s24be(src + (i * CHANNELS + c) * 3);
            tmp[i * CHANNELS + c] = v;
            int32_t a = v < 0 ? -v : v;
            if (a > g_peak[c]) g_peak[c] = a;
        }
    g_in_frames += frames;
    fb_push(frames);
    if (g_sink == SINK_FILE && g_rec) {
        for (int i = 0; i < frames && (!g_rec_limit || g_rec_frames < g_rec_limit); i++) {
            for (int c = 0; c < CHANNELS; c++) { /* WAV is little endian */
                int32_t v = tmp[i * CHANNELS + c];
                fputc(v & 0xff, g_rec); fputc((v >> 8) & 0xff, g_rec); fputc((v >> 16) & 0xff, g_rec);
            }
            g_rec_frames++;
        }
        if (g_rec_limit && g_rec_frames >= g_rec_limit) g_stop = 1;
    } else if (g_sink == SINK_MONITOR) {
        size_t n = (size_t)frames;
        if (n > ring_space(&g_play)) n = ring_space(&g_play);
        ring_push(&g_play, tmp, n);
    }
}

/* Sets per-packet sizes from the feedback queue and fills the audio. */
static void prepare_out(struct libusb_transfer *t) {
    int frames[PKTS_PER_XFER];
    for (int i = 0; i < t->num_iso_packets; i++) {
        frames[i] = fb_pop();
        t->iso_packet_desc[i].length = frames[i] * FRAME_BYTES;
    }
    for (int i = 0; i < t->num_iso_packets; i++)
        fill_out(libusb_get_iso_packet_buffer(t, i), frames[i]);
}

static void LIBUSB_CALL out_cb(struct libusb_transfer *t) {
    if (t->status == LIBUSB_TRANSFER_CANCELLED || t->status == LIBUSB_TRANSFER_NO_DEVICE || g_stop) {
        if (t->status == LIBUSB_TRANSFER_NO_DEVICE) { fprintf(stderr, "\nThe Mbox was disconnected.\n"); g_stop = 1; }
        g_inflight--; return;
    }
    for (int i = 0; i < t->num_iso_packets; i++)
        if (t->iso_packet_desc[i].status != LIBUSB_TRANSFER_COMPLETED) g_out_err_pkts++;
    prepare_out(t);
    if (libusb_submit_transfer(t) < 0) { g_inflight--; g_stop = 1; }
}

static void LIBUSB_CALL in_cb(struct libusb_transfer *t) {
    if (t->status == LIBUSB_TRANSFER_CANCELLED || t->status == LIBUSB_TRANSFER_NO_DEVICE || g_stop) {
        if (t->status == LIBUSB_TRANSFER_NO_DEVICE) { fprintf(stderr, "\nThe Mbox was disconnected.\n"); g_stop = 1; }
        g_inflight--; return;
    }
    for (int i = 0; i < t->num_iso_packets; i++) {
        struct libusb_iso_packet_descriptor *d = &t->iso_packet_desc[i];
        if (d->status != LIBUSB_TRANSFER_COMPLETED) { g_in_err_pkts++; continue; }
        consume_in(libusb_get_iso_packet_buffer_simple(t, i), d->actual_length);
    }
    if (libusb_submit_transfer(t) < 0) { g_inflight--; g_stop = 1; }
}

static double now_s(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec + ts.tv_nsec / 1e9;
}

static double dbfs(int32_t peak) { return peak > 0 ? 20.0 * log10(peak / 8388607.0) : -144.0; }

/* Runs duplex streaming until g_stop, duration elapses (0 = forever), or
 * playback ring drains after EOF. refill() is called from the main loop. */
static int stream_run(double duration, void (*refill)(void)) {
    struct libusb_transfer *outs[NUM_XFERS] = {0}, *ins[NUM_XFERS] = {0};
    uint8_t *obuf[NUM_XFERS] = {0}, *ibuf[NUM_XFERS] = {0};
    int ok = 0;

    for (int i = 0; i < NUM_XFERS; i++) {
        outs[i] = libusb_alloc_transfer(PKTS_PER_XFER);
        ins[i] = libusb_alloc_transfer(PKTS_PER_XFER);
        obuf[i] = calloc(PKTS_PER_XFER, IN_PKT_BYTES);
        ibuf[i] = calloc(PKTS_PER_XFER, IN_PKT_BYTES);
        if (!outs[i] || !ins[i] || !obuf[i] || !ibuf[i]) { fprintf(stderr, "Out of memory\n"); goto out; }
        libusb_fill_iso_transfer(outs[i], g_dev, EP_OUT, obuf[i], PKTS_PER_XFER * IN_PKT_BYTES, PKTS_PER_XFER, out_cb, NULL, 1000);
        libusb_fill_iso_transfer(ins[i], g_dev, EP_IN, ibuf[i], PKTS_PER_XFER * IN_PKT_BYTES, PKTS_PER_XFER, in_cb, NULL, 1000);
        libusb_set_iso_packet_lengths(ins[i], IN_PKT_BYTES);
    }
    if (refill) refill();
    for (int i = 0; i < NUM_XFERS; i++) {
        prepare_out(outs[i]);
        int r1 = libusb_submit_transfer(ins[i]);
        if (r1 == 0) g_inflight++;
        int r2 = libusb_submit_transfer(outs[i]);
        if (r2 == 0) g_inflight++;
        if (r1 < 0 || r2 < 0) {
            fprintf(stderr, "Submitting an isochronous transfer failed: %s\n", libusb_strerror(r1 < 0 ? r1 : r2));
            g_stop = 1; break;
        }
    }

    double t0 = now_s(), last = t0;
    uint64_t in0 = 0;
    while (!g_stop) {
        struct timeval tv = { 0, 20000 };
        libusb_handle_events_timeout_completed(NULL, &tv, NULL);
        if (refill) refill();
        double t = now_s();
        if (duration > 0 && t - t0 >= duration) g_stop = 1;
        if (g_source == SRC_RING && g_sink != SINK_MONITOR && g_play_eof && ring_fill(&g_play) == 0) g_stop = 1;
        if (g_meter && t - last >= 0.5) {
            double rate = (g_in_frames - in0) / (t - last);
            fprintf(stderr, "\r  L %6.1f dBFS   R %6.1f dBFS   input %6.0f Hz   errors in/out %llu/%llu   ",
                    dbfs(g_peak[0]), dbfs(g_peak[1]), rate,
                    (unsigned long long)g_in_err_pkts, (unsigned long long)g_out_err_pkts);
            g_peak[0] = g_peak[1] = 0;
            in0 = g_in_frames; last = t;
        }
    }
    double elapsed = now_s() - t0;
    for (int i = 0; i < NUM_XFERS; i++) { libusb_cancel_transfer(outs[i]); libusb_cancel_transfer(ins[i]); }
    for (int guard = 0; g_inflight > 0 && guard < 200; guard++) {
        struct timeval tv = { 0, 10000 };
        libusb_handle_events_timeout_completed(NULL, &tv, NULL);
    }
    if (g_meter) fputc('\n', stderr);
    fprintf(stderr, "Done: %.1f s, sent %llu frames, received %llu frames (%.0f Hz), packet errors in/out %llu/%llu\n",
            elapsed, (unsigned long long)g_out_frames, (unsigned long long)g_in_frames,
            elapsed > 0 ? g_in_frames / elapsed : 0.0,
            (unsigned long long)g_in_err_pkts, (unsigned long long)g_out_err_pkts);
    ok = 1;
out:
    if (g_inflight == 0)
        for (int i = 0; i < NUM_XFERS; i++) {
            if (outs[i]) libusb_free_transfer(outs[i]);
            if (ins[i]) libusb_free_transfer(ins[i]);
            free(obuf[i]); free(ibuf[i]);
        }
    return ok ? 0 : -1;
}

/* ------------------------------------------------------------------ */
/* Commands                                                             */

static const char *xfer_name(int a) {
    static const char *n[] = { "control", "isochronous", "bulk", "interrupt" };
    return n[a & 3];
}
static const char *sync_name(int a) {
    static const char *n[] = { "none", "async", "adaptive", "sync" };
    return n[(a >> 2) & 3];
}

static int cmd_info(void) {
    if (dev_open(0) < 0) return 1;
    libusb_device *d = libusb_get_device(g_dev);
    struct libusb_device_descriptor dd;
    libusb_get_device_descriptor(d, &dd);
    unsigned char s[256];
    printf("Mbox found: bus %d, address %d, speed %d (2 = full speed / USB 1.1)\n",
           libusb_get_bus_number(d), libusb_get_device_address(d), libusb_get_device_speed(d));
    printf("  VID:PID %04x:%04x, bcdDevice %x.%02x (firmware), class %02x\n",
           dd.idVendor, dd.idProduct, dd.bcdDevice >> 8, dd.bcdDevice & 0xff, dd.bDeviceClass);
    if (dd.iManufacturer && libusb_get_string_descriptor_ascii(g_dev, dd.iManufacturer, s, sizeof s) > 0) printf("  Manufacturer: %s\n", s);
    if (dd.iProduct && libusb_get_string_descriptor_ascii(g_dev, dd.iProduct, s, sizeof s) > 0) printf("  Product: %s\n", s);
    if (dd.iSerialNumber && libusb_get_string_descriptor_ascii(g_dev, dd.iSerialNumber, s, sizeof s) > 0) printf("  Serial: %s\n", s);

    struct libusb_config_descriptor *cfg;
    if (libusb_get_active_config_descriptor(d, &cfg) == 0) {
        printf("  Configuration %d, %d interfaces, max power %d mA\n", cfg->bConfigurationValue, cfg->bNumInterfaces, cfg->MaxPower * 2);
        for (int i = 0; i < cfg->bNumInterfaces; i++) {
            const struct libusb_interface *itf = &cfg->interface[i];
            for (int a = 0; a < itf->num_altsetting; a++) {
                const struct libusb_interface_descriptor *id = &itf->altsetting[a];
                printf("    interface %d alt %d: class %02x/%02x/%02x, %d endpoints\n", id->bInterfaceNumber,
                       id->bAlternateSetting, id->bInterfaceClass, id->bInterfaceSubClass, id->bInterfaceProtocol, id->bNumEndpoints);
                for (int e = 0; e < id->bNumEndpoints; e++) {
                    const struct libusb_endpoint_descriptor *ep = &id->endpoint[e];
                    printf("      EP 0x%02x %s %s, max paket %d B, interval %d\n", ep->bEndpointAddress,
                           xfer_name(ep->bmAttributes), sync_name(ep->bmAttributes), ep->wMaxPacketSize, ep->bInterval);
                }
            }
        }
        libusb_free_config_descriptor(cfg);
    }
    for (int i = 0; i < 2; i++) {
        int k = libusb_kernel_driver_active(g_dev, i);
        printf("  Interface %d held by a kernel driver: %s\n", i, k == 1 ? "yes" : k == 0 ? "no" : libusb_strerror(k));
    }
    int src = get_input_source();
    printf("  Input: %s\n", src == 1 ? "analog" : src == 2 ? "S/PDIF" : libusb_strerror(src));
    int rate = get_ep_rate(EP_IN);
    if (rate >= 0) printf("  Clock: %s (%d)\n", rate == 0 ? "S/PDIF sync" : "internal", rate);
    else printf("  Clock: cannot read (%s)\n", libusb_strerror(rate));
    dev_close(0);
    return 0;
}

static int cmd_tone(double secs, double freq) {
    if (dev_open(1) < 0) { dev_close(0); return 1; }
    g_source = SRC_TONE; g_tone_freq = freq; g_meter = 1;
    fprintf(stderr, "Playing a %.0f Hz sine (-12 dBFS)%s. Ctrl+C stops.\n", freq, secs > 0 ? "" : " until stopped");
    int r = stream_run(secs, NULL);
    dev_close(1);
    return r ? 1 : 0;
}

static wav_in_t g_wav;
static void refill_from_wav(void) {
    int32_t tmp[1024 * CHANNELS];
    while (!g_play_eof && ring_space(&g_play) >= 1024) {
        size_t n = wav_read(&g_wav, tmp, 1024);
        ring_push(&g_play, tmp, n);
        if (n < 1024) g_play_eof = 1;
    }
}

static int cmd_play(const char *path) {
    if (wav_open(&g_wav, path) < 0) return 1;
    if (ring_init(&g_play, RATE) < 0) return 1;
    if (dev_open(1) < 0) { dev_close(0); return 1; }
    g_source = SRC_RING; g_meter = 1;
    fprintf(stderr, "Playing %s. Ctrl+C stops.\n", path);
    int r = stream_run(0, refill_from_wav);
    dev_close(1);
    return r ? 1 : 0;
}

static int cmd_record(const char *path, double secs) {
    g_rec = fopen(path, "wb");
    if (!g_rec) { perror(path); return 1; }
    wav_write_header(g_rec, 0);
    if (dev_open(1) < 0) { dev_close(0); fclose(g_rec); return 1; }
    g_sink = SINK_FILE; g_meter = 1;
    g_rec_limit = secs > 0 ? (uint64_t)(secs * RATE) : 0;
    fprintf(stderr, "Recording to %s%s. Ctrl+C stops.\n", path, secs > 0 ? "" : " until stopped");
    int r = stream_run(0, NULL);
    dev_close(1);
    uint64_t bytes = g_rec_frames * FRAME_BYTES;
    wav_write_header(g_rec, (uint32_t)(bytes > 0xffffffd0u ? 0xffffffd0u : bytes));
    fclose(g_rec);
    fprintf(stderr, "Saved %.2f s of audio (24-bit / 48 kHz / stereo).\n", (double)g_rec_frames / RATE);
    return r ? 1 : 0;
}

static int cmd_monitor(double secs) {
    if (ring_init(&g_play, RATE / 2) < 0) return 1;
    if (dev_open(1) < 0) { dev_close(0); return 1; }
    g_source = SRC_RING; g_sink = SINK_MONITOR; g_meter = 1;
    fprintf(stderr, "Monitoring input -> output through the computer. Ctrl+C stops.\n");
    int r = stream_run(secs, NULL);
    dev_close(1);
    return r ? 1 : 0;
}

static int cmd_input(const char *what) {
    int spdif = !strcmp(what, "spdif");
    if (!spdif && strcmp(what, "analog")) { fprintf(stderr, "usage: mboxctl input analog|spdif\n"); return 2; }
    if (dev_open(0) < 0) { dev_close(0); return 1; }
    int r = set_input_source(spdif);
    if (r < 0) fprintf(stderr, "Chyba: %s\n", libusb_strerror(r));
    else printf("Input set to %s. Note: selecting S/PDIF input also switches the clock to S/PDIF.\n", spdif ? "S/PDIF" : "analog");
    dev_close(0);
    return r < 0;
}

static int cmd_clock(const char *what) {
    int spdif = !strcmp(what, "spdif");
    if (!spdif && strcmp(what, "internal")) { fprintf(stderr, "usage: mboxctl clock internal|spdif\n"); return 2; }
    if (dev_open(0) < 0) { dev_close(0); return 1; }
    int r = set_ep_rate(EP_IN, spdif ? 0 : RATE);
    if (r < 0) fprintf(stderr, "Chyba: %s\n", libusb_strerror(r));
    else printf("Clock: %s\n", spdif ? "S/PDIF sync" : "internal 48 kHz");
    dev_close(0);
    return r < 0;
}

static void usage(void) {
    fprintf(stderr,
            "mboxctl - test & diagnostic tool for the Digidesign Mbox (1st generation)\n\n"
            "  mboxctl info                    show device descriptors and state\n"
            "  mboxctl tone [seconds] [Hz]     play a test tone (default 5 s, 440 Hz)\n"
            "  mboxctl play file.wav           play a WAV (48 kHz, 16/24/32-bit)\n"
            "  mboxctl record file.wav [s]     record the inputs (default 10 s, 0 = until Ctrl+C)\n"
            "  mboxctl monitor [seconds]       route input back to output (full-duplex test)\n"
            "  mboxctl input analog|spdif      select the input\n"
            "  mboxctl clock internal|spdif    select the clock source\n\n"
            "The installed driver's engine (mboxd) owns the Mbox; stop it before using mboxctl:\n"
            "  launchctl bootout gui/$(id -u)/cz.lolek.mboxd\n");
}

int main(int argc, char **argv) {
    if (argc < 2) { usage(); return 2; }
    signal(SIGINT, on_sigint);
    signal(SIGTERM, on_sigint);
    if (getenv("MBOX_NO_FEEDBACK")) g_feedback = 0;
    const char *c = argv[1];
    if (!strcmp(c, "info")) return cmd_info();
    if (!strcmp(c, "tone")) return cmd_tone(argc > 2 ? atof(argv[2]) : 5, argc > 3 ? atof(argv[3]) : 440);
    if (!strcmp(c, "play") && argc > 2) return cmd_play(argv[2]);
    if (!strcmp(c, "record") && argc > 2) return cmd_record(argv[2], argc > 3 ? atof(argv[3]) : 10);
    if (!strcmp(c, "monitor")) return cmd_monitor(argc > 2 ? atof(argv[2]) : 0);
    if (!strcmp(c, "input") && argc > 2) return cmd_input(argv[2]);
    if (!strcmp(c, "clock") && argc > 2) return cmd_clock(argv[2]);
    usage();
    return 2;
}
