// Engine internals shared by router_core.c (portable) and router_hal.c (Core Audio).
#ifndef ROUTER_INTERNAL_H
#define ROUTER_INTERNAL_H

#include "RouterCore.h"

#include <stdatomic.h>

// Work in blocks so the DSP scratch buffers are fixed-size.
#define AR_BLOCK 256
// Every slot channel maps to one staging row; slots can share a row.
#define AR_ROWS (AR_MAX_INPUTS * AR_MAX_SLOT_CHANNELS)
#define AR_EVENT_QUEUE 16

typedef struct { int32_t dev, ch; } ar_ref;
typedef struct {
    int32_t n;
    ar_ref c[AR_MAX_SLOT_CHANNELS];
    int32_t row[AR_MAX_SLOT_CHANNELS]; // staging row, -1 if unusable
} ar_map;

// Per-input effect state, touched only by whoever runs the mix.
typedef struct {
    double z1[AR_MAX_SLOT_CHANNELS], z2[AR_MAX_SLOT_CHANNELS];
    float comp_env, lim_env;
    float mix_lowcut, mix_comp, mix_limit;
} ar_fx;

typedef struct ar_dev {
    struct ar_engine *e;
    int index;

    // Set while stopped, or while this device is inactive (attach).
    bool declared;
    AudioObjectID id;
    double rate;
    uint32_t block;
    int n_in, n_out;                     // channels of this device in use
    int32_t in_ch[AR_ROWS], in_row[AR_ROWS];
    int32_t out_ch[AR_ROWS], out_row[AR_ROWS];
    ar_port *in_port, *out_port;

    // Shared with every audio thread.
    _Atomic bool active;   // running; its ports may be used
    _Atomic bool eligible; // runs at the mix rate, so it can be the master
    _Atomic int rank;
    _Atomic uint64_t last_ns, started_ns, callbacks, stalls, max_gap_ns;

    // This device's own audio thread only.
    uint64_t prev_ns;
    uint32_t out_epoch_seen;
    ar_event ev[AR_EVENT_QUEUE];
    _Atomic uint32_t ev_w, ev_r;

    // Hardware glue, off the audio threads.
    AudioDeviceIOProcID proc;
    bool hal_running;
    OSStatus start_status;
} ar_dev;

struct ar_engine {
    ar_map in_map[AR_MAX_INPUTS];
    ar_map out_map[AR_MAX_OUTPUTS];
    ar_dev dev[AR_MAX_DEVICES];
    float sample_rate;
    uint32_t mix_block; // the largest block any master can have
    bool prepared;
    double hp_b0, hp_b1, hp_b2, hp_a1, hp_a2;
    float comp_attack, comp_release, limit_release;

    // Parameters: written by the UI, read by the mix.
    _Atomic float route[AR_MAX_INPUTS][AR_MAX_OUTPUTS];
    _Atomic float in_gain[AR_MAX_INPUTS];
    _Atomic float out_gain[AR_MAX_OUTPUTS];
    _Atomic bool in_mute[AR_MAX_INPUTS];
    _Atomic bool out_mute[AR_MAX_OUTPUTS];
    _Atomic uint32_t fx_flags[AR_MAX_INPUTS];

    // Master and the mix lock.
    _Atomic int master;
    _Atomic uint32_t epoch;     // bumped on every master change
    _Atomic uint64_t switches;
    _Atomic bool in_mix;        // the mix lock; also tells detach when ports are free
    _Atomic uint64_t mixes;

    // Mix state: only touched by whoever holds the mix lock.
    uint32_t in_epoch_seen;
    uint64_t mix_prev_ns;
    float cur_in[AR_MAX_INPUTS];
    float cur_route[AR_MAX_INPUTS][AR_MAX_OUTPUTS];
    ar_fx fx[AR_MAX_INPUTS];
    float in_buf[AR_MAX_INPUTS][AR_MAX_SLOT_CHANNELS][AR_BLOCK];
    float mix_buf[AR_MAX_SLOT_CHANNELS][AR_BLOCK];
    int n_in_rows, n_out_rows;
    float in_stage[AR_ROWS][AR_MAX_FRAMES];
    float out_stage[AR_ROWS][AR_MAX_FRAMES];
    uint32_t in_zero_run[AR_MAX_INPUTS];
    uint32_t out_zero_run[AR_MAX_OUTPUTS];

    // Meters and counters: written by the mix, taken by the UI.
    _Atomic float in_peak[AR_MAX_INPUTS][AR_MAX_SLOT_CHANNELS];
    _Atomic float out_peak[AR_MAX_OUTPUTS][AR_MAX_SLOT_CHANNELS];
    _Atomic float limit_gr[AR_MAX_INPUTS];
    _Atomic float comp_gr[AR_MAX_INPUTS];
    _Atomic uint64_t clip_events;

    // Diagnostics of the mix, in host ticks.
    _Atomic uint64_t last_cb_time;
    _Atomic uint64_t first_cb_time;
    _Atomic uint64_t max_cb_interval;
    _Atomic uint64_t max_process_time;
    _Atomic uint64_t missing_buffers;
    _Atomic uint32_t in_max_zero_run[AR_MAX_INPUTS];
    _Atomic uint32_t out_max_zero_run[AR_MAX_OUTPUTS];

    _Atomic bool running;
    bool simulated; // started by ar_engine_start_simulated: never touches the hardware
};

// Portable clock: host ticks and nanoseconds.
uint64_t ar_host_ticks(void);
uint64_t ar_host_now_ns(void);
void ar_sleep_ms(int ms);

// Implemented by router_hal.c (Core Audio) or as no-ops elsewhere.
OSStatus ar_hal_start_device(ar_engine *e, int dev);
void ar_hal_stop_device(ar_engine *e, int dev);

#endif
