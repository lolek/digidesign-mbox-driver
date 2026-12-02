/**
 * @file MBAudioRing.h
 * @brief Shared-memory audio transport between the user-space USB engine and the
 *        Core Audio HAL plugin (an @c AudioServerPlugin loaded by @c coreaudiod).
 *
 * No kernel driver, no system extension: the app owns the USB device and streams
 * audio, while the HAL plugin — running inside @c coreaudiod — exchanges float32
 * frames with the app through two lock-free single-producer/single-consumer rings
 * held in a POSIX shared-memory object.
 *
 * - **Input ring**  — capture:  app/USB is producer, @c coreaudiod is consumer (8 ch).
 * - **Output ring** — playback: @c coreaudiod is producer, app/USB is consumer (6 ch).
 *
 * Mbox channel map (interleaved float32): inputs 0 In 1, 1 In 2; outputs 0 Out 1, 1 Out 2.
 * (Original Eleven Rack map, kept for reference:)
 * - Inputs (8): 0 Guitar In, 1 Mic In, 2 Eleven Rig L, 3 Eleven Rig R,
 *               4 Digital In L, 5 Digital In R, 6 Line In L, 7 Line In R
 * - Outputs (6): 0 Main Out L, 1 Main Out R, 2 Re-Amp L, 3 Re-Amp R,
 *                4 Digital Out L, 5 Digital Out R
 *
 * @note This header compiles as **both C and C++** (the USB engine is C, the plugin
 *       is C++). Shared fields are plain integers with identical layout in both
 *       languages; atomicity is provided by Clang/GCC @c __atomic builtins rather
 *       than @c _Atomic / @c std::atomic. All shared-memory specifics live behind
 *       ::mb_ring_create / ::mb_ring_attach / ::mb_ring_close so the transport can
 *       be swapped later without touching callers.
 */

#ifndef MB_AUDIO_RING_H
#define MB_AUDIO_RING_H

#include <stdint.h>
#include <stddef.h>
#include <string.h>
#include <fcntl.h>
#include <unistd.h>
#include <sys/mman.h>
#include <sys/stat.h>

#define MB_RING_MAGIC    0x31584F4Du        /**< Header magic ('R','E','1','6') identifying the v6 layout. */
#define MB_RING_VERSION  7u                 /**< Shared-layout version; bump on any struct change. */
#define MB_RING_NAME     "/MboxAudioRing" /**< POSIX shared-memory object name. */
#define MB_IN_CH         2u                 /**< Capture channel count (device → Core Audio). */
#define MB_OUT_CH        2u                 /**< Playback channel count (Core Audio → device). */
#define MB_RING_FRAMES   32768u             /**< Ring capacity in frames (power of two; ~0.68 s at 48 kHz). */
#define MB_RING_MASK     (MB_RING_FRAMES - 1u) /**< Mask for wrapping a frame counter to a ring index. */
/** Zero-timestamp period (frames): the timeline advances by this each ring wrap.
 *  A quarter of the buffer, mirroring BlackHole's ring:period = 4:1 headroom. */
#define MB_ZTS_PERIOD    8192u

/**
 * @brief Shared-memory layout mapped by both the engine and the plugin.
 *
 * The header fields are control/diagnostic state; the two float arrays are the
 * capture and playback ring buffers. Frame counters are monotonic (they never
 * wrap in practice); a ring index is @c counter @c & @c ::MB_RING_MASK.
 *
 * @warning Do not reorder or resize fields without bumping ::MB_RING_VERSION and
 *          ::MB_RING_MAGIC — a stale mapping from another build must be rejected.
 */
typedef struct {
    uint32_t magic;               /**< ::MB_RING_MAGIC once initialized; published last. */
    uint32_t version;             /**< ::MB_RING_VERSION of the creating build. */
    uint32_t sampleRate;          /**< Current sample rate in Hz; the plugin publishes the Core Audio rate. */
    uint32_t streamingRequested;  /**< Plugin sets 1 between StartIO and StopIO, else 0 (power hint). */
    uint32_t engineRunning;       /**< Engine sets 1 while USB streaming is live. */
    uint32_t xrunCount;           /**< Diagnostics: count of producer overruns (dropped frames). */
    uint32_t inChannels;          /**< Sanity copy of ::MB_IN_CH. */
    uint32_t outChannels;         /**< Sanity copy of ::MB_OUT_CH. */

    uint64_t inWrite;             /**< Capture producer (app) write counter, in frames. */
    uint64_t inRead;              /**< Capture consumer (coreaudiod) read counter, in frames. */
    uint64_t outWrite;            /**< (Legacy FIFO — unused in the time-addressed model.) */
    uint64_t outRead;             /**< (Legacy FIFO — unused in the time-addressed model.) */

    /**
     * @name Time-addressed playback (multi-client mix, BlackHole model)
     * coreaudiod calls WriteMix per client at each client's absolute output sample
     * time, so `out[]` is a ring indexed by sample time (position =
     * `sampleTime % MB_RING_FRAMES`); the plugin overwrites at the position and
     * publishes ::outWriteMax = the furthest sample time written. The engine reads
     * at ::outPlayHead, trailing ::outWriteMax, and emits silence for any position
     * past the write head. (Capture keeps the FIFO ::inWrite/::inRead — single
     * consumer, not the multi-client-output bug.)
     * @{
     */
    uint64_t outWriteMax;   /**< Furthest playback sample time written (plugin → engine). */
    uint64_t outPlayHead;   /**< Engine playback read position, in sample time (diagnostic). */
    /** @} */

    /** Hardware clock: total frames the device has clocked in, advanced by the
     *  engine every captured frame while streaming — regardless of whether the
     *  capture ring is being drained. Unlike ::inWrite (which freezes when the
     *  capture ring saturates with no consumer), this always tracks the true
     *  device rate, so the plugin can lock Core Audio's timeline to the real
     *  hardware clock. Monotonic; 0 before streaming starts. */
    uint64_t hwFrames;

    float in [MB_RING_FRAMES * MB_IN_CH];   /**< Capture ring: interleaved ::MB_IN_CH-wide float frames. */
    float out[MB_RING_FRAMES * MB_OUT_CH];  /**< Playback ring: interleaved ::MB_OUT_CH-wide float frames. */

    /**
     * @name Live metering
     * Per-channel decaying peak (linear 0..1) published by the engine every
     * captured/played frame, independent of the ring fill state — so a UI can
     * show live levels even when nothing is draining the ring. Written only by
     * the engine; read by observers. Non-atomic (a stale read is harmless).
     * @{
     */
    float inLevel [MB_IN_CH];   /**< Live input peak per capture channel. */
    float outLevel[MB_OUT_CH];  /**< Live output peak per playback channel. */
    /** @} */

    /**
     * @name WriteMix call-pattern diagnostics (temporary)
     * The plugin records, per playback DoIOOperation(WriteMix) call, how the host's
     * output sample-time ranges relate call-to-call: sequential (append-equivalent),
     * backward/overlapping, or gapped — plus how often the client id changes. Used
     * to confirm whether coreaudiod interleaves multiple clients (which a FIFO
     * append mis-handles). Written by the plugin, read by a diagnostic tool.
     * @{
     */
    uint32_t dbgWmCount;          /**< Total WriteMix calls. */
    uint32_t dbgWmSeq;            /**< Calls whose sample time continued the previous (sequential). */
    uint32_t dbgWmBack;           /**< Calls whose sample time went backward/overlapped. */
    uint32_t dbgWmGap;            /**< Calls whose sample time jumped forward (gap). */
    uint32_t dbgWmClientChanges;  /**< Times the client id differed from the previous call. */
    uint32_t dbgWmLastClient;     /**< Most recent client id seen. */
    /** @} */

    /** Hardware clock (engine → app). Written by the engine ~1 Hz; read by the menu-bar app. */
    uint32_t clockSource;         /**< Clock source the engine asserted: 1 Internal · 2 AES · 3 S/PDIF. */
    uint32_t clockLocked;         /**< 1 if that source is locked/valid (Internal is always 1; digital = its UAC2 Clock-Validity bit). */
} MBRing;

/**
 * @name Atomic accessors
 * Acquire/release helpers usable from both C and C++ (Clang/GCC builtins).
 * @{
 */
/** @brief Atomically load a 64-bit counter with acquire ordering. */
static inline uint64_t mb_load(const uint64_t *p) { return __atomic_load_n(p, __ATOMIC_ACQUIRE); }
/** @brief Atomically store a 64-bit counter with release ordering. */
static inline void     mb_store(uint64_t *p, uint64_t v) { __atomic_store_n(p, v, __ATOMIC_RELEASE); }
/** @brief Atomically load a 32-bit field with acquire ordering. */
static inline uint32_t mb_load32(const uint32_t *p) { return __atomic_load_n(p, __ATOMIC_ACQUIRE); }
/** @brief Atomically store a 32-bit field with release ordering. */
static inline void     mb_store32(uint32_t *p, uint32_t v) { __atomic_store_n(p, v, __ATOMIC_RELEASE); }
/** @} */

/**
 * @brief Create or open the shared ring and map it into the caller's address space.
 *
 * If the shared object does not exist it is created, sized, and initialized;
 * otherwise it is opened and (if its magic is stale) re-initialized. Typically
 * called by the engine.
 *
 * @param[out] created  Optional. Set to non-zero if this call created a fresh
 *                       object, zero if it opened an existing one. May be @c NULL.
 * @return Pointer to the mapped ::MBRing, or @c NULL on failure.
 */
static inline MBRing *mb_ring_create(int *created) {
    int firstTime = 0;
    int fd = shm_open(MB_RING_NAME, O_RDWR, 0666);
    if (fd < 0) {
        fd = shm_open(MB_RING_NAME, O_RDWR | O_CREAT | O_EXCL, 0666);
        if (fd < 0) { fd = shm_open(MB_RING_NAME, O_RDWR, 0666); if (fd < 0) return NULL; }
        else firstTime = 1;
    }
    /* Ensure the object is at least the current struct size. A ring left over
       from an older, smaller layout is grown here so the new fields are backed
       (accessing beyond the object's size would otherwise fault). */
    {
        struct stat st;
        if (fstat(fd, &st) != 0) { close(fd); if (firstTime) shm_unlink(MB_RING_NAME); return NULL; }
        if ((size_t)st.st_size < sizeof(MBRing) &&
            ftruncate(fd, (off_t)sizeof(MBRing)) != 0) {
            close(fd); if (firstTime) shm_unlink(MB_RING_NAME); return NULL;
        }
    }
    void *m = mmap(0, sizeof(MBRing), PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    close(fd);
    if (m == MAP_FAILED) return NULL;
    MBRing *r = (MBRing *)m;
    if (firstTime || mb_load32(&r->magic) != MB_RING_MAGIC) {
        memset(r, 0, sizeof(MBRing));
        r->version     = MB_RING_VERSION;
        r->sampleRate  = 48000;
        r->inChannels  = MB_IN_CH;
        r->outChannels = MB_OUT_CH;
        r->clockSource = 1;                     /* Internal until the engine publishes the real value */
        r->clockLocked = 1;
        mb_store32(&r->magic, MB_RING_MAGIC);   /* publish last */
    }
    if (created) *created = firstTime;
    return r;
}

/**
 * @brief Attach to an already-created ring (does not create it).
 *
 * Typically called by the plugin. Returns @c NULL if the object does not exist
 * yet or its header magic does not match ::MB_RING_MAGIC.
 *
 * @return Pointer to the mapped ::MBRing, or @c NULL if unavailable/invalid.
 */
static inline MBRing *mb_ring_attach(void) {
    int fd = shm_open(MB_RING_NAME, O_RDWR, 0666);
    if (fd < 0) return NULL;
    void *m = mmap(0, sizeof(MBRing), PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    close(fd);
    if (m == MAP_FAILED) return NULL;
    MBRing *r = (MBRing *)m;
    if (mb_load32(&r->magic) != MB_RING_MAGIC) { munmap(m, sizeof(MBRing)); return NULL; }
    return r;
}

/**
 * @brief Unmap the ring and, optionally, remove the shared-memory name.
 * @param r          Ring to unmap (may be @c NULL).
 * @param unlink_it  Non-zero to also @c shm_unlink the name (the engine does this on shutdown).
 */
static inline void mb_ring_close(MBRing *r, int unlink_it) {
    if (r) munmap(r, sizeof(MBRing));
    if (unlink_it) shm_unlink(MB_RING_NAME);
}

/**
 * @name SPSC ring operations
 * Single-producer/single-consumer moves of interleaved float32 frames. Counts are
 * in FRAMES (a frame is @c nch interleaved floats). Each function returns the
 * number of frames actually moved.
 * @{
 */

/** @brief Frames of free space given write/read counters. */
static inline uint32_t mb__space(uint64_t w, uint64_t rd) { return MB_RING_FRAMES - (uint32_t)(w - rd); }
/** @brief Frames available to read given write/read counters. */
static inline uint32_t mb__avail(uint64_t w, uint64_t rd) { return (uint32_t)(w - rd); }

/**
 * @brief Copy @p frames of @p nch-wide interleaved audio into a ring, handling wrap.
 * @param buf      Base of the ring's float array.
 * @param nch      Channels per frame.
 * @param counter  Producer's current write counter (frames).
 * @param src      Source interleaved samples.
 * @param frames   Frame count to write (must not exceed free space).
 */
static inline void mb__wr(float *buf, uint32_t nch, uint64_t counter, const float *src, uint32_t frames) {
    uint32_t idx = (uint32_t)(counter & MB_RING_MASK);
    uint32_t first = MB_RING_FRAMES - idx; if (first > frames) first = frames;
    memcpy(buf + (size_t)idx * nch, src, (size_t)first * nch * sizeof(float));
    if (first < frames) memcpy(buf, src + (size_t)first * nch, (size_t)(frames - first) * nch * sizeof(float));
}
/**
 * @brief Copy @p frames of @p nch-wide interleaved audio out of a ring, handling wrap.
 * @param buf      Base of the ring's float array.
 * @param nch      Channels per frame.
 * @param counter  Consumer's current read counter (frames).
 * @param dst      Destination interleaved buffer.
 * @param frames   Frame count to read (must not exceed available frames).
 */
static inline void mb__rd(const float *buf, uint32_t nch, uint64_t counter, float *dst, uint32_t frames) {
    uint32_t idx = (uint32_t)(counter & MB_RING_MASK);
    uint32_t first = MB_RING_FRAMES - idx; if (first > frames) first = frames;
    memcpy(dst, buf + (size_t)idx * nch, (size_t)first * nch * sizeof(float));
    if (first < frames) memcpy(dst + (size_t)first * nch, buf, (size_t)(frames - first) * nch * sizeof(float));
}

/**
 * @brief Capture producer: write ::MB_IN_CH-wide frames (app → coreaudiod).
 * @param r       Ring.
 * @param src     Interleaved ::MB_IN_CH-channel source frames.
 * @param frames  Requested frame count.
 * @return Frames written; fewer than requested (and ::MBRing::xrunCount incremented) on overrun.
 */
static inline uint32_t mb_in_write(MBRing *r, const float *src, uint32_t frames) {
    uint64_t w = mb_load(&r->inWrite), rd = mb_load(&r->inRead);
    uint32_t space = mb__space(w, rd);
    if (frames > space) { r->xrunCount++; frames = space; }
    mb__wr(r->in, MB_IN_CH, w, src, frames);
    mb_store(&r->inWrite, w + frames);
    return frames;
}

/**
 * @brief Backlog the consumer keeps ahead of the read head (~43 ms at 48 kHz).
 *
 * Bounds latency and rides out small producer/consumer clock drift: if the ring
 * accumulates more than this, the consumer skips the stale surplus.
 */
#define MB_TARGET_FILL 2048u

/**
 * @brief Capture consumer: read ::MB_IN_CH-wide frames (coreaudiod).
 *
 * If the backlog exceeds @p frames + ::MB_TARGET_FILL (e.g. the ring filled while
 * idle, or clock drift), stale frames are skipped so the read stays near the write
 * head — bounding latency and preventing the ring from sitting permanently full.
 * The consumer owns @c inRead, so this skip is safe. On underrun fewer frames are
 * returned and the caller's buffer beyond that stays whatever it was (zero-filled
 * by the caller).
 *
 * @param r       Ring.
 * @param dst     Destination interleaved ::MB_IN_CH-channel buffer.
 * @param frames  Requested frame count.
 * @return Frames actually read (may be fewer than requested on underrun).
 */
static inline uint32_t mb_in_read(MBRing *r, float *dst, uint32_t frames) {
    uint64_t w = mb_load(&r->inWrite), rd = mb_load(&r->inRead);
    uint32_t avail = mb__avail(w, rd);
    if (avail > frames + MB_TARGET_FILL) {
        uint32_t drop = avail - (frames + MB_TARGET_FILL);
        rd += drop; avail -= drop;
    }
    if (frames > avail) frames = avail;
    mb__rd(r->in, MB_IN_CH, rd, dst, frames);
    mb_store(&r->inRead, rd + frames);
    return frames;
}

/**
 * @brief Playback producer: write ::MB_OUT_CH-wide frames (coreaudiod → app).
 * @param r       Ring.
 * @param src     Interleaved ::MB_OUT_CH-channel source frames.
 * @param frames  Requested frame count.
 * @return Frames written; fewer (and ::MBRing::xrunCount incremented) on overrun.
 */
static inline uint32_t mb_out_write(MBRing *r, const float *src, uint32_t frames) {
    uint64_t w = mb_load(&r->outWrite), rd = mb_load(&r->outRead);
    uint32_t space = mb__space(w, rd);
    if (frames > space) { r->xrunCount++; frames = space; }
    mb__wr(r->out, MB_OUT_CH, w, src, frames);
    mb_store(&r->outWrite, w + frames);
    return frames;
}

/**
 * @brief Time-addressed playback producer: write @p frames at absolute sample time
 *        @p base (position @c base%::MB_RING_FRAMES), overwriting, with wrap-split.
 *
 * Used by the plugin for each per-client WriteMix. Overwrites (not additive),
 * matching BlackHole — coreaudiod hands us the frames for this sample-time range,
 * and later cycles for the same range simply re-write them. Advances
 * ::MBRing::outWriteMax to the furthest sample time written.
 */
static inline void mb_out_write_at(MBRing *r, uint64_t base, const float *src, uint32_t frames) {
    uint32_t start = (uint32_t)(base & MB_RING_MASK);
    uint32_t first = MB_RING_FRAMES - start; if (first > frames) first = frames;
    memcpy(r->out + (size_t)start * MB_OUT_CH, src, (size_t)first * MB_OUT_CH * sizeof(float));
    if (frames > first)
        memcpy(r->out, src + (size_t)first * MB_OUT_CH, (size_t)(frames - first) * MB_OUT_CH * sizeof(float));
    uint64_t end = base + frames;
    if (end > mb_load(&r->outWriteMax)) mb_store(&r->outWriteMax, end);
}

/**
 * @brief Time-addressed playback consumer: read @p frames from sample time
 *        @p playHead into @p dst; positions at/after @p writeMax emit silence.
 *
 * Used by the engine. Silence past the write head means a paused/stopped source
 * (coreaudiod stopped advancing ::MBRing::outWriteMax) plays as silence rather
 * than looping stale ring contents.
 */
static inline void mb_out_read_at(const MBRing *r, uint64_t playHead, uint64_t writeMax,
                                  float *dst, uint32_t frames) {
    for (uint32_t f = 0; f < frames; f++) {
        float *d = dst + (size_t)f * MB_OUT_CH;
        if (playHead + f < writeMax) {
            const float *s = r->out + (size_t)((playHead + f) & MB_RING_MASK) * MB_OUT_CH;
            for (uint32_t c = 0; c < MB_OUT_CH; c++) d[c] = s[c];
        } else {
            for (uint32_t c = 0; c < MB_OUT_CH; c++) d[c] = 0.0f;
        }
    }
}

/**
 * @brief Playback consumer: read ::MB_OUT_CH-wide frames (app/USB).
 *
 * Applies the same latency-bounding skip as ::mb_in_read.
 *
 * @param r       Ring.
 * @param dst     Destination interleaved ::MB_OUT_CH-channel buffer.
 * @param frames  Requested frame count.
 * @return Frames actually read (may be fewer than requested on underrun).
 */
static inline uint32_t mb_out_read(MBRing *r, float *dst, uint32_t frames) {
    uint64_t w = mb_load(&r->outWrite), rd = mb_load(&r->outRead);
    uint32_t avail = mb__avail(w, rd);
    if (avail > frames + MB_TARGET_FILL) {
        uint32_t drop = avail - (frames + MB_TARGET_FILL);
        rd += drop; avail -= drop;
    }
    if (frames > avail) frames = avail;
    mb__rd(r->out, MB_OUT_CH, rd, dst, frames);
    mb_store(&r->outRead, rd + frames);
    return frames;
}
/** @} */

/**
 * @name Non-destructive metering
 * Read-only peek at recent ring contents for level meters. These NEVER touch the
 * read/write counters, so a third observer (e.g. the menu-bar app) can compute
 * VU levels without disturbing the single-producer/single-consumer discipline —
 * the real consumer (@c coreaudiod) keeps its own read position.
 * @{
 */

/** @brief Frames a meter looks back from the write head (~21 ms at 48 kHz). */
#define MB_PEEK_FRAMES 1024u

/**
 * @brief Per-channel absolute peak over the last @p lookback frames behind a write head.
 *
 * Reads @p lookback frames ending at @p writeCounter (clamped to the buffer) and
 * writes the max absolute sample for each of @p nch channels into @p outPeak.
 * Does not read or modify any ring counter, so it is safe to call concurrently
 * with the producer and consumer (values may be momentarily torn — acceptable
 * for a meter). If nothing has been written yet, all peaks are 0.
 *
 * @param buf          Base of the ring's interleaved float array.
 * @param nch          Channels per frame.
 * @param writeCounter Producer's current monotonic write counter (frames).
 * @param lookback     Number of trailing frames to scan.
 * @param[out] outPeak Array of @p nch floats receiving per-channel abs-peak.
 */
static inline void mb_peek_levels(const float *buf, uint32_t nch, uint64_t writeCounter,
                                  uint32_t lookback, float *outPeak) {
    for (uint32_t c = 0; c < nch; c++) outPeak[c] = 0.0f;
    if (writeCounter == 0) return;
    if ((uint64_t)lookback > writeCounter) lookback = (uint32_t)writeCounter;
    if (lookback > MB_RING_FRAMES) lookback = MB_RING_FRAMES;
    uint64_t start = writeCounter - lookback;
    for (uint32_t f = 0; f < lookback; f++) {
        uint32_t idx = (uint32_t)((start + f) & MB_RING_MASK);
        const float *frame = buf + (size_t)idx * nch;
        for (uint32_t c = 0; c < nch; c++) {
            float v = frame[c]; if (v < 0.0f) v = -v;
            if (v > outPeak[c]) outPeak[c] = v;
        }
    }
}

/**
 * @brief Capture (input) per-channel peak levels for metering.
 * @param r            Ring (read-only use).
 * @param[out] outPeak Array of ::MB_IN_CH floats receiving per-channel abs-peak.
 */
static inline void mb_in_peek_levels(const MBRing *r, float *outPeak) {
    mb_peek_levels(r->in, MB_IN_CH, mb_load(&r->inWrite), MB_PEEK_FRAMES, outPeak);
}

/**
 * @brief Playback (output) per-channel peak levels for metering.
 * @param r            Ring (read-only use).
 * @param[out] outPeak Array of ::MB_OUT_CH floats receiving per-channel abs-peak.
 */
static inline void mb_out_peek_levels(const MBRing *r, float *outPeak) {
    mb_peek_levels(r->out, MB_OUT_CH, mb_load(&r->outWrite), MB_PEEK_FRAMES, outPeak);
}

/**
 * @brief Copy the engine-published live input meter levels (::MB_IN_CH values).
 *
 * These are live regardless of ring fill (see ::MBRing::inLevel), unlike
 * ::mb_in_peek_levels which reads buffer contents that freeze when the ring
 * saturates with no consumer.
 */
static inline void mb_read_in_meters(const MBRing *r, float *out) {
    for (uint32_t c = 0; c < MB_IN_CH; c++) out[c] = r->inLevel[c];
}
/** @brief Copy the engine-published live output meter levels (::MB_OUT_CH values). */
static inline void mb_read_out_meters(const MBRing *r, float *out) {
    for (uint32_t c = 0; c < MB_OUT_CH; c++) out[c] = r->outLevel[c];
}
/** @} */

#endif /* MB_AUDIO_RING_H */
