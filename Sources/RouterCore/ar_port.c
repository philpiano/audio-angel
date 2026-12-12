#include "ARPort.h"

#include <math.h>
#include <samplerate.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>

#define RLX memory_order_relaxed
#define ACQ memory_order_acquire
#define REL memory_order_release

#define MAX_CH 32

// How much spare audio the ring keeps on top of the two block sizes, to absorb
// callback timing jitter. It starts small and grows each time the port runs dry
// while its writer was still alive (i.e. jitter was larger than allowed for).
#define MARGIN_START_S 0.0015
#define MARGIN_STEP_S 0.0010
#define MARGIN_MAX_S 0.0200
// Frames the resampler holds back internally (half its filter, plus rounding).
#define SRC_RESERVE_FRAMES 64
// Cut the fill back if it runs this far over target (the reader stalled).
#define HIGH_EXTRA_S 0.050
// A writer silent for this long (or 1.5 blocks plus the jitter margin, if longer)
// has gone away; running dry then is not jitter.
#define WRITER_GONE_S 0.020

// Control loop. Fill error e is in seconds of audio; the loop steers the ratio
// by corr = KP*e + KI*integral(e). Closed loop: s^2 + KP s + KI = 0, critically
// damped at 0.25 rad/s, so it settles in ~20 s and ignores callback jitter.
// The fill is smoothed first (LP_TAU_S) for the same reason.
#define KP 0.5
#define KI 0.0625
#define LP_TAU_S 0.5
#define MAX_CORR 0.002 // ±2000 ppm: 3.5 cents, far beyond any real clock error

#define FADE_IN_S 0.003
#define DECLICK 0.94f // per-sample decay toward silence when audio stops

struct ar_port {
    int ch;
    double wr_rate, rd_rate, nominal;
    uint32_t wr_block, rd_block;
    uint64_t cap, mask; // in frames
    float *ring;        // cap * ch, interleaved
    float *out;         // AR_PORT_MAX_READ * ch, interleaved
    SRC_STATE *src;

    // Writer-owned (published to the reader through a sequence lock).
    _Atomic uint64_t w;
    _Atomic uint64_t w_time;
    _Atomic uint32_t seq;
    bool w_full;

    // Reader-owned.
    _Atomic uint64_t r;
    int state;
    double margin, target, high; // frames, writer domain
    double lp, integ, ratio;
    // Audio inside the resampler, in input frames: what it was fed minus what
    // its output used up. Part of the delay, so part of the fill level.
    double fed, used;
    uint32_t fade_pos, fade_len;
    float last[MAX_CH];

    // Statistics, written by either side, read by anyone.
    _Atomic uint64_t underruns, overruns, resyncs, primes;
    _Atomic uint64_t s_ratio, s_corr, s_fill, s_target, s_min_head; // doubles, as bits
    _Atomic int s_state;
};

static inline void st_d(_Atomic uint64_t *a, double v) {
    uint64_t u;
    memcpy(&u, &v, sizeof u);
    atomic_store_explicit(a, u, RLX);
}
static inline double ld_d(_Atomic uint64_t *a) {
    uint64_t u = atomic_load_explicit(a, RLX);
    double v;
    memcpy(&v, &u, sizeof v);
    return v;
}
static inline double xchg_d(_Atomic uint64_t *a, double nv) {
    uint64_t n, u;
    memcpy(&n, &nv, sizeof n);
    u = atomic_exchange_explicit(a, n, RLX);
    double v;
    memcpy(&v, &u, sizeof v);
    return v;
}

static void set_target(ar_port *p) {
    p->target = (double)p->wr_block + (double)p->rd_block * p->wr_rate / p->rd_rate
              + SRC_RESERVE_FRAMES + p->margin;
    const double extra = HIGH_EXTRA_S * p->wr_rate;
    p->high = p->target + (p->target > extra ? p->target : extra);
    st_d(&p->s_target, p->target / p->wr_rate * 1000.0);
}

ar_port *ar_port_create(int channels, double writer_rate, double reader_rate,
                        uint32_t writer_block, uint32_t reader_block) {
    if (channels < 1 || channels > MAX_CH) return NULL;
    if (!(writer_rate >= 8000.0 && writer_rate <= 768000.0)) return NULL;
    if (!(reader_rate >= 8000.0 && reader_rate <= 768000.0)) return NULL;
    if (writer_block < 1 || writer_block > 16384 || reader_block < 1 || reader_block > 16384) return NULL;

    ar_port *p = calloc(1, sizeof *p);
    if (!p) return NULL;
    p->ch = channels;
    p->wr_rate = writer_rate;
    p->rd_rate = reader_rate;
    p->nominal = reader_rate / writer_rate;
    p->ratio = p->nominal;
    p->wr_block = writer_block;
    p->rd_block = reader_block;
    p->margin = fmax(MARGIN_START_S * writer_rate, 32.0);
    set_target(p);

    // Room for the largest target, a reader stall up to the cut-back point, and slack.
    const double worst = (double)writer_block + (double)reader_block * writer_rate / reader_rate
                       + SRC_RESERVE_FRAMES + MARGIN_MAX_S * writer_rate;
    const double need = 2.0 * worst + HIGH_EXTRA_S * writer_rate + 4.0 * writer_block;
    uint64_t cap = 8192;
    while ((double)cap < need) cap <<= 1;
    p->cap = cap;
    p->mask = cap - 1;

    int err = 0;
    p->ring = calloc((size_t)(cap * (uint64_t)channels), sizeof(float));
    p->out = calloc((size_t)AR_PORT_MAX_READ * (size_t)channels, sizeof(float));
    p->src = src_new(SRC_SINC_FASTEST, channels, &err);
    if (!p->ring || !p->out || !p->src || err) {
        ar_port_destroy(p);
        return NULL;
    }
    p->fade_len = (uint32_t)(FADE_IN_S * reader_rate);
    if (p->fade_len < 1) p->fade_len = 1;
    p->state = AR_PORT_PRIMING;
    st_d(&p->s_ratio, p->ratio);
    st_d(&p->s_min_head, -1.0);
    return p;
}

void ar_port_destroy(ar_port *p) {
    if (!p) return;
    if (p->src) src_delete(p->src);
    free(p->ring);
    free(p->out);
    free(p);
}

int ar_port_channels(const ar_port *p) { return p ? p->ch : 0; }

// ---------------------------------------------------------------------------
// Writer

void ar_port_write(ar_port *p, const float *const *src, const uint32_t *stride, uint32_t frames, uint64_t now_ns) {
    if (!p) return;
    const uint64_t w = atomic_load_explicit(&p->w, RLX);
    const uint64_t r = atomic_load_explicit(&p->r, ACQ);
    const uint64_t used = w - r;
    const uint64_t room = used < p->cap ? p->cap - used : 0;
    uint32_t n = frames;
    if (n > room) {
        n = (uint32_t)room;
        if (!p->w_full) atomic_fetch_add_explicit(&p->overruns, 1, RLX);
        p->w_full = true;
    } else {
        p->w_full = false;
    }

    const int ch = p->ch;
    for (int c = 0; c < ch; c++) {
        const float *s = (src && src[c]) ? src[c] : NULL;
        const uint32_t st = (s && stride) ? stride[c] : 1;
        for (uint32_t k = 0; k < n; k++) {
            float x = s ? s[(size_t)k * st] : 0.0f;
            if (!(fabsf(x) <= 64.0f)) x = 0.0f; // NaN/Inf would poison the resampler for good
            p->ring[((w + k) & p->mask) * (uint64_t)ch + (uint64_t)c] = x;
        }
    }

    // Publish the new end and its timestamp as one consistent pair.
    const uint32_t s = atomic_load_explicit(&p->seq, RLX);
    atomic_store_explicit(&p->seq, s + 1, RLX);
    atomic_thread_fence(REL);
    atomic_store_explicit(&p->w, w + n, REL);
    atomic_store_explicit(&p->w_time, now_ns, RLX);
    atomic_store_explicit(&p->seq, s + 2, REL);
}

// ---------------------------------------------------------------------------
// Reader

static bool snapshot(ar_port *p, uint64_t *w, uint64_t *t) {
    for (int i = 0; i < 4; i++) {
        const uint32_t s1 = atomic_load_explicit(&p->seq, ACQ);
        if (s1 & 1u) continue;
        *w = atomic_load_explicit(&p->w, ACQ);
        *t = atomic_load_explicit(&p->w_time, RLX);
        atomic_thread_fence(ACQ);
        if (atomic_load_explicit(&p->seq, RLX) == s1) return true;
    }
    *w = atomic_load_explicit(&p->w, ACQ);
    *t = 0;
    return false;
}

void ar_port_restart(ar_port *p) {
    if (!p) return;
    // Forget everything queued so far (it may be stale by any amount), then wait
    // for fresh audio. The control loop keeps what it learned about the drift.
    uint64_t w, t;
    snapshot(p, &w, &t);
    atomic_store_explicit(&p->r, w, REL);
    p->state = AR_PORT_PRIMING;
    atomic_store_explicit(&p->s_state, AR_PORT_PRIMING, RLX);
}

// Drops buffered audio so the continuous fill comes back to target.
static uint64_t cut_to_target(ar_port *p, uint64_t w, uint64_t r, double fc) {
    double drop = fc - p->target;
    const double fill = (double)(w - r);
    if (drop > fill) drop = fill;
    if (drop > 0.0) r += (uint64_t)drop;
    src_reset(p->src);
    p->fed = p->used = 0.0;
    p->fade_pos = 0;
    p->lp = p->target;
    return r;
}

// Resamples `n` frames into p->out. Feeds the converter only what it needs, so
// the audio held inside it stays small and constant and the ring's fill level
// stays a true measure of the delay. Returns frames produced.
static uint32_t run_src(ar_port *p, uint64_t w, uint64_t *rp, uint32_t n) {
    uint64_t r = *rp;
    uint32_t produced = 0;
    for (int iter = 0; produced < n && iter < 32; iter++) {
        const uint64_t avail = w - r;
        if (avail == 0) break;
        double want = floor((double)(n - produced) / p->ratio);
        if (want < 1.0) want = 1.0;
        const uint64_t idx = r & p->mask;
        uint64_t give = (uint64_t)want;
        if (give > avail) give = avail;
        if (give > p->cap - idx) give = p->cap - idx;

        SRC_DATA d;
        memset(&d, 0, sizeof d);
        d.data_in = p->ring + idx * (uint64_t)p->ch;
        d.input_frames = (long)give;
        d.data_out = p->out + (size_t)produced * (size_t)p->ch;
        d.output_frames = (long)(n - produced);
        d.src_ratio = p->ratio;
        if (src_process(p->src, &d) != 0) break;
        r += (uint64_t)d.input_frames_used;
        produced += (uint32_t)d.output_frames_gen;
        p->fed += (double)d.input_frames_used;
        p->used += (double)d.output_frames_gen / p->ratio;
        if (d.input_frames_used == 0 && d.output_frames_gen == 0) break;
    }
    *rp = r;
    return produced;
}

static bool read_chunk(ar_port *p, float *const *dst, const uint32_t *stride, uint32_t off, uint32_t n,
                       uint64_t now_ns) {
    const int ch = p->ch;
    uint64_t w, t;
    const bool timed = snapshot(p, &w, &t);
    uint64_t r = atomic_load_explicit(&p->r, RLX);

    // The ring fills in bursts, one writer block at a time. Adding the audio the
    // writer has captured since its last block gives a fill level that moves
    // smoothly, without the saw-tooth, so the loop sees only the real drift.
    // If the writer's latest block is stamped after our own cycle (we ran late),
    // the difference counts the other way: that audio is ahead of us.
    double fc = (double)(w - r);
    if (p->state == AR_PORT_RUNNING) fc += p->fed - p->used;
    double since = -1.0;
    if (timed && t != 0) {
        since = now_ns >= t ? (double)(now_ns - t) * 1e-9 : -(double)(t - now_ns) * 1e-9;
        double el = since;
        const double cap_el = 1.5 * (double)p->wr_block / p->wr_rate;
        if (el > cap_el) el = cap_el;
        if (el < -cap_el) el = -cap_el;
        fc += el * p->wr_rate;
    }
    // Later than a block plus all the jitter we allow for (and never less than
    // WRITER_GONE_S): the writer has stopped (unplugged, stalled), which says
    // nothing about drift or jitter. A writer's normal gap is one block, which at
    // 1024 frames is longer than WRITER_GONE_S, so that can only be a floor.
    const double late_s = 1.5 * (double)p->wr_block / p->wr_rate + p->margin / p->wr_rate;
    const bool writer_alive = since > -1.0 && since <= fmax(late_s, WRITER_GONE_S);
    const double dt = (double)n / p->rd_rate;

    uint32_t produced = 0;
    bool fading = false;
    if (p->state == AR_PORT_PRIMING) {
        if (fc >= p->target) {
            r = cut_to_target(p, w, r, fc);
            fc = p->target;
            p->state = AR_PORT_RUNNING;
            atomic_fetch_add_explicit(&p->primes, 1, RLX);
        }
    } else if (fc > p->high) {
        r = cut_to_target(p, w, r, fc);
        fc = p->target;
        atomic_fetch_add_explicit(&p->resyncs, 1, RLX);
    }

    if (p->state == AR_PORT_RUNNING) {
        // PI loop: too full -> read faster (lower ratio), too empty -> slower.
        // While the writer is silent the fill only says it is gone, nothing about
        // drift: hold the ratio, so it resumes exactly where it was.
        if (writer_alive) {
            p->lp += (1.0 - exp(-dt / LP_TAU_S)) * (fc - p->lp);
            const double e = (p->lp - p->target) / p->wr_rate;
            double corr = KP * e + p->integ;
            if (fabs(corr) < MAX_CORR) p->integ += KI * e * dt; // no wind-up while saturated
            if (corr > MAX_CORR) corr = MAX_CORR;
            if (corr < -MAX_CORR) corr = -MAX_CORR;
            p->ratio = p->nominal * (1.0 - corr);
            st_d(&p->s_corr, corr * 1e6);
        }

        fading = p->fade_pos < p->fade_len;
        produced = run_src(p, w, &r, n);
        if (produced < n) {
            atomic_fetch_add_explicit(&p->underruns, 1, RLX);
            // Ran dry while the writer was alive: the jitter was bigger than
            // allowed for, so allow more from now on. A writer that has gone away
            // (unplugged, stalled) says nothing about jitter.
            if (writer_alive && p->margin < MARGIN_MAX_S * p->wr_rate) {
                p->margin += MARGIN_STEP_S * p->wr_rate;
                if (p->margin > MARGIN_MAX_S * p->wr_rate) p->margin = MARGIN_MAX_S * p->wr_rate;
                set_target(p);
            }
            p->state = AR_PORT_PRIMING;
        }
    }
    atomic_store_explicit(&p->r, r, REL);

    // Copy out: resampled audio (faded in after a start), then a quick decay to
    // silence for anything we don't have, so a gap never clicks.
    for (uint32_t k = 0; k < produced; k++) {
        float g = 1.0f;
        if (p->fade_pos < p->fade_len) g = (float)p->fade_pos++ / (float)p->fade_len;
        for (int c = 0; c < ch; c++) {
            const float v = p->out[(size_t)k * (size_t)ch + (size_t)c] * g;
            p->last[c] = v;
            if (dst && dst[c]) dst[c][(size_t)(off + k) * (stride ? stride[c] : 1)] = v;
        }
    }
    for (uint32_t k = produced; k < n; k++) {
        for (int c = 0; c < ch; c++) {
            p->last[c] *= DECLICK;
            if (fabsf(p->last[c]) < 1e-9f) p->last[c] = 0.0f;
            if (dst && dst[c]) dst[c][(size_t)(off + k) * (stride ? stride[c] : 1)] = p->last[c];
        }
    }

    // Statistics.
    st_d(&p->s_ratio, p->ratio);
    st_d(&p->s_fill, (p->state == AR_PORT_RUNNING ? p->lp : fc) / p->wr_rate * 1000.0);
    atomic_store_explicit(&p->s_state, p->state, RLX);
    if (p->state == AR_PORT_RUNNING) {
        const double head = (double)(w - r) / p->wr_rate * 1000.0;
        const double cur = ld_d(&p->s_min_head);
        if (cur < 0.0 || head < cur) st_d(&p->s_min_head, head);
    }
    return produced == n && !fading;
}

bool ar_port_read(ar_port *p, float *const *dst, const uint32_t *stride, uint32_t frames, uint64_t now_ns) {
    if (!p) return false;
    bool all = true;
    for (uint32_t done = 0; done < frames;) {
        const uint32_t n = frames - done < AR_PORT_MAX_READ ? frames - done : AR_PORT_MAX_READ;
        all = read_chunk(p, dst, stride, done, n, now_ns) && all;
        done += n;
    }
    return all;
}

static void stats(ar_port *p, ar_port_stats *o, bool take);

void ar_port_take_stats(ar_port *p, ar_port_stats *o) { stats(p, o, true); }
void ar_port_peek_stats(ar_port *p, ar_port_stats *o) { stats(p, o, false); }

static void stats(ar_port *p, ar_port_stats *o, bool take) {
    memset(o, 0, sizeof *o);
    if (!p) return;
    o->underruns = atomic_load_explicit(&p->underruns, RLX);
    o->overruns = atomic_load_explicit(&p->overruns, RLX);
    o->resyncs = atomic_load_explicit(&p->resyncs, RLX);
    o->primes = atomic_load_explicit(&p->primes, RLX);
    o->ratio = ld_d(&p->s_ratio);
    o->nominal_ratio = p->nominal;
    o->correction_ppm = ld_d(&p->s_corr);
    o->fill_ms = ld_d(&p->s_fill);
    o->target_ms = ld_d(&p->s_target);
    o->min_headroom_ms = take ? xchg_d(&p->s_min_head, -1.0) : ld_d(&p->s_min_head);
    o->state = atomic_load_explicit(&p->s_state, RLX);
}
