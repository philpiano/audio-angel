// RouterCore — the real-time part of Audio Angel.
//
// Every device in use runs its own Core Audio IOProc on its own clock. One of
// them is the master: its callback runs the mix. Every other device is joined
// to the master through two ARPorts (one per direction): lock-free ring buffers
// with an adaptive resampler that follows the drift between the two clocks
// continuously, and handles real rate differences (44.1 kHz into 48 kHz).
// Devices are never stopped, resynced or "handshaken" to stay in time.
//
// Fault isolation: if a device stops calling back or goes away, only its own
// channels fade to silence; they fade back in when it returns. If the master
// itself stalls, the best healthy device (by rank) takes over the mix within
// about 50 ms, from inside the audio threads, with no engine restart.
//
// Each input runs a fixed channel strip:  low-cut → compressor → fader → limiter.
// The effects have no adjustable parameters, only on/off, and add no latency.
//
// Threading contract:
//   * Topology (devices, and which device channel each slot reads or writes)
//     may only be changed while the engine is stopped. The setters refuse
//     otherwise. A single device can be detached and re-attached while running.
//   * Gains, mutes, routes and effect switches may be changed from any thread at
//     any time. They are lock-free atomics, and the audio thread smooths every
//     change (~10 ms) so nothing clicks.
//   * The audio threads never allocate, lock, log or call into Swift.

#ifndef ROUTER_CORE_H
#define ROUTER_CORE_H

#ifdef __APPLE__
#include <CoreAudio/CoreAudio.h>
#else
#include "ARCoreAudioShim.h" // the few Core Audio types, so the engine is testable anywhere
#endif
#include <stdbool.h>
#include <stdint.h>

#include "ARPort.h"

#define AR_MAX_INPUTS 8
#define AR_MAX_OUTPUTS 8
#define AR_MAX_SLOT_CHANNELS 2
#define AR_MAX_DEVICES 16
// Frames mixed per master callback; anything beyond is left silent.
#define AR_MAX_FRAMES 4096

// Input effects, combined as flags. Everything is off in a new engine.
#define AR_FX_LIMITER    1u // ceiling -1 dBFS, instant attack, 100 ms release
#define AR_FX_COMPRESSOR 2u // 2:1 above -24 dBFS (RMS), 10 dB soft knee, 10/150 ms, +2 dB make-up
#define AR_FX_LOWCUT     4u // 80 Hz high-pass, 12 dB/octave Butterworth

typedef struct ar_engine ar_engine;

ar_engine *ar_engine_create(void);
void ar_engine_destroy(ar_engine *e);

// --- Topology (engine must be stopped) -------------------------------------
// Devices are numbered 0..AR_MAX_DEVICES-1. A device is present if rate > 0;
// a declared but absent device can be attached later while running.
// block_frames: the device's IO buffer size. rank: lower is preferred as master.
// A slot is mono (numChannels 1) or stereo (2). Each channel names a device and
// a channel on it, counted across all of the device's streams from 0.
// Pass -1 for unused references. Returns false if the engine is running.
bool ar_engine_clear_topology(ar_engine *e);
bool ar_engine_set_device(ar_engine *e, int dev, AudioObjectID id, double rate, uint32_t block_frames, int rank);
bool ar_engine_set_input_map(ar_engine *e, int slot, int numChannels, int dev0, int ch0, int dev1, int ch1);
bool ar_engine_set_output_map(ar_engine *e, int slot, int numChannels, int dev0, int ch0, int dev1, int ch1);
// The mix rate. Only devices running at this rate can be the master.
bool ar_engine_set_sample_rate(ar_engine *e, double sampleRate);
// Builds the ports for the topology (allocates). ar_engine_start calls it; tests
// call it directly and then drive ar_engine_process by hand.
bool ar_engine_prepare(ar_engine *e);

// --- Parameters (any thread, any time). Gains are linear. ------------------
void ar_engine_set_route(ar_engine *e, int in, int out, float gain); // 0 = not routed
void ar_engine_set_input_gain(ar_engine *e, int in, float gain);
void ar_engine_set_input_mute(ar_engine *e, int in, bool mute);
void ar_engine_set_input_effects(ar_engine *e, int in, uint32_t flags);
void ar_engine_set_output_gain(ar_engine *e, int out, float gain);
void ar_engine_set_output_mute(ar_engine *e, int out, bool mute);
// Lower is preferred when a new master has to be chosen. Never moves the master by itself.
void ar_engine_set_device_rank(ar_engine *e, int dev, int rank);

// --- Metering (any thread). "take" returns the peak since the last call. ---
float ar_engine_take_input_peak(ar_engine *e, int in, int channel);
float ar_engine_take_output_peak(ar_engine *e, int out, int channel);
// Largest gain reduction in dB applied by AR_FX_LIMITER or AR_FX_COMPRESSOR since the last call.
float ar_engine_take_input_reduction(ar_engine *e, int in, uint32_t effect);
// Mix cycles run (one per master callback).
uint64_t ar_engine_callback_count(ar_engine *e);
uint64_t ar_engine_clip_count(ar_engine *e);

// --- Clocks and devices (any thread) ----------------------------------------
// The device whose callback runs the mix, or -1.
int ar_engine_master(ar_engine *e);
// Times the master moved to another device since the engine was prepared.
uint64_t ar_engine_master_switches(ar_engine *e);

typedef struct {
    bool present;            // declared with a rate and running (or attached)
    bool is_master;
    bool can_be_master;      // runs at the mix rate
    uint64_t callbacks;
    uint64_t stalls;         // gaps between callbacks long enough to count as the device stalling
    double max_gap_ms;       // longest gap between callbacks since the last take
    double ms_since_callback; // -1 if it never called back since it started
    bool has_input, has_output;
    ar_port_stats input;     // device -> mix (unused while it is the master)
    ar_port_stats output;    // mix -> device (unused while it is the master)
} ar_device_stats;
// Read stats on the thread that starts, stops, attaches and detaches (they
// replace a device's ports); everything else here is safe from any thread.
void ar_engine_take_device_stats(ar_engine *e, int dev, ar_device_stats *out);
// The same without resetting the "since the last take" values, for a second reader.
void ar_engine_peek_device_stats(ar_engine *e, int dev, ar_device_stats *out);
// How long since the device last called back; -1 if it hasn't since it started.
double ar_engine_device_ms_since_callback(ar_engine *e, int dev);

// Events from the audio threads, queued without locks for the diagnostic log.
enum { AR_EVENT_MASTER_CHANGED = 1, AR_EVENT_DEVICE_STALLED = 2 };
typedef struct {
    uint32_t kind;
    int32_t from, to;   // MASTER_CHANGED: old and new master (-1: none). STALLED: the device, twice.
    double value_ms;    // STALLED: how long the gap was. MASTER_CHANGED: how long the old master had been silent.
    uint64_t time_ns;
} ar_event;
// Call from one thread only. Returns false when there is nothing queued.
bool ar_engine_pop_event(ar_engine *e, ar_event *out);

// Host time (mach_absolute_time ticks) <-> nanoseconds.
uint64_t ar_ticks_to_ns(uint64_t ticks);
uint64_t ar_ns_to_ticks(uint64_t ns);

// --- Diagnostics (any thread). Times are mach_absolute_time() ticks. -------
// They describe the mix, i.e. the master's callbacks.
// When the most recent mix began; 0 if there has never been one.
uint64_t ar_engine_last_callback_time(ar_engine *e);
// When the first mix after the latest ar_engine_start began; 0 until it happens.
uint64_t ar_engine_first_callback_time(ar_engine *e);
// Longest gap between the starts of two consecutive mixes since the last call.
uint64_t ar_engine_take_max_callback_interval(ar_engine *e);
// Longest time spent inside one mix since the last call.
uint64_t ar_engine_take_max_process_time(ar_engine *e);
// Longest run of exact digital silence (every sample 0.0) since the last call, in
// frames. A run still going when taken counts from where it began.
uint32_t ar_engine_take_input_zero_run(ar_engine *e, int in);
uint32_t ar_engine_take_output_zero_run(ar_engine *e, int out);
// Mixes in which a mapped channel on the master device had no buffer, or a buffer
// too short for the callback. Should always stay 0.
uint64_t ar_engine_missing_buffer_count(ar_engine *e);

// --- The render function. Exposed so it can be tested without hardware. ----
// One IOProc callback of device `dev`; now_ns is the cycle's host time in ns.
void ar_engine_process(ar_engine *e, int dev, uint64_t now_ns, const AudioBufferList *in, AudioBufferList *out);

// --- Hardware glue ----------------------------------------------------------
// Prepares, then starts every present device. Succeeds if at least one device
// runs; the others report their own error below and stay silent.
OSStatus ar_engine_start(ar_engine *e);
// For tests: everything ar_engine_start does (and attach/detach afterwards) except
// talking to the hardware, so device IDs are never handed to Core Audio. The
// test then drives ar_engine_process itself.
OSStatus ar_engine_start_simulated(ar_engine *e);
OSStatus ar_engine_stop(ar_engine *e);
bool ar_engine_is_running(ar_engine *e);
OSStatus ar_engine_device_start_status(ar_engine *e, int dev);
// While running: stop one device (its channels go silent; the mix carries on).
// If it was the master, the best other device takes over first.
OSStatus ar_engine_detach_device(ar_engine *e, int dev);
// While running: (re)start one device, e.g. after it was plugged back in or its
// rate changed. Its ports are rebuilt; nothing else is interrupted.
OSStatus ar_engine_attach_device(ar_engine *e, int dev, AudioObjectID id, double rate, uint32_t block_frames);

#endif
