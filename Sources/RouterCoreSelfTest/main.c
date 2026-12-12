// Hardware-free tests for the mixing engine: feed hand-built buffer lists
// through ar_engine_process, on a simulated clock, and check what comes out.
//
//   swift run -c release RouterCoreSelfTest

#include "RouterCore.h"

#include <math.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

static int failures = 0;

#define CHECK(cond, msg)                                   \
    do {                                                   \
        if (cond) printf("  ok    %s\n", msg);             \
        else { printf("  FAIL  %s  (line %d)\n", msg, __LINE__); failures++; } \
    } while (0)

static bool near(float a, float b) { return fabsf(a - b) < 1e-3f; }

static AudioBufferList *make_list(int nbuf, const int *chans, int frames) {
    AudioBufferList *l = calloc(1, offsetof(AudioBufferList, mBuffers) + sizeof(AudioBuffer) * (size_t)nbuf);
    l->mNumberBuffers = (UInt32)nbuf;
    for (int b = 0; b < nbuf; b++) {
        l->mBuffers[b].mNumberChannels = (UInt32)chans[b];
        l->mBuffers[b].mDataByteSize = (UInt32)(frames * chans[b] * (int)sizeof(float));
        l->mBuffers[b].mData = calloc((size_t)(frames * chans[b]), sizeof(float));
    }
    return l;
}

static void free_list(AudioBufferList *l) {
    for (UInt32 b = 0; b < l->mNumberBuffers; b++) free(l->mBuffers[b].mData);
    free(l);
}

static int frames_of(AudioBufferList *l) {
    return (int)(l->mBuffers[0].mDataByteSize / (sizeof(float) * l->mBuffers[0].mNumberChannels));
}

static void fill(AudioBufferList *l, int buf, int ch, float v) {
    AudioBuffer *b = &l->mBuffers[buf];
    int frames = (int)(b->mDataByteSize / (sizeof(float) * b->mNumberChannels));
    float *d = b->mData;
    for (int f = 0; f < frames; f++) d[f * (int)b->mNumberChannels + ch] = v;
}

static float at(AudioBufferList *l, int buf, int ch, int frame) {
    AudioBuffer *b = &l->mBuffers[buf];
    return ((float *)b->mData)[frame * (int)b->mNumberChannels + ch];
}

static float last(AudioBufferList *l, int buf, int ch) {
    AudioBuffer *b = &l->mBuffers[buf];
    int frames = (int)(b->mDataByteSize / (sizeof(float) * b->mNumberChannels));
    return at(l, buf, ch, frames - 1);
}

// A simulated clock: each callback of device 0 moves it on by one buffer.
static uint64_t clock_ns = 1000000000ull;

static void process(ar_engine *e, AudioBufferList *in, AudioBufferList *out) {
    int frames = out ? frames_of(out) : in ? frames_of(in) : 480;
    ar_engine_process(e, 0, clock_ns, in, out);
    clock_ns += (uint64_t)frames * 1000000000ull / 48000ull;
}

static void run(ar_engine *e, AudioBufferList *in, AudioBufferList *out, int callbacks) {
    for (int i = 0; i < callbacks; i++) process(e, in, out);
}

// One device (0), the master, at 48 kHz.
static void one_device(ar_engine *e, int frames) {
    ar_engine_set_sample_rate(e, 48000);
    ar_engine_set_device(e, 0, 0, 48000, (uint32_t)frames, 0);
}

// --- Effects ------------------------------------------------------------------
// One mono input straight to one stereo output, fed sines or DC at 48 kHz.

enum { FX_FRAMES = 480 }; // 10 ms per callback

typedef struct { ar_engine *e; AudioBufferList *in, *out; double phase; } fx_rig;

static fx_rig fx_rig_make(uint32_t flags) {
    const int one[] = { 1 }, two[] = { 2 };
    fx_rig r = { ar_engine_create(), make_list(1, one, FX_FRAMES), make_list(1, two, FX_FRAMES), 0.0 };
    one_device(r.e, FX_FRAMES);
    ar_engine_set_input_map(r.e, 0, 1, 0, 0, -1, -1);
    ar_engine_set_output_map(r.e, 0, 2, 0, 0, 0, 1);
    ar_engine_prepare(r.e);
    ar_engine_set_route(r.e, 0, 0, 1.0f);
    ar_engine_set_input_effects(r.e, 0, flags);
    return r;
}

static void fx_rig_free(fx_rig *r) {
    ar_engine_destroy(r->e);
    free_list(r->in);
    free_list(r->out);
}

// Runs `callbacks` callbacks of a sine (freq > 0) or DC (freq == 0) and
// returns the output's peak over the last 100 ms (or all of it, if shorter):
// long enough to hold two full cycles of 20 Hz.
static float fx_run(fx_rig *r, double freq, float amp, int callbacks) {
    float peak = 0.0f;
    const int measureFrom = callbacks > 10 ? callbacks - 10 : 0;
    for (int cb = 0; cb < callbacks; cb++) {
        float *d = r->in->mBuffers[0].mData;
        for (int f = 0; f < FX_FRAMES; f++) {
            d[f] = freq > 0 ? amp * (float)sin(r->phase) : amp;
            r->phase += 2.0 * M_PI * freq / 48000.0;
        }
        process(r->e, r->in, r->out);
        if (cb >= measureFrom) {
            for (int f = 0; f < FX_FRAMES; f++) {
                float a = fabsf(at(r->out, 0, 0, f));
                if (a > peak) peak = a;
            }
        }
    }
    return peak;
}

static float db(float x) { return 20.0f * log10f(x); }

static void test_effects(void) {
    printf("low-cut\n");
    {
        fx_rig r = fx_rig_make(AR_FX_LOWCUT);
        float p = fx_run(&r, 20, 0.5f, 100);
        CHECK(p < 0.5f * 0.1f, "20 Hz rumble is cut by more than 20 dB");
        p = fx_run(&r, 80, 0.5f, 100);
        CHECK(fabsf(db(p / 0.5f) + 3.0f) < 0.5f, "80 Hz is the -3 dB point");
        p = fx_run(&r, 1000, 0.5f, 50);
        CHECK(fabsf(db(p / 0.5f)) < 0.1f, "1 kHz passes untouched");
        p = fx_run(&r, 0, 0.5f, 100);
        CHECK(p < 0.001f, "DC offset is removed");
        fx_rig_free(&r);

        fx_rig off = fx_rig_make(0);
        p = fx_run(&off, 20, 0.5f, 100);
        CHECK(fabsf(p - 0.5f) < 0.005f, "with low-cut off, 20 Hz passes");
        fx_rig_free(&off);
    }

    printf("compressor\n");
    {
        fx_rig r = fx_rig_make(AR_FX_COMPRESSOR);
        // DC makes the RMS detector exact: -6 dBFS is 18 dB over, 2:1 takes 9, +2 make-up.
        float p = fx_run(&r, 0, 0.5f, 100);
        CHECK(fabsf(db(p / 0.5f) + 7.0f) < 0.1f, "a loud -6 dBFS input comes down 7 dB");
        p = fx_run(&r, 0, 0.01f, 150);
        CHECK(fabsf(db(p / 0.01f) - 2.0f) < 0.1f, "a quiet -40 dBFS input comes up 2 dB");
        p = fx_run(&r, 0, 0.1f, 150);
        CHECK(fabsf(db(p / 0.1f)) < 0.5f, "speech level (-20 dBFS) is left about where it was");
        fx_run(&r, 0, 0.5f, 100);
        CHECK(ar_engine_take_input_reduction(r.e, 0, AR_FX_COMPRESSOR) > 8.5f, "compressor reports its gain reduction");
        fx_rig_free(&r);
    }

    printf("limiter\n");
    {
        fx_rig r = fx_rig_make(AR_FX_LIMITER);
        ar_engine_set_input_gain(r.e, 0, 4.0f); // a 0.5 sine becomes 2.0: 6 dB over full scale
        fx_run(&r, 440, 0.5f, 20);
        uint64_t clips = ar_engine_clip_count(r.e);
        float p = fx_run(&r, 440, 0.5f, 50);
        CHECK(p <= 0.8913f, "nothing passes the -1 dBFS ceiling");
        CHECK(p > 0.85f, "and it isn't pumping far below it");
        CHECK(ar_engine_clip_count(r.e) == clips, "so the output never clips");
        CHECK(ar_engine_take_input_reduction(r.e, 0, AR_FX_LIMITER) > 6.0f, "limiter reports its gain reduction");
        CHECK(ar_engine_take_input_reduction(r.e, 0, AR_FX_LIMITER) == 0.0f, "taking the reduction resets it");

        ar_engine_set_input_gain(r.e, 0, 1.0f);
        fx_run(&r, 440, 0.5f, 100);                             // let it recover…
        ar_engine_take_input_reduction(r.e, 0, AR_FX_LIMITER); // …forget the recovery…
        fx_run(&r, 440, 0.5f, 20);                              // …then listen
        CHECK(ar_engine_take_input_reduction(r.e, 0, AR_FX_LIMITER) == 0.0f, "below the ceiling it does nothing");
        p = fx_run(&r, 440, 0.5f, 1);
        CHECK(fabsf(p - 0.5f) < 0.002f, "and the signal is untouched");
        fx_rig_free(&r);
    }

    printf("switching effects\n");
    {
        fx_rig r = fx_rig_make(0);
        fx_run(&r, 1000, 0.5f, 50);
        ar_engine_set_input_effects(r.e, 0, AR_FX_LIMITER | AR_FX_COMPRESSOR | AR_FX_LOWCUT);
        fx_run(&r, 1000, 0.5f, 1);
        float worst = 0.0f;
        for (int f = 1; f < FX_FRAMES; f++) {
            float jump = fabsf(at(r.out, 0, 0, f) - at(r.out, 0, 0, f - 1));
            if (jump > worst) worst = jump;
        }
        // A 1 kHz sine at 0.5 moves at most 0.065 per sample at 48 kHz.
        CHECK(worst < 0.07f, "switching all effects on mid-signal doesn't click");
        fx_rig_free(&r);
    }
}

// --- Diagnostics ----------------------------------------------------------------

static void test_diagnostics(void) {
    printf("diagnostics\n");
    fx_rig r = fx_rig_make(0);
    CHECK(ar_engine_last_callback_time(r.e) == 0, "no callback time before the first callback");

    fx_run(&r, 0, 0.0f, 1);
    uint64_t t1 = ar_engine_last_callback_time(r.e);
    CHECK(t1 != 0 && ar_engine_first_callback_time(r.e) == t1, "the first callback is timestamped");
    clock_ns += 20000000ull; // a 20 ms pause
    fx_run(&r, 0, 0.0f, 1);
    CHECK(ar_engine_last_callback_time(r.e) > t1, "later callbacks move the timestamp on");
    CHECK(ar_engine_first_callback_time(r.e) == t1, "the first-callback time stays put");

    double gap_ms = (double)ar_ticks_to_ns(ar_engine_take_max_callback_interval(r.e)) / 1e6;
    CHECK(gap_ms >= 19.0, "a 20 ms pause between callbacks is measured as the longest gap");
    CHECK(ar_engine_take_max_callback_interval(r.e) == 0, "taking the longest gap resets it");
    ar_engine_take_max_process_time(r.e);

    ar_engine_take_input_zero_run(r.e, 0);
    ar_engine_take_output_zero_run(r.e, 0);
    fx_run(&r, 0, 0.0f, 10);
    CHECK(ar_engine_take_input_zero_run(r.e, 0) == 12 * FX_FRAMES, "exact silence on an input is measured as a run");
    CHECK(ar_engine_take_output_zero_run(r.e, 0) >= 10 * FX_FRAMES, "and silence on an output too");
    fx_run(&r, 1000, 0.5f, 5);
    ar_engine_take_input_zero_run(r.e, 0);
    fx_run(&r, 1000, 0.5f, 5);
    CHECK(ar_engine_take_input_zero_run(r.e, 0) == 0, "real signal is never counted as silence");
    CHECK(ar_engine_missing_buffer_count(r.e) == 0, "a complete buffer list counts no missing buffers");
    fx_rig_free(&r);

    fx_rig bad = fx_rig_make(0);
    ar_engine_clear_topology(bad.e);
    one_device(bad.e, FX_FRAMES);
    ar_engine_set_input_map(bad.e, 0, 1, 0, 3, -1, -1); // the device has 1 input channel, not 4
    ar_engine_set_output_map(bad.e, 0, 2, 0, 0, 0, 1);
    ar_engine_prepare(bad.e);
    fx_run(&bad, 0, 0.5f, 4);
    CHECK(ar_engine_missing_buffer_count(bad.e) == 4, "every callback with a missing channel is counted");
    fx_rig_free(&bad);
}

// --- Several devices on their own clocks ------------------------------------------
// Device 0 and device 1, both 48 kHz, 256-frame buffers, each with one stereo
// input and one stereo output. Callbacks alternate with a little offset.

enum { MD_FRAMES = 256 };

typedef struct {
    ar_engine *e;
    AudioBufferList *in[3], *out[3];
    uint64_t t;
    bool down[3];
} md_rig;

static md_rig md_make(int ndev, double rate2) {
    const int two[] = { 2 };
    md_rig r = { ar_engine_create(), { 0 }, { 0 }, 1000000000ull, { false, false, false } };
    ar_engine_set_sample_rate(r.e, 48000);
    for (int d = 0; d < ndev; d++) {
        r.in[d] = make_list(1, two, MD_FRAMES);
        r.out[d] = make_list(1, two, MD_FRAMES);
        ar_engine_set_device(r.e, d, (AudioObjectID)(100 + d), d == 2 ? rate2 : 48000, MD_FRAMES, d);
    }
    // Input slot d = device d's input; output slot d = device d's output.
    for (int d = 0; d < ndev; d++) {
        ar_engine_set_input_map(r.e, d, 2, d, 0, d, 1);
        ar_engine_set_output_map(r.e, d, 2, d, 0, d, 1);
    }
    ar_engine_start_simulated(r.e); // "running", but the IDs above never reach Core Audio
    return r;
}

static void md_free(md_rig *r) {
    ar_engine_destroy(r->e);
    for (int d = 0; d < 3; d++) {
        if (r->in[d]) free_list(r->in[d]);
        if (r->out[d]) free_list(r->out[d]);
    }
}

// Runs `ms` of simulated time: each device that isn't down calls back once per buffer.
static void md_run(md_rig *r, int ndev, double ms) {
    const uint64_t period = (uint64_t)MD_FRAMES * 1000000000ull / 48000ull;
    const uint64_t end = r->t + (uint64_t)(ms * 1e6);
    while (r->t < end) {
        for (int d = 0; d < ndev; d++)
            if (!r->down[d]) ar_engine_process(r->e, d, r->t + (uint64_t)d * 700000ull, r->in[d], r->out[d]);
        r->t += period;
    }
}

static void test_devices(void) {
    printf("several devices\n");
    {
        md_rig r = md_make(2, 48000);
        // With a real start these made-up IDs would go to Core Audio, fail (or
        // worse, hit a real device) and leave nothing running.
        CHECK(ar_engine_is_running(r.e) && ar_engine_device_start_status(r.e, 0) == noErr
              && ar_engine_device_start_status(r.e, 1) == noErr,
              "a simulated start runs every device without touching the hardware");
        CHECK(ar_engine_master(r.e) == 0, "the best-ranked device runs the mix");
        fill(r.in[0], 0, 0, 0.2f); fill(r.in[0], 0, 1, 0.2f);
        fill(r.in[1], 0, 0, 0.3f); fill(r.in[1], 0, 1, 0.3f);
        ar_engine_set_route(r.e, 1, 0, 1.0f); // device 1 in -> device 0 out (through a port)
        ar_engine_set_route(r.e, 0, 1, 1.0f); // device 0 in -> device 1 out (through a port)
        md_run(&r, 2, 500);
        CHECK(near(last(r.out[0], 0, 0), 0.3f), "another device's input reaches the master's output");
        CHECK(near(last(r.out[1], 0, 1), 0.2f), "the master's input reaches another device's output");
        ar_device_stats st;
        ar_engine_take_device_stats(r.e, 1, &st);
        CHECK(st.input.underruns == 0 && st.output.underruns == 0, "no underruns in either direction");

        printf("master stalls\n");
        r.down[0] = true;
        md_run(&r, 2, 200);
        CHECK(ar_engine_master(r.e) == 1, "device 1 takes over the mix by itself");
        CHECK(ar_engine_master_switches(r.e) == 1, "exactly one switch");
        ar_event ev;
        bool got = false;
        while (ar_engine_pop_event(r.e, &ev))
            if (ev.kind == AR_EVENT_MASTER_CHANGED) got = ev.from == 0 && ev.to == 1;
        CHECK(got, "and says so in an event for the log");
        ar_engine_set_route(r.e, 1, 1, 1.0f); // device 1 in -> device 1 out: now direct
        md_run(&r, 2, 200);
        CHECK(near(last(r.out[1], 0, 0), 0.3f), "the mix carries on on the new master");

        r.down[0] = false;
        md_run(&r, 2, 300);
        CHECK(ar_engine_master(r.e) == 1, "the old master comes back as a follower, no switch back");
        CHECK(near(last(r.out[0], 0, 0), 0.3f), "and its output is fed again");
        md_free(&r);
    }

    printf("a device goes away\n");
    {
        md_rig r = md_make(3, 48000);
        for (int d = 0; d < 3; d++) { fill(r.in[d], 0, 0, 0.1f * (float)(d + 1)); fill(r.in[d], 0, 1, 0.1f * (float)(d + 1)); }
        ar_engine_set_route(r.e, 1, 0, 1.0f); // device 1 -> master
        ar_engine_set_route(r.e, 2, 0, 1.0f); // device 2 -> master
        md_run(&r, 3, 500);
        CHECK(near(last(r.out[0], 0, 0), 0.5f), "two followers sum on the master");

        ar_engine_detach_device(r.e, 2);
        r.down[2] = true;
        md_run(&r, 3, 100);
        CHECK(near(last(r.out[0], 0, 0), 0.2f), "detaching one only takes its own signal away");
        ar_device_stats st;
        ar_engine_take_device_stats(r.e, 1, &st);
        CHECK(st.input.underruns == 0, "the other follower never noticed");
        CHECK(ar_engine_master_switches(r.e) == 0 && ar_engine_master(r.e) == 0, "the master never moved");

        CHECK(ar_engine_attach_device(r.e, 2, 102, 48000, MD_FRAMES) == noErr, "it can be attached again while running");
        r.down[2] = false;
        md_run(&r, 3, 500);
        CHECK(near(last(r.out[0], 0, 0), 0.5f), "and its signal comes back");

        r.down[1] = true; // unplugged without warning: no detach
        md_run(&r, 3, 300);
        CHECK(near(last(r.out[0], 0, 0), 0.3f), "a device that just stops fades out on its own");
        ar_engine_take_device_stats(r.e, 2, &st);
        CHECK(st.input.underruns == 0, "and the others still don't notice");
        md_free(&r);
    }

    printf("a device at another rate\n");
    {
        md_rig r = md_make(3, 44100);
        ar_device_stats st;
        ar_engine_take_device_stats(r.e, 2, &st);
        CHECK(!st.can_be_master, "a 44.1 kHz device can't lead a 48 kHz mix");
        md_run(&r, 3, 200);
        r.down[0] = true;
        r.down[1] = true;
        md_run(&r, 3, 300);
        CHECK(ar_engine_master(r.e) == 0, "so it never takes over, even when it's the only one left");
        md_free(&r);
    }
}

// Rig resembling the real thing, on one device (1500 frames: deliberately not a
// multiple of the block size). Device channels count across its streams:
//   in  0-1: interface (0 = mic)   in 2-3: piano (L, R)   in 4-5: Zoom loopback
//   out 0-1: "To Zoom" loopback    out 2-3: headphones    out 4: a mono output
enum { FRAMES = 1500 };

int main(void) {
    const int inChans[] = { 2, 2, 2 };
    const int outChans[] = { 2, 2, 1 };
    AudioBufferList *in = make_list(3, inChans, FRAMES);
    AudioBufferList *out = make_list(3, outChans, FRAMES);
    fill(in, 0, 0, 0.5f);  // mic
    fill(in, 1, 0, 0.3f);  // piano L
    fill(in, 1, 1, 0.1f);  // piano R
    fill(in, 2, 0, 0.1f);  // zoom L
    fill(in, 2, 1, 0.1f);  // zoom R

    ar_engine *e = ar_engine_create();
    one_device(e, FRAMES);
    ar_engine_set_input_map(e, 0, 1, 0, 0, -1, -1); // mic, mono
    ar_engine_set_input_map(e, 1, 2, 0, 2, 0, 3);   // piano, stereo
    ar_engine_set_input_map(e, 2, 2, 0, 4, 0, 5);   // zoom, stereo
    ar_engine_set_output_map(e, 0, 2, 0, 0, 0, 1);  // to zoom
    ar_engine_set_output_map(e, 1, 2, 0, 2, 0, 3);  // headphones
    ar_engine_set_output_map(e, 2, 1, 0, 4, -1, -1); // a mono output
    ar_engine_prepare(e);

    printf("routing\n");
    run(e, in, out, 5);
    CHECK(last(out, 0, 0) == 0.0f && last(out, 1, 0) == 0.0f, "nothing routed -> silence");

    ar_engine_set_route(e, 0, 0, 1.0f); // mic -> to zoom
    process(e, in, out);
    CHECK(at(out, 0, 0, 0) < 0.05f && at(out, 0, 0, 0) >= 0.0f, "a new route fades in (no click)");
    run(e, in, out, 60);
    CHECK(near(last(out, 0, 0), 0.5f) && near(last(out, 0, 1), 0.5f), "mono mic lands on both sides of a stereo output");
    CHECK(near(at(out, 0, 0, 0), 0.5f), "settled gain is flat across the buffer");
    CHECK(last(out, 1, 0) == 0.0f, "unrouted output stays silent");

    ar_engine_set_route(e, 1, 1, 1.0f); // piano -> headphones
    run(e, in, out, 60);
    CHECK(near(last(out, 1, 0), 0.3f) && near(last(out, 1, 1), 0.1f), "stereo piano keeps left and right");

    ar_engine_set_route(e, 1, 2, 1.0f); // piano -> mono output
    run(e, in, out, 60);
    CHECK(near(last(out, 2, 0), 0.2f), "stereo into a mono output is averaged");

    ar_engine_set_route(e, 2, 0, 1.0f); // zoom -> to zoom (sums with mic)
    run(e, in, out, 60);
    CHECK(near(last(out, 0, 0), 0.6f), "two inputs into one output sum");
    ar_engine_set_route(e, 2, 0, 0.0f);

    printf("gain and mute\n");
    ar_engine_set_input_gain(e, 0, 0.5f);
    run(e, in, out, 60);
    CHECK(near(last(out, 0, 0), 0.25f), "input gain applies");
    ar_engine_set_input_gain(e, 0, 1.0f);
    ar_engine_set_output_gain(e, 0, 0.5f);
    run(e, in, out, 60);
    CHECK(near(last(out, 0, 0), 0.25f), "output gain applies");
    ar_engine_set_output_gain(e, 0, 1.0f);
    ar_engine_set_input_mute(e, 0, true);
    run(e, in, out, 60);
    CHECK(last(out, 0, 0) == 0.0f, "input mute silences it");
    ar_engine_set_input_mute(e, 0, false);
    ar_engine_set_output_mute(e, 1, true);
    run(e, in, out, 60);
    CHECK(last(out, 1, 0) == 0.0f, "output mute silences it");
    ar_engine_set_output_mute(e, 1, false);
    ar_engine_set_route(e, 0, 0, NAN);
    run(e, in, out, 60);
    CHECK(last(out, 0, 0) == 0.0f, "a NaN gain is treated as off");
    ar_engine_set_route(e, 0, 0, 1.0f);

    printf("meters\n");
    run(e, in, out, 60);
    float p = ar_engine_take_input_peak(e, 0, 0);
    CHECK(near(p, 0.5f), "input meter reads the mic level");
    CHECK(ar_engine_take_input_peak(e, 0, 0) == 0.0f, "taking a peak resets it");
    run(e, in, out, 1);
    CHECK(near(ar_engine_take_output_peak(e, 1, 1), 0.1f), "output meter reads the piano right channel");

    printf("safety\n");
    ar_engine_set_input_gain(e, 0, 4.0f); // 0.5 * 4 = 2.0 -> must be clipped
    uint64_t clipsBefore = ar_engine_clip_count(e);
    run(e, in, out, 60);
    CHECK(last(out, 0, 0) <= 1.0f && last(out, 0, 0) > 0.95f, "overs are soft-clipped to <= 1.0");
    CHECK(ar_engine_clip_count(e) > clipsBefore, "clip events are counted");
    ar_engine_set_input_gain(e, 0, 1.0f);

    fill(in, 0, 0, NAN);
    run(e, in, out, 5);
    CHECK(last(out, 0, 0) == 0.0f, "NaN on an input never reaches an output");
    fill(in, 0, 0, 0.5f);

    ar_engine_clear_topology(e);
    one_device(e, FRAMES);
    ar_engine_set_input_map(e, 0, 2, 7, 0, 0, 9);  // undeclared device / nonexistent channel
    ar_engine_set_output_map(e, 0, 2, 0, 0, 5, 0);
    ar_engine_prepare(e);
    ar_engine_set_route(e, 0, 0, 1.0f);
    run(e, in, out, 10);
    CHECK(last(out, 0, 0) == 0.0f, "bad channel references are silent, not a crash");

    ar_engine_process(e, 0, clock_ns, NULL, out);
    ar_engine_process(e, 0, clock_ns, in, NULL);
    ar_engine_process(e, 0, clock_ns, NULL, NULL);
    ar_engine_process(e, 99, clock_ns, in, out);
    CHECK(1, "missing buffer lists and unknown devices are survived");

    // Output buffer shorter than the input: must not write past its end.
    const int oneBuf[] = { 2 };
    AudioBufferList *shortOut = make_list(1, oneBuf, 100);
    ar_engine_clear_topology(e);
    one_device(e, FRAMES);
    ar_engine_set_input_map(e, 0, 1, 0, 0, -1, -1);
    ar_engine_set_output_map(e, 0, 2, 0, 0, 0, 1);
    ar_engine_prepare(e);
    run(e, in, shortOut, 60);
    CHECK(near(last(shortOut, 0, 0), 0.5f), "mismatched buffer sizes stay in bounds");
    free_list(shortOut);

    printf("topology\n");
    CHECK(ar_engine_set_input_map(e, 99, 1, 0, 0, -1, -1) == false, "out-of-range slot is refused");
    CHECK(ar_engine_callback_count(e) > 0, "callbacks are counted");

    ar_engine_destroy(e);
    free_list(in);
    free_list(out);

    test_effects();
    test_diagnostics();
    test_devices();

    if (failures) {
        printf("\n%d FAILED\n", failures);
        return 1;
    }
    printf("\nall passed\n");
    return 0;
}
