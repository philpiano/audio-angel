#if !defined(__APPLE__) && !defined(_POSIX_C_SOURCE)
#define _POSIX_C_SOURCE 200809L // clock_gettime, nanosleep
#endif

#include "router_internal.h"

#include <math.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#ifdef __APPLE__
#include <mach/mach_time.h>
#endif

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif
#ifndef M_SQRT1_2
#define M_SQRT1_2 0.70710678118654752440
#endif

// Time constant for gain changes and effect switches. Long enough to never
// click, short enough that a mute feels instant.
#define AR_SMOOTH_SECONDS 0.010f
#define AR_MAX_GAIN 16.0f
// Anything louder than this on an input is garbage (or NaN/Inf) and is dropped.
#define AR_INPUT_SANITY 64.0f
// The output safety clipper is transparent below this level and soft above it.
#define AR_CLIP_KNEE 0.95f

// Channel-strip effects. Deliberately fixed, conventional settings.
#define AR_LOWCUT_HZ 80.0            // the standard mixing-desk low-cut
#define AR_COMP_THRESHOLD_DB (-24.0f)
#define AR_COMP_RATIO 2.0f
#define AR_COMP_KNEE_DB 10.0f
#define AR_COMP_ATTACK_S 0.010f
#define AR_COMP_RELEASE_S 0.150f
#define AR_COMP_MAKEUP_DB 2.0f       // normal speech nets out near 0 dB
#define AR_LIMIT_CEILING 0.8912509f  // -1 dBFS
#define AR_LIMIT_RELEASE_S 0.100f

// A device that hasn't called back for this long has stalled. For the master
// this is when another device takes over the mix.
#define AR_STALL_NS 50000000ull
// A master that has never called back yet gets this long to start.
#define AR_START_GRACE_NS 1000000000ull

#define RLX memory_order_relaxed

static inline float ldf(_Atomic float *p) { return atomic_load_explicit(p, RLX); }
static inline void stf(_Atomic float *p, float v) { atomic_store_explicit(p, v, RLX); }

static inline float clean_gain(float g) {
    if (!(g > 0.0f)) return 0.0f; // NaN, negative and absurd gains all become something safe
    return g > AR_MAX_GAIN ? AR_MAX_GAIN : g;
}

static inline bool valid_in(int i) { return i >= 0 && i < AR_MAX_INPUTS; }
static inline bool valid_out(int o) { return o >= 0 && o < AR_MAX_OUTPUTS; }
static inline bool valid_ch(int c) { return c >= 0 && c < AR_MAX_SLOT_CHANNELS; }
static inline bool valid_dev(int d) { return d >= 0 && d < AR_MAX_DEVICES; }

// ---------------------------------------------------------------------------
// Clock

#ifdef __APPLE__
static mach_timebase_info_data_t timebase;
static void init_timebase(void) {
    if (timebase.denom == 0) mach_timebase_info(&timebase);
}
uint64_t ar_host_ticks(void) { return mach_absolute_time(); }
uint64_t ar_ticks_to_ns(uint64_t t) {
    init_timebase();
    return (uint64_t)((unsigned __int128)t * timebase.numer / timebase.denom);
}
uint64_t ar_ns_to_ticks(uint64_t ns) {
    init_timebase();
    return (uint64_t)((unsigned __int128)ns * timebase.denom / timebase.numer);
}
#else
static void init_timebase(void) {}
uint64_t ar_host_ticks(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}
uint64_t ar_ticks_to_ns(uint64_t t) { return t; }
uint64_t ar_ns_to_ticks(uint64_t ns) { return ns; }
#endif
uint64_t ar_host_now_ns(void) { return ar_ticks_to_ns(ar_host_ticks()); }
void ar_sleep_ms(int ms) {
    struct timespec ts = { ms / 1000, (long)(ms % 1000) * 1000000L };
    nanosleep(&ts, NULL);
}

// ---------------------------------------------------------------------------
// Lifecycle

static void update_coefficients(ar_engine *e) {
    const double fs = e->sample_rate;
    // RBJ cookbook high-pass, Q = 1/sqrt(2) (Butterworth).
    const double w0 = 2.0 * M_PI * AR_LOWCUT_HZ / fs;
    const double cw = cos(w0), alpha = sin(w0) * M_SQRT1_2;
    const double a0 = 1.0 + alpha;
    e->hp_b0 = (1.0 + cw) / 2.0 / a0;
    e->hp_b1 = -(1.0 + cw) / a0;
    e->hp_b2 = e->hp_b0;
    e->hp_a1 = -2.0 * cw / a0;
    e->hp_a2 = (1.0 - alpha) / a0;
    e->comp_attack = 1.0f - expf(-1.0f / (AR_COMP_ATTACK_S * (float)fs));
    e->comp_release = 1.0f - expf(-1.0f / (AR_COMP_RELEASE_S * (float)fs));
    e->limit_release = expf(-1.0f / (AR_LIMIT_RELEASE_S * (float)fs));
}

ar_engine *ar_engine_create(void) {
    init_timebase();
    ar_engine *e = calloc(1, sizeof *e);
    if (!e) return NULL;
    e->sample_rate = 48000.0f;
    update_coefficients(e);
    for (int i = 0; i < AR_MAX_INPUTS; i++) {
        atomic_init(&e->in_gain[i], 1.0f);
        atomic_init(&e->in_mute[i], false);
        atomic_init(&e->fx_flags[i], 0u);
        atomic_init(&e->limit_gr[i], 0.0f);
        atomic_init(&e->comp_gr[i], 0.0f);
        atomic_init(&e->in_max_zero_run[i], 0u);
        for (int o = 0; o < AR_MAX_OUTPUTS; o++) atomic_init(&e->route[i][o], 0.0f);
        for (int c = 0; c < AR_MAX_SLOT_CHANNELS; c++) atomic_init(&e->in_peak[i][c], 0.0f);
    }
    for (int o = 0; o < AR_MAX_OUTPUTS; o++) {
        atomic_init(&e->out_gain[o], 1.0f);
        atomic_init(&e->out_mute[o], false);
        atomic_init(&e->out_max_zero_run[o], 0u);
        for (int c = 0; c < AR_MAX_SLOT_CHANNELS; c++) atomic_init(&e->out_peak[o][c], 0.0f);
    }
    for (int d = 0; d < AR_MAX_DEVICES; d++) {
        ar_dev *dv = &e->dev[d];
        dv->e = e;
        dv->index = d;
        atomic_init(&dv->active, false);
        atomic_init(&dv->eligible, false);
        atomic_init(&dv->rank, d);
        atomic_init(&dv->last_ns, 0);
        atomic_init(&dv->started_ns, 0);
        atomic_init(&dv->callbacks, 0);
        atomic_init(&dv->stalls, 0);
        atomic_init(&dv->max_gap_ns, 0);
        atomic_init(&dv->ev_w, 0u);
        atomic_init(&dv->ev_r, 0u);
    }
    atomic_init(&e->master, -1);
    atomic_init(&e->epoch, 0u);
    atomic_init(&e->switches, 0);
    atomic_init(&e->in_mix, false);
    atomic_init(&e->mixes, 0);
    atomic_init(&e->clip_events, 0);
    atomic_init(&e->last_cb_time, 0);
    atomic_init(&e->first_cb_time, 0);
    atomic_init(&e->max_cb_interval, 0);
    atomic_init(&e->max_process_time, 0);
    atomic_init(&e->missing_buffers, 0);
    atomic_init(&e->running, false);
    ar_engine_clear_topology(e);
    return e;
}

static void free_ports(ar_dev *dv) {
    ar_port_destroy(dv->in_port);
    ar_port_destroy(dv->out_port);
    dv->in_port = dv->out_port = NULL;
}

void ar_engine_destroy(ar_engine *e) {
    if (!e) return;
    ar_engine_stop(e);
    for (int d = 0; d < AR_MAX_DEVICES; d++) free_ports(&e->dev[d]);
    free(e);
}

// ---------------------------------------------------------------------------
// Topology

bool ar_engine_clear_topology(ar_engine *e) {
    if (atomic_load(&e->running)) return false;
    for (int i = 0; i < AR_MAX_INPUTS; i++) e->in_map[i] = (ar_map){ 0, { { -1, -1 }, { -1, -1 } }, { -1, -1 } };
    for (int o = 0; o < AR_MAX_OUTPUTS; o++) e->out_map[o] = (ar_map){ 0, { { -1, -1 }, { -1, -1 } }, { -1, -1 } };
    for (int d = 0; d < AR_MAX_DEVICES; d++) {
        ar_dev *dv = &e->dev[d];
        free_ports(dv);
        dv->declared = false;
        dv->id = kAudioObjectUnknown;
        dv->rate = 0.0;
        dv->block = 0;
        dv->n_in = dv->n_out = 0;
        atomic_store(&dv->active, false);
        atomic_store(&dv->eligible, false);
    }
    // Start every gain from silence so a new topology fades in, and give the
    // effects fresh state.
    memset(e->cur_in, 0, sizeof e->cur_in);
    memset(e->cur_route, 0, sizeof e->cur_route);
    memset(e->fx, 0, sizeof e->fx);
    for (int i = 0; i < AR_MAX_INPUTS; i++)
        for (int c = 0; c < AR_MAX_SLOT_CHANNELS; c++) stf(&e->in_peak[i][c], 0.0f);
    for (int o = 0; o < AR_MAX_OUTPUTS; o++)
        for (int c = 0; c < AR_MAX_SLOT_CHANNELS; c++) stf(&e->out_peak[o][c], 0.0f);
    atomic_store(&e->master, -1);
    e->prepared = false;
    return true;
}

bool ar_engine_set_device(ar_engine *e, int dev, AudioObjectID id, double rate, uint32_t block, int rank) {
    if (atomic_load(&e->running) || !valid_dev(dev)) return false;
    ar_dev *dv = &e->dev[dev];
    dv->declared = true;
    dv->id = id;
    dv->rate = (rate >= 8000.0 && rate <= 768000.0) ? rate : 0.0;
    dv->block = block;
    atomic_store(&dv->rank, rank);
    e->prepared = false;
    return true;
}

static bool set_map(ar_engine *e, ar_map *m, int n, int d0, int c0, int d1, int c1) {
    if (atomic_load(&e->running)) return false;
    m->n = (n == 1 || n == 2) ? n : 0;
    m->c[0] = (ar_ref){ d0, c0 };
    m->c[1] = (ar_ref){ d1, c1 };
    if (m->n >= 1 && (!valid_dev(d0) || c0 < 0)) m->n = 0;
    if (m->n == 2 && (!valid_dev(d1) || c1 < 0)) m->n = 0;
    m->row[0] = m->row[1] = -1;
    e->prepared = false;
    return true;
}

bool ar_engine_set_input_map(ar_engine *e, int slot, int n, int d0, int c0, int d1, int c1) {
    return valid_in(slot) && set_map(e, &e->in_map[slot], n, d0, c0, d1, c1);
}

bool ar_engine_set_output_map(ar_engine *e, int slot, int n, int d0, int c0, int d1, int c1) {
    return valid_out(slot) && set_map(e, &e->out_map[slot], n, d0, c0, d1, c1);
}

bool ar_engine_set_sample_rate(ar_engine *e, double sr) {
    if (atomic_load(&e->running) || !(sr >= 8000.0 && sr <= 768000.0)) return false;
    e->sample_rate = (float)sr;
    update_coefficients(e);
    e->prepared = false;
    return true;
}

static bool present(const ar_dev *dv) { return dv->declared && dv->rate > 0.0 && dv->block > 0; }

static int row_for(ar_engine *e, ar_dev *dv, bool input, int ch) {
    int *n = input ? &dv->n_in : &dv->n_out;
    int32_t *chs = input ? dv->in_ch : dv->out_ch, *rows = input ? dv->in_row : dv->out_row;
    for (int k = 0; k < *n; k++)
        if (chs[k] == ch) return rows[k];
    int *count = input ? &e->n_in_rows : &e->n_out_rows;
    if (*count >= AR_ROWS) return -1;
    chs[*n] = ch;
    rows[*n] = (*count)++;
    (*n)++;
    return rows[*n - 1];
}

// Builds (or rebuilds) one device's ports for its current rate and block.
static bool build_ports(ar_engine *e, ar_dev *dv) {
    free_ports(dv);
    if (!present(dv)) return true;
    const double mix = e->sample_rate;
    if (dv->n_in > 0) dv->in_port = ar_port_create(dv->n_in, dv->rate, mix, dv->block, e->mix_block);
    if (dv->n_out > 0) dv->out_port = ar_port_create(dv->n_out, mix, dv->rate, e->mix_block, dv->block);
    return (dv->n_in == 0 || dv->in_port) && (dv->n_out == 0 || dv->out_port);
}

static bool can_lead(const ar_dev *dv, float mix_rate) {
    return present(dv) && fabs(dv->rate - (double)mix_rate) < 0.5;
}

// The best device to run the mix, skipping `exclude`. With `need_alive`, only
// devices that have called back recently count.
static int best_master(ar_engine *e, int exclude, bool need_alive, uint64_t now) {
    int best = -1, best_rank = 0;
    for (int d = 0; d < AR_MAX_DEVICES; d++) {
        ar_dev *dv = &e->dev[d];
        if (d == exclude || !atomic_load(&dv->active) || !atomic_load(&dv->eligible)) continue;
        if (need_alive) {
            const uint64_t last = atomic_load(&dv->last_ns);
            if (last == 0 || (now > last && now - last > AR_STALL_NS)) continue;
        }
        const int r = atomic_load(&dv->rank);
        if (best < 0 || r < best_rank) { best = d; best_rank = r; }
    }
    return best;
}

bool ar_engine_prepare(ar_engine *e) {
    if (atomic_load(&e->running)) return false;
    e->n_in_rows = e->n_out_rows = 0;
    for (int d = 0; d < AR_MAX_DEVICES; d++) e->dev[d].n_in = e->dev[d].n_out = 0;
    for (int i = 0; i < AR_MAX_INPUTS; i++) {
        ar_map *m = &e->in_map[i];
        for (int c = 0; c < m->n; c++)
            m->row[c] = e->dev[m->c[c].dev].declared ? row_for(e, &e->dev[m->c[c].dev], true, m->c[c].ch) : -1;
    }
    for (int o = 0; o < AR_MAX_OUTPUTS; o++) {
        ar_map *m = &e->out_map[o];
        for (int c = 0; c < m->n; c++)
            m->row[c] = e->dev[m->c[c].dev].declared ? row_for(e, &e->dev[m->c[c].dev], false, m->c[c].ch) : -1;
    }

    // Ports are sized for the largest block any possible master uses.
    e->mix_block = 64;
    for (int d = 0; d < AR_MAX_DEVICES; d++)
        if (can_lead(&e->dev[d], e->sample_rate) && e->dev[d].block > e->mix_block) e->mix_block = e->dev[d].block;

    bool ok = true;
    for (int d = 0; d < AR_MAX_DEVICES; d++) {
        ar_dev *dv = &e->dev[d];
        ok = build_ports(e, dv) && ok;
        atomic_store(&dv->eligible, can_lead(dv, e->sample_rate));
        atomic_store(&dv->active, present(dv));
        atomic_store(&dv->last_ns, 0);
        atomic_store(&dv->started_ns, 0);
        atomic_store(&dv->max_gap_ns, 0);
        dv->prev_ns = 0;
        dv->out_epoch_seen = 0;
    }
    atomic_store(&e->epoch, 0u);
    e->in_epoch_seen = 0;
    e->mix_prev_ns = 0;
    atomic_store(&e->switches, 0);
    atomic_store(&e->master, best_master(e, -1, false, 0));
    e->prepared = ok;
    return ok;
}

// ---------------------------------------------------------------------------
// Parameters

void ar_engine_set_route(ar_engine *e, int in, int out, float g) {
    if (valid_in(in) && valid_out(out)) stf(&e->route[in][out], clean_gain(g));
}
void ar_engine_set_input_gain(ar_engine *e, int in, float g) {
    if (valid_in(in)) stf(&e->in_gain[in], clean_gain(g));
}
void ar_engine_set_input_mute(ar_engine *e, int in, bool m) {
    if (valid_in(in)) atomic_store_explicit(&e->in_mute[in], m, RLX);
}
void ar_engine_set_input_effects(ar_engine *e, int in, uint32_t flags) {
    if (valid_in(in)) atomic_store_explicit(&e->fx_flags[in], flags, RLX);
}
void ar_engine_set_output_gain(ar_engine *e, int out, float g) {
    if (valid_out(out)) stf(&e->out_gain[out], clean_gain(g));
}
void ar_engine_set_output_mute(ar_engine *e, int out, bool m) {
    if (valid_out(out)) atomic_store_explicit(&e->out_mute[out], m, RLX);
}
void ar_engine_set_device_rank(ar_engine *e, int dev, int rank) {
    if (valid_dev(dev)) atomic_store(&e->dev[dev].rank, rank);
}

// ---------------------------------------------------------------------------
// Meters and diagnostics

float ar_engine_take_input_peak(ar_engine *e, int in, int ch) {
    if (!valid_in(in) || !valid_ch(ch)) return 0.0f;
    return atomic_exchange_explicit(&e->in_peak[in][ch], 0.0f, RLX);
}
float ar_engine_take_output_peak(ar_engine *e, int out, int ch) {
    if (!valid_out(out) || !valid_ch(ch)) return 0.0f;
    return atomic_exchange_explicit(&e->out_peak[out][ch], 0.0f, RLX);
}
float ar_engine_take_input_reduction(ar_engine *e, int in, uint32_t effect) {
    if (!valid_in(in)) return 0.0f;
    if (effect == AR_FX_LIMITER) return atomic_exchange_explicit(&e->limit_gr[in], 0.0f, RLX);
    if (effect == AR_FX_COMPRESSOR) return atomic_exchange_explicit(&e->comp_gr[in], 0.0f, RLX);
    return 0.0f;
}
uint64_t ar_engine_callback_count(ar_engine *e) { return atomic_load_explicit(&e->mixes, RLX); }
uint64_t ar_engine_clip_count(ar_engine *e) { return atomic_load_explicit(&e->clip_events, RLX); }

uint64_t ar_engine_last_callback_time(ar_engine *e) { return atomic_load_explicit(&e->last_cb_time, RLX); }
uint64_t ar_engine_first_callback_time(ar_engine *e) { return atomic_load_explicit(&e->first_cb_time, RLX); }
uint64_t ar_engine_take_max_callback_interval(ar_engine *e) { return atomic_exchange_explicit(&e->max_cb_interval, 0, RLX); }
uint64_t ar_engine_take_max_process_time(ar_engine *e) { return atomic_exchange_explicit(&e->max_process_time, 0, RLX); }
uint64_t ar_engine_missing_buffer_count(ar_engine *e) { return atomic_load_explicit(&e->missing_buffers, RLX); }

uint32_t ar_engine_take_input_zero_run(ar_engine *e, int in) {
    return valid_in(in) ? atomic_exchange_explicit(&e->in_max_zero_run[in], 0u, RLX) : 0u;
}
uint32_t ar_engine_take_output_zero_run(ar_engine *e, int out) {
    return valid_out(out) ? atomic_exchange_explicit(&e->out_max_zero_run[out], 0u, RLX) : 0u;
}

int ar_engine_master(ar_engine *e) { return atomic_load(&e->master); }
uint64_t ar_engine_master_switches(ar_engine *e) { return atomic_load(&e->switches); }

double ar_engine_device_ms_since_callback(ar_engine *e, int dev) {
    if (!valid_dev(dev)) return -1.0;
    const uint64_t last = atomic_load(&e->dev[dev].last_ns), now = ar_host_now_ns();
    return last == 0 ? -1.0 : (now > last ? (double)(now - last) / 1e6 : 0.0);
}

static void device_stats(ar_engine *e, int dev, ar_device_stats *o, bool take) {
    memset(o, 0, sizeof *o);
    if (!valid_dev(dev)) return;
    ar_dev *dv = &e->dev[dev];
    o->present = atomic_load(&dv->active);
    o->is_master = atomic_load(&e->master) == dev;
    o->can_be_master = atomic_load(&dv->eligible);
    o->callbacks = atomic_load(&dv->callbacks);
    o->stalls = atomic_load(&dv->stalls);
    o->max_gap_ms = (double)(take ? atomic_exchange(&dv->max_gap_ns, 0) : atomic_load(&dv->max_gap_ns)) / 1e6;
    o->ms_since_callback = ar_engine_device_ms_since_callback(e, dev);
    // Port pointers change in attach and prepare, so stats must be read on the
    // same thread that calls those (the app's engine queue), never concurrently.
    o->has_input = dv->in_port != NULL;
    o->has_output = dv->out_port != NULL;
    if (dv->in_port) (take ? ar_port_take_stats : ar_port_peek_stats)(dv->in_port, &o->input);
    if (dv->out_port) (take ? ar_port_take_stats : ar_port_peek_stats)(dv->out_port, &o->output);
}

void ar_engine_take_device_stats(ar_engine *e, int dev, ar_device_stats *o) { device_stats(e, dev, o, true); }
void ar_engine_peek_device_stats(ar_engine *e, int dev, ar_device_stats *o) { device_stats(e, dev, o, false); }

// Each device's audio thread is the only writer of its own queue.
static void push_event(ar_dev *dv, uint32_t kind, int from, int to, double ms, uint64_t t) {
    const uint32_t w = atomic_load_explicit(&dv->ev_w, RLX);
    const uint32_t r = atomic_load_explicit(&dv->ev_r, memory_order_acquire);
    if (w - r >= AR_EVENT_QUEUE) return; // full: the log will see it in the counters
    dv->ev[w % AR_EVENT_QUEUE] = (ar_event){ kind, from, to, ms, t };
    atomic_store_explicit(&dv->ev_w, w + 1, memory_order_release);
}

bool ar_engine_pop_event(ar_engine *e, ar_event *out) {
    for (int d = 0; d < AR_MAX_DEVICES; d++) {
        ar_dev *dv = &e->dev[d];
        const uint32_t r = atomic_load_explicit(&dv->ev_r, RLX);
        if (r == atomic_load_explicit(&dv->ev_w, memory_order_acquire)) continue;
        *out = dv->ev[r % AR_EVENT_QUEUE];
        atomic_store_explicit(&dv->ev_r, r + 1, memory_order_release);
        return true;
    }
    return false;
}

static inline void raise_u64(_Atomic uint64_t *p, uint64_t v) {
    if (v > atomic_load_explicit(p, RLX)) atomic_store_explicit(p, v, RLX);
}

static inline void track_zero_run(uint32_t *run, _Atomic uint32_t *max, bool silent, uint32_t n) {
    *run = silent ? (*run > UINT32_MAX - n ? UINT32_MAX : *run + n) : 0u;
    if (*run > atomic_load_explicit(max, RLX)) atomic_store_explicit(max, *run, RLX);
}

static inline void raise_peak(_Atomic float *p, float v) {
    if (v > ldf(p)) stf(p, v);
}

// ---------------------------------------------------------------------------
// Buffers

static inline uint32_t buf_frames(const AudioBuffer *b) {
    if (!b->mData || b->mNumberChannels == 0) return 0;
    return b->mDataByteSize / (uint32_t)(sizeof(float) * b->mNumberChannels);
}

static uint32_t list_frames(const AudioBufferList *l) {
    uint32_t f = 0;
    if (!l) return 0;
    for (UInt32 i = 0; i < l->mNumberBuffers; i++) {
        const uint32_t n = buf_frames(&l->mBuffers[i]);
        if (n > f) f = n;
    }
    return f;
}

// Finds device channel `ch` (counted across all streams) in a buffer list.
static bool locate(const AudioBufferList *l, int ch, float **ptr, uint32_t *stride, uint32_t *frames) {
    if (!l || ch < 0) return false;
    for (UInt32 b = 0; b < l->mNumberBuffers; b++) {
        const AudioBuffer *ab = &l->mBuffers[b];
        if ((UInt32)ch < ab->mNumberChannels) {
            if (!ab->mData) return false;
            *ptr = (float *)ab->mData + ch;
            *stride = ab->mNumberChannels;
            *frames = buf_frames(ab);
            return true;
        }
        ch -= (int)ab->mNumberChannels;
    }
    return false;
}

static inline float smooth_toward(float cur, float target, float coef) {
    float next = cur + (target - cur) * coef;
    if (fabsf(target - next) < 1e-5f) next = target;
    return next;
}

// ---------------------------------------------------------------------------
// The mix

// Copies one input slot out of the staging rows, dropping garbage samples, and
// tracks runs of exact digital silence.
static void gather_input(ar_engine *e, int i, uint32_t off, uint32_t n) {
    const ar_map *m = &e->in_map[i];
    bool silent = true;
    for (int c = 0; c < m->n; c++) {
        float *dst = e->in_buf[i][c];
        if (m->row[c] < 0) {
            memset(dst, 0, n * sizeof(float));
            continue;
        }
        const float *src = e->in_stage[m->row[c]] + off;
        for (uint32_t k = 0; k < n; k++) {
            float x = src[k];
            if (!(fabsf(x) <= AR_INPUT_SANITY)) x = 0.0f; // also catches NaN/Inf
            if (x != 0.0f) silent = false;
            dst[k] = x;
        }
    }
    track_zero_run(&e->in_zero_run[i], &e->in_max_zero_run[i], silent, n);
}

// Compressor static curve: gain change in dB for a level in dB (soft knee).
static inline float comp_curve_db(float level_db) {
    const float over = level_db - AR_COMP_THRESHOLD_DB;
    const float slope = 1.0f / AR_COMP_RATIO - 1.0f;
    if (2.0f * over < -AR_COMP_KNEE_DB) return 0.0f;
    if (2.0f * fabsf(over) <= AR_COMP_KNEE_DB) {
        const float t = over + AR_COMP_KNEE_DB / 2.0f;
        return slope * t * t / (2.0f * AR_COMP_KNEE_DB);
    }
    return slope * over;
}

static inline void settle(double *z) {
    if (!isfinite(*z) || fabs(*z) < 1e-25) *z = 0.0;
}

// The channel strip: low-cut -> compressor -> fader -> limiter, in place on in_buf.
// Every effect runs all the time and is crossfaded in or out, so switching one
// never clicks and its state is always warm.
static void process_strip(ar_engine *e, int i, uint32_t n, float g0, float g1, float coef) {
    const int nc = e->in_map[i].n;
    ar_fx *s = &e->fx[i];
    const uint32_t flags = atomic_load_explicit(&e->fx_flags[i], RLX);

    const float h0 = s->mix_lowcut, c0 = s->mix_comp, l0 = s->mix_limit;
    const float h1 = smooth_toward(h0, (flags & AR_FX_LOWCUT) ? 1.0f : 0.0f, coef);
    const float c1 = smooth_toward(c0, (flags & AR_FX_COMPRESSOR) ? 1.0f : 0.0f, coef);
    const float l1 = smooth_toward(l0, (flags & AR_FX_LIMITER) ? 1.0f : 0.0f, coef);
    s->mix_lowcut = h1; s->mix_comp = c1; s->mix_limit = l1;

    const float inv = 1.0f / (float)n;
    const float dg = (g1 - g0) * inv, dh = (h1 - h0) * inv, dc = (c1 - c0) * inv, dl = (l1 - l0) * inv;
    float g = g0, h = h0, cm = c0, lm = l0;

    const double b0 = e->hp_b0, b1 = e->hp_b1, b2 = e->hp_b2, a1 = e->hp_a1, a2 = e->hp_a2;
    float comp_env = s->comp_env, lim_env = s->lim_env;
    float peak[AR_MAX_SLOT_CHANNELS] = { 0.0f, 0.0f };
    float most_comp = 0.0f, least_lim = 1.0f;

    for (uint32_t k = 0; k < n; k++) {
        g += dg; h += dh; cm += dc; lm += dl;
        float x[AR_MAX_SLOT_CHANNELS];
        float power = 0.0f;

        for (int c = 0; c < nc; c++) {
            const double in = e->in_buf[i][c][k];
            const double y = b0 * in + s->z1[c];
            s->z1[c] = b1 * in - a1 * y + s->z2[c];
            s->z2[c] = b2 * in - a2 * y;
            const float v = (float)in + h * ((float)y - (float)in);
            x[c] = v;
            power += v * v;
        }
        power /= (float)nc;

        comp_env += ((power > comp_env) ? e->comp_attack : e->comp_release) * (power - comp_env);
        float gain = g;
        if (cm > 0.0f) {
            const float curve = comp_curve_db(10.0f * log10f(comp_env + 1e-12f));
            if (-curve > most_comp) most_comp = -curve;
            const float gc = expf((curve + AR_COMP_MAKEUP_DB) * 0.11512925f); // dB -> linear
            gain *= 1.0f + cm * (gc - 1.0f);
        }

        float pk = 0.0f;
        for (int c = 0; c < nc; c++) {
            x[c] *= gain;
            const float a = fabsf(x[c]);
            if (a > pk) pk = a;
        }

        // Instant attack: the envelope is never below this sample's peak, so
        // with the limiter fully in, nothing can pass the ceiling.
        lim_env *= e->limit_release;
        if (pk > lim_env) lim_env = pk;
        const float gl = lim_env > AR_LIMIT_CEILING ? AR_LIMIT_CEILING / lim_env : 1.0f;
        if (lm > 0.5f && gl < least_lim) least_lim = gl;
        const float glim = 1.0f + lm * (gl - 1.0f);

        for (int c = 0; c < nc; c++) {
            const float v = x[c] * glim;
            e->in_buf[i][c][k] = v;
            const float a = fabsf(v);
            if (a > peak[c]) peak[c] = a;
        }
    }

    for (int c = 0; c < nc; c++) {
        settle(&s->z1[c]);
        settle(&s->z2[c]);
        raise_peak(&e->in_peak[i][c], peak[c]);
    }
    s->comp_env = isfinite(comp_env) ? comp_env : 0.0f;
    s->lim_env = isfinite(lim_env) ? lim_env : 0.0f;
    if (most_comp > 0.0f) raise_peak(&e->comp_gr[i], most_comp);
    if (least_lim < 1.0f) raise_peak(&e->limit_gr[i], -20.0f * log10f(least_lim));
}

// Mixes every routed input into one output slot and adds it to the output staging rows.
static void mix_output(ar_engine *e, int o, uint32_t off, uint32_t n, float coef) {
    const ar_map *om = &e->out_map[o];
    const int no = om->n;
    const float og = atomic_load_explicit(&e->out_mute[o], RLX) ? 0.0f : clean_gain(ldf(&e->out_gain[o]));

    for (int c = 0; c < no; c++) memset(e->mix_buf[c], 0, n * sizeof(float));

    for (int i = 0; i < AR_MAX_INPUTS; i++) {
        const int ni = e->in_map[i].n;
        float target = 0.0f;
        if (ni > 0 && !atomic_load_explicit(&e->in_mute[i], RLX))
            target = clean_gain(ldf(&e->route[i][o])) * og;
        const float g0 = e->cur_route[i][o];
        const float g1 = smooth_toward(g0, target, coef);
        e->cur_route[i][o] = g1;
        if (ni == 0 || (g0 == 0.0f && g1 == 0.0f)) continue;

        const float dg = (g1 - g0) / (float)n;
        const float *l = e->in_buf[i][0];
        const float *r = ni > 1 ? e->in_buf[i][1] : l; // mono feeds both sides
        float g = g0;
        if (no == 1) {
            float *d = e->mix_buf[0];
            if (ni == 1) {
                for (uint32_t k = 0; k < n; k++) { g += dg; d[k] += l[k] * g; }
            } else {
                for (uint32_t k = 0; k < n; k++) { g += dg; d[k] += 0.5f * (l[k] + r[k]) * g; }
            }
        } else {
            float *dl = e->mix_buf[0], *dr = e->mix_buf[1];
            for (uint32_t k = 0; k < n; k++) { g += dg; dl[k] += l[k] * g; dr[k] += r[k] * g; }
        }
    }

    bool silent = true;
    for (int c = 0; c < no; c++) {
        const float *s = e->mix_buf[c];
        float peak = 0.0f;
        for (uint32_t k = 0; k < n; k++) {
            const float a = fabsf(s[k]);
            if (a > peak) peak = a;
        }
        if (peak != 0.0f) silent = false;
        raise_peak(&e->out_peak[o][c], peak > 1.0f ? 1.0f : peak);
        if (om->row[c] < 0) continue;
        float *dst = e->out_stage[om->row[c]] + off;
        for (uint32_t k = 0; k < n; k++) dst[k] += s[k];
    }
    track_zero_run(&e->out_zero_run[o], &e->out_max_zero_run[o], silent, n);
}

// Transparent below the knee, smooth tanh saturation above it, never past 1.0.
// The last line of defence: several limited inputs can still sum past full scale.
static void safety_clip(ar_engine *e, uint32_t n) {
    bool clipped = false;
    for (int r = 0; r < e->n_out_rows; r++) {
        float *d = e->out_stage[r];
        for (uint32_t j = 0; j < n; j++) {
            const float x = d[j];
            const float a = fabsf(x);
            if (a > AR_CLIP_KNEE) {
                if (a > 1.0f) clipped = true;
                const float over = (a - AR_CLIP_KNEE) / (1.0f - AR_CLIP_KNEE);
                d[j] = copysignf(AR_CLIP_KNEE + (1.0f - AR_CLIP_KNEE) * tanhf(over), x);
            }
        }
    }
    if (clipped) atomic_fetch_add_explicit(&e->clip_events, 1, RLX);
}

static void render(ar_engine *e, uint32_t frames) {
    const float sr = e->sample_rate > 0.0f ? e->sample_rate : 48000.0f;
    for (uint32_t off = 0; off < frames; off += AR_BLOCK) {
        const uint32_t n = (frames - off) < AR_BLOCK ? (frames - off) : AR_BLOCK;
        const float coef = 1.0f - expf(-(float)n / (AR_SMOOTH_SECONDS * sr));
        for (int i = 0; i < AR_MAX_INPUTS; i++) {
            if (e->in_map[i].n == 0) continue;
            const float g0 = e->cur_in[i];
            const float g1 = smooth_toward(g0, clean_gain(ldf(&e->in_gain[i])), coef);
            e->cur_in[i] = g1;
            gather_input(e, i, off, n);
            process_strip(e, i, n, g0, g1, coef);
        }
        for (int o = 0; o < AR_MAX_OUTPUTS; o++) {
            if (e->out_map[o].n == 0) continue;
            mix_output(e, o, off, n, coef);
        }
    }
    safety_clip(e, frames);
}

// Runs on the master's audio thread, under the mix lock. The master's own
// channels are read and written directly; everyone else's go through ports.
static void run_mix(ar_engine *e, int m, uint64_t now, const AudioBufferList *in, AudioBufferList *out, uint32_t n) {
    bool missing = false;
    const uint32_t ep = atomic_load(&e->epoch);
    const bool new_master = ep != e->in_epoch_seen; // a new reader: start every input port afresh
    e->in_epoch_seen = ep;

    for (int d = 0; d < AR_MAX_DEVICES; d++) {
        ar_dev *dv = &e->dev[d];
        if (dv->n_in == 0) continue;
        const bool active = atomic_load(&dv->active);
        if (active && d == m) {
            for (int k = 0; k < dv->n_in; k++) {
                float *row = e->in_stage[dv->in_row[k]], *src;
                uint32_t stride, avail;
                if (!locate(in, dv->in_ch[k], &src, &stride, &avail)) {
                    memset(row, 0, n * sizeof(float));
                    missing = true;
                    continue;
                }
                if (avail < n) missing = true;
                for (uint32_t f = 0; f < n; f++) row[f] = f < avail ? src[(size_t)f * stride] : 0.0f;
            }
        } else if (active && dv->in_port) {
            float *dst[AR_ROWS];
            for (int k = 0; k < dv->n_in; k++) dst[k] = e->in_stage[dv->in_row[k]];
            if (new_master) ar_port_restart(dv->in_port);
            ar_port_read(dv->in_port, dst, NULL, n, now);
        } else {
            for (int k = 0; k < dv->n_in; k++) memset(e->in_stage[dv->in_row[k]], 0, n * sizeof(float));
        }
    }
    for (int r = 0; r < e->n_out_rows; r++) memset(e->out_stage[r], 0, n * sizeof(float));

    render(e, n);

    for (int d = 0; d < AR_MAX_DEVICES; d++) {
        ar_dev *dv = &e->dev[d];
        if (dv->n_out == 0 || !atomic_load(&dv->active)) continue;
        if (d == m) {
            for (int k = 0; k < dv->n_out; k++) {
                const float *row = e->out_stage[dv->out_row[k]];
                float *dst;
                uint32_t stride, avail;
                if (!locate(out, dv->out_ch[k], &dst, &stride, &avail)) {
                    missing = true;
                    continue;
                }
                if (avail < n) missing = true;
                const uint32_t lim = avail < n ? avail : n;
                for (uint32_t f = 0; f < lim; f++) dst[(size_t)f * stride] = row[f];
            }
        } else if (dv->out_port) {
            const float *src[AR_ROWS];
            for (int k = 0; k < dv->n_out; k++) src[k] = e->out_stage[dv->out_row[k]];
            ar_port_write(dv->out_port, src, NULL, n, now);
        }
    }
    if (missing) atomic_fetch_add_explicit(&e->missing_buffers, 1, RLX);
}

// A device that isn't the master: hand its input to the mix, play what the mix
// left for it.
static void follower_io(ar_engine *e, ar_dev *dv, uint64_t now, const AudioBufferList *in, AudioBufferList *out) {
    if (dv->in_port && in) {
        const float *src[AR_ROWS];
        uint32_t stride[AR_ROWS];
        uint32_t n = list_frames(in);
        for (int k = 0; k < dv->n_in; k++) {
            float *p;
            uint32_t s, avail;
            if (locate(in, dv->in_ch[k], &p, &s, &avail)) {
                src[k] = p;
                stride[k] = s;
                if (avail < n) n = avail;
            } else {
                src[k] = NULL;
                stride[k] = 1;
            }
        }
        if (n > 0) ar_port_write(dv->in_port, src, stride, n, now);
    }
    if (dv->out_port && out) {
        const uint32_t ep = atomic_load(&e->epoch);
        if (ep != dv->out_epoch_seen) { // the mix moved: what's queued came from the old master
            ar_port_restart(dv->out_port);
            dv->out_epoch_seen = ep;
        }
        float *dst[AR_ROWS];
        uint32_t stride[AR_ROWS];
        uint32_t n = list_frames(out);
        for (int k = 0; k < dv->n_out; k++) {
            float *p;
            uint32_t s, avail;
            if (locate(out, dv->out_ch[k], &p, &s, &avail)) {
                dst[k] = p;
                stride[k] = s;
                if (avail < n) n = avail;
            } else {
                dst[k] = NULL;
                stride[k] = 1;
            }
        }
        if (n > 0) ar_port_read(dv->out_port, dst, stride, n, now);
    }
}

static uint64_t stall_ns(const ar_dev *dv) {
    uint64_t t = AR_STALL_NS;
    if (dv->rate > 0.0) {
        const uint64_t four = (uint64_t)(4.0 * dv->block / dv->rate * 1e9);
        if (four > t) t = four;
    }
    return t;
}

// Runs on every non-master callback: if the master has gone quiet and this is
// the best healthy device, it takes over the mix. Pure atomics, so it is safe
// here and needs no other thread to notice anything.
static void maybe_take_over(ar_engine *e, ar_dev *dv, uint64_t now) {
    if (!atomic_load(&dv->eligible)) return;
    int m = atomic_load(&e->master);
    double silent_ms = -1.0;
    if (m >= 0) {
        ar_dev *md = &e->dev[m];
        if (atomic_load(&md->active)) {
            const uint64_t last = atomic_load(&md->last_ns);
            const uint64_t since = last ? last : atomic_load(&md->started_ns);
            const uint64_t limit = last ? stall_ns(md) : AR_START_GRACE_NS;
            if (since == 0 || now <= since || now - since < limit) return; // healthy (or still starting)
            silent_ms = (double)(now - since) / 1e6;
        }
    }
    const int best = best_master(e, m, true, now);
    if (best != dv->index) return;
    if (atomic_compare_exchange_strong(&e->master, &m, dv->index)) {
        atomic_fetch_add(&e->epoch, 1u);
        atomic_fetch_add(&e->switches, 1);
        push_event(dv, AR_EVENT_MASTER_CHANGED, m, dv->index, silent_ms, now);
    }
}

void ar_engine_process(ar_engine *e, int d, uint64_t now, const AudioBufferList *in, AudioBufferList *out) {
    if (!e || !valid_dev(d)) return;
    ar_dev *dv = &e->dev[d];

    // The HAL does not promise zeroed output buffers. Every channel we don't
    // write must be silence.
    if (out) {
        for (UInt32 b = 0; b < out->mNumberBuffers; b++)
            if (out->mBuffers[b].mData) memset(out->mBuffers[b].mData, 0, out->mBuffers[b].mDataByteSize);
    }
    if (!e->prepared || !atomic_load(&dv->active)) return;

    const uint64_t prev = dv->prev_ns;
    dv->prev_ns = now;
    atomic_store_explicit(&dv->last_ns, now, RLX);
    atomic_fetch_add_explicit(&dv->callbacks, 1, RLX);
    if (prev != 0 && now > prev) {
        const uint64_t gap = now - prev;
        raise_u64(&dv->max_gap_ns, gap);
        if (gap > stall_ns(dv)) {
            atomic_fetch_add_explicit(&dv->stalls, 1, RLX);
            push_event(dv, AR_EVENT_DEVICE_STALLED, d, d, (double)gap / 1e6, now);
        }
    }

    if (atomic_load(&e->master) == d) {
        uint32_t frames = list_frames(out);
        if (frames == 0) frames = list_frames(in);
        if (frames > AR_MAX_FRAMES) frames = AR_MAX_FRAMES;
        if (frames == 0) return;
        if (atomic_exchange(&e->in_mix, true)) return; // the old master is still finishing a mix
        const uint64_t began = ar_host_ticks();
        const uint64_t ticks = ar_ns_to_ticks(now);
        atomic_store_explicit(&e->last_cb_time, ticks, RLX);
        if (e->mix_prev_ns != 0 && now > e->mix_prev_ns) raise_u64(&e->max_cb_interval, ar_ns_to_ticks(now - e->mix_prev_ns));
        e->mix_prev_ns = now;
        if (atomic_load_explicit(&e->first_cb_time, RLX) == 0) atomic_store_explicit(&e->first_cb_time, ticks, RLX);

        run_mix(e, d, now, in, out, frames);

        atomic_fetch_add_explicit(&e->mixes, 1, RLX);
        atomic_store(&e->in_mix, false);
        const uint64_t ended = ar_host_ticks();
        if (ended > began) raise_u64(&e->max_process_time, ended - began);
    } else {
        follower_io(e, dv, now, in, out);
        maybe_take_over(e, dv, now);
    }
}

// ---------------------------------------------------------------------------
// Running

// After a device is marked inactive: wait until no mix can still be using its
// ports. Any mix that starts later sees it inactive. Off the audio threads only.
static bool wait_until_unused(ar_engine *e) {
    const uint64_t start = atomic_load(&e->mixes);
    for (int i = 0; i < 400; i++) {
        if (!atomic_load(&e->in_mix) || atomic_load(&e->mixes) != start) return true;
        ar_sleep_ms(1);
    }
    return false;
}

static void move_master_off(ar_engine *e, int d) {
    int m = d;
    const int next = best_master(e, d, true, ar_host_now_ns());
    const int fallback = next >= 0 ? next : best_master(e, d, false, 0);
    if (atomic_compare_exchange_strong(&e->master, &m, fallback)) {
        atomic_fetch_add(&e->epoch, 1u);
        atomic_fetch_add(&e->switches, 1);
    }
}

// The only way the core reaches the hardware. A simulated engine (tests) never
// does, so made-up device IDs can't reach Core Audio.
static OSStatus start_hw(ar_engine *e, int d) {
    if (e->simulated) {
        e->dev[d].hal_running = true;
        return noErr;
    }
    return ar_hal_start_device(e, d);
}

static void stop_hw(ar_engine *e, int d) {
    if (e->simulated) {
        e->dev[d].hal_running = false;
        return;
    }
    ar_hal_stop_device(e, d);
}

static OSStatus start_engine(ar_engine *e, bool simulated) {
    if (atomic_load(&e->running)) return kAudioHardwareIllegalOperationError;
    if (!ar_engine_prepare(e)) return kAudioHardwareIllegalOperationError;
    e->simulated = simulated;
    atomic_store(&e->first_cb_time, 0);
    atomic_store(&e->running, true); // before starting, so topology setters refuse
    OSStatus first_error = noErr;
    int started = 0;
    for (int d = 0; d < AR_MAX_DEVICES; d++) {
        ar_dev *dv = &e->dev[d];
        if (!present(dv)) continue;
        atomic_store(&dv->started_ns, ar_host_now_ns());
        dv->start_status = start_hw(e, d);
        if (dv->start_status == noErr) {
            started++;
        } else {
            atomic_store(&dv->active, false);
            if (first_error == noErr) first_error = dv->start_status;
        }
    }
    if (started == 0) {
        ar_engine_stop(e);
        return first_error != noErr ? first_error : kAudioHardwareIllegalOperationError;
    }
    // If the chosen master failed to start, hand the mix to the best one that did.
    const int m = atomic_load(&e->master);
    if (m < 0 || !atomic_load(&e->dev[m].active)) atomic_store(&e->master, best_master(e, -1, false, 0));
    return noErr;
}

OSStatus ar_engine_start(ar_engine *e) { return start_engine(e, false); }
OSStatus ar_engine_start_simulated(ar_engine *e) { return start_engine(e, true); }

OSStatus ar_engine_stop(ar_engine *e) {
    if (!atomic_load(&e->running)) return noErr;
    for (int d = 0; d < AR_MAX_DEVICES; d++) {
        atomic_store(&e->dev[d].active, false);
        stop_hw(e, d); // returns once its IOProc has finished
    }
    atomic_store(&e->running, false);
    return noErr;
}

bool ar_engine_is_running(ar_engine *e) { return atomic_load(&e->running); }

OSStatus ar_engine_device_start_status(ar_engine *e, int dev) {
    return valid_dev(dev) ? e->dev[dev].start_status : kAudioHardwareIllegalOperationError;
}

OSStatus ar_engine_detach_device(ar_engine *e, int dev) {
    if (!valid_dev(dev) || !atomic_load(&e->running)) return kAudioHardwareIllegalOperationError;
    ar_dev *dv = &e->dev[dev];
    if (atomic_load(&e->master) == dev) move_master_off(e, dev);
    atomic_store(&dv->active, false);
    stop_hw(e, dev);
    wait_until_unused(e);
    return noErr;
}

OSStatus ar_engine_attach_device(ar_engine *e, int dev, AudioObjectID id, double rate, uint32_t block) {
    if (!valid_dev(dev) || !atomic_load(&e->running)) return kAudioHardwareIllegalOperationError;
    ar_dev *dv = &e->dev[dev];
    if (!dv->declared) return kAudioHardwareIllegalOperationError;
    if (atomic_load(&e->master) == dev) move_master_off(e, dev);
    atomic_store(&dv->active, false);
    stop_hw(e, dev);
    if (!wait_until_unused(e)) return kAudioHardwareIllegalOperationError; // a mix is stuck; leave the old ports alone

    dv->id = id;
    dv->rate = (rate >= 8000.0 && rate <= 768000.0) ? rate : 0.0;
    dv->block = block;
    if (!build_ports(e, dv)) {
        dv->start_status = kAudioHardwareIllegalOperationError;
        return dv->start_status;
    }
    if (!present(dv)) return kAudioHardwareBadDeviceError;
    atomic_store(&dv->eligible, can_lead(dv, e->sample_rate));
    atomic_store(&dv->last_ns, 0);
    atomic_store(&dv->started_ns, ar_host_now_ns());
    atomic_store(&dv->max_gap_ns, 0);
    dv->prev_ns = 0;
    dv->out_epoch_seen = atomic_load(&e->epoch);
    atomic_store(&dv->active, true);
    dv->start_status = start_hw(e, dev);
    if (dv->start_status != noErr) {
        atomic_store(&dv->active, false);
        return dv->start_status;
    }
    if (atomic_load(&e->master) < 0 && atomic_load(&dv->eligible)) {
        int none = -1;
        if (atomic_compare_exchange_strong(&e->master, &none, dev)) {
            atomic_fetch_add(&e->epoch, 1u);
            atomic_fetch_add(&e->switches, 1);
        }
    }
    return noErr;
}
