// DriftSim — soak test for ARPort without any audio hardware.
//
// Simulates audio devices running on their own, slightly wrong clocks (ppm
// offsets), at different sample rates and block sizes, with callback timing
// jitter, and pushes a sine through ARPorts between them for hours of
// simulated time. Checks, after a short settling time:
//   * no underruns, overruns or resyncs, and the port never restarts
//   * the output is a clean, continuous sine (sample-by-sample check, so a
//     single dropped, repeated or garbled sample is caught)
//   * the level is right, the ratio has locked onto the true clock ratio, and
//     the fill level sits on its target
// The fault scenarios check that a device that stops only silences its own
// port, and that the port comes back by itself.
//
//   DriftSim                 every scenario, 10 simulated minutes each
//   DriftSim --hours 3       every scenario, 3 simulated hours each

#include "ARPort.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

#define MAX_DEV 4
#define MAX_PORTS 4
#define CH 2
#define AMP 0.5
#define WARMUP_S 30.0

typedef struct {
    const char *name;
    double rate, ppm;      // nominal rate, and how wrong its clock is
    uint32_t block;
    double jitter_s;       // callbacks run up to this late (the timestamp stays exact)
    double down_from, down_to; // no callbacks at all in this window (unplugged / stalled)
    // state
    uint64_t k;
    double t0, exec;
} sim_dev;

typedef struct {
    int wdev, rdev;
    double freq;
    double expect_underruns; // in fault scenarios
    // state
    ar_port *p;
    double phase;
    double prev[2][CH];
    int have;
    double max_res, min_head;
    uint64_t gap_blocks, checked;
    double sumsq;
    uint64_t n;
} sim_port;

typedef struct {
    const char *name;
    int ndev, nport;
    sim_dev dev[MAX_DEV];
    sim_port port[MAX_PORTS];
} scenario;

static uint64_t rng = 0x9E3779B97F4A7C15ull;
static double urand(void) { // xorshift64*, [0,1)
    rng ^= rng >> 12; rng ^= rng << 25; rng ^= rng >> 27;
    return (double)((rng * 0x2545F4914F6CDD1Dull) >> 11) * (1.0 / 9007199254740992.0);
}

static double true_rate(const sim_dev *d) { return d->rate * (1.0 + d->ppm * 1e-6); }
static double ideal_time(const sim_dev *d, uint64_t k) { return d->t0 + (double)k * d->block / true_rate(d); }

static void schedule(sim_dev *d) {
    for (;;) {
        const double t = ideal_time(d, d->k);
        if (t >= d->down_from && t < d->down_to) { d->k++; continue; } // silent while down
        d->exec = t + urand() * d->jitter_s;
        return;
    }
}

static uint64_t ns(double t) {
    t += (urand() - 0.5) * 60e-6; // timestamps carry a little noise of their own
    return t <= 0 ? 0 : (uint64_t)(t * 1e9);
}

static int failures = 0;
#define CHECK(cond, ...) do { if (cond) { printf("    ok    "); } else { printf("    FAIL  "); failures++; } printf(__VA_ARGS__); printf("\n"); } while (0)

static void run(scenario *s, double seconds) {
    printf("\n%s  (%.0f simulated min)\n", s->name, seconds / 60.0);
    for (int i = 0; i < s->ndev; i++) {
        sim_dev *d = &s->dev[i];
        d->k = 0;
        d->t0 = urand() * 0.01; // devices start out of phase
        schedule(d);
        printf("    device %-10s %6.0f Hz %+6.0f ppm  block %4u  jitter %.1f ms%s\n", d->name, d->rate, d->ppm,
               d->block, d->jitter_s * 1e3, d->down_to > d->down_from ? "  (goes away for a while)" : "");
    }
    for (int i = 0; i < s->nport; i++) {
        sim_port *sp = &s->port[i];
        const sim_dev *w = &s->dev[sp->wdev], *r = &s->dev[sp->rdev];
        sp->p = ar_port_create(CH, w->rate, r->rate, w->block, r->block);
        if (!sp->p) { printf("    FAIL  could not create port\n"); failures++; return; }
    }

    static float buf[CH][16384];
    const clock_t began = clock();
    for (;;) {
        int di = 0;
        for (int i = 1; i < s->ndev; i++) if (s->dev[i].exec < s->dev[di].exec) di = i;
        sim_dev *d = &s->dev[di];
        const double t = ideal_time(d, d->k);
        if (t > seconds) break;
        const uint64_t now = ns(t);

        for (int i = 0; i < s->nport; i++) {
            sim_port *sp = &s->port[i];
            const float *src[CH];
            float *dst[CH];
            const uint32_t stride[CH] = { 1, 1 };
            if (sp->wdev == di) {
                const double inc = 2.0 * M_PI * sp->freq / d->rate; // the sine, sampled by this device
                for (uint32_t k = 0; k < d->block; k++) {
                    for (int c = 0; c < CH; c++) buf[c][k] = (float)(AMP * sin(sp->phase + 0.7 * c));
                    sp->phase = fmod(sp->phase + inc, 2.0 * M_PI);
                }
                for (int c = 0; c < CH; c++) src[c] = buf[c];
                ar_port_write(sp->p, src, stride, d->block, now);
            }
            if (sp->rdev == di) {
                for (int c = 0; c < CH; c++) dst[c] = buf[c];
                const bool real = ar_port_read(sp->p, dst, stride, d->block, now);
                const sim_dev *w = &s->dev[sp->wdev];
                // What a perfect converter would produce: the writer's sine, at the
                // writer's true rate, heard on the reader's true clock.
                const double omega = 2.0 * M_PI * sp->freq / w->rate * true_rate(w) / true_rate(d);
                const double c2 = 2.0 * cos(omega);
                if (t >= WARMUP_S) {
                    if (!real) sp->gap_blocks++;
                    for (uint32_t k = 0; k < d->block; k++) {
                        for (int c = 0; c < CH; c++) {
                            const double y = buf[c][k];
                            if (real && sp->have >= 2) {
                                const double res = fabs(y + sp->prev[1][c] - c2 * sp->prev[0][c]);
                                if (res > sp->max_res) sp->max_res = res;
                            }
                            sp->prev[1][c] = sp->prev[0][c];
                            sp->prev[0][c] = y;
                        }
                        if (real) { sp->sumsq += (double)buf[0][k] * buf[0][k]; sp->n++; }
                        sp->have = real ? sp->have + 1 : 0;
                    }
                    if (real) sp->checked++;
                    ar_port_stats st;
                    ar_port_take_stats(sp->p, &st);
                    if (st.min_headroom_ms >= 0.0 && (sp->min_head == 0.0 || st.min_headroom_ms < sp->min_head))
                        sp->min_head = st.min_headroom_ms;
                } else {
                    sp->have = 0;
                }
            }
        }
        d->k++;
        schedule(d);
    }
    const double cpu = (double)(clock() - began) / CLOCKS_PER_SEC;

    for (int i = 0; i < s->nport; i++) {
        sim_port *sp = &s->port[i];
        const sim_dev *w = &s->dev[sp->wdev], *r = &s->dev[sp->rdev];
        ar_port_stats st;
        ar_port_take_stats(sp->p, &st);
        const double truth = true_rate(r) / true_rate(w);
        const double ratio_err_ppm = (st.ratio / truth - 1.0) * 1e6;
        const double rms = sp->n ? sqrt(sp->sumsq / (double)sp->n) : 0.0;
        printf("  port %s -> %s: ratio %.8f (true %.8f, off by %.2f ppm, steering %+.1f ppm)\n", w->name, r->name,
               st.ratio, truth, ratio_err_ppm, st.correction_ppm);
        printf("    fill %.2f ms, target %.2f ms, least left after a read %.2f ms, underruns %llu, overruns %llu, resyncs %llu, starts %llu\n",
               st.fill_ms, st.target_ms, sp->min_head, (unsigned long long)st.underruns, (unsigned long long)st.overruns,
               (unsigned long long)st.resyncs, (unsigned long long)st.primes);
        if (sp->expect_underruns > 0) {
            CHECK(st.underruns == (uint64_t)sp->expect_underruns, "ran dry exactly once, when its device went away");
            CHECK(st.primes == st.underruns + 1, "came back by itself (%llu starts)", (unsigned long long)st.primes);
        } else {
            CHECK(st.underruns == 0 && st.overruns == 0 && st.resyncs == 0, "no underruns, overruns or resyncs");
            CHECK(st.primes == 1, "started once and never restarted");
            CHECK(sp->gap_blocks == 0, "no silent or faded blocks after settling (%llu)", (unsigned long long)sp->gap_blocks);
        }
        CHECK(sp->max_res < 2e-3, "clean continuous sine, worst sample error %.1e", sp->max_res);
        CHECK(fabs(rms / (AMP / sqrt(2.0)) - 1.0) < 0.01, "level right (rms %.4f)", rms);
        CHECK(fabs(ratio_err_ppm) < 5.0, "ratio locked to the true clock ratio within 5 ppm");
        CHECK(fabs(st.fill_ms - st.target_ms) < 0.5, "fill level on target");
        ar_port_destroy(sp->p);
    }
    printf("    (%.1f s of CPU for %.0f s of audio)\n", cpu, seconds);
}

// The glitch check must actually catch glitches: one dropped or repeated sample
// in an otherwise perfect sine has to stand far above the 2e-3 threshold.
static void detector_self_test(void) {
    printf("glitch detector\n");
    const double omega = 2.0 * M_PI * 997.0 / 48000.0, c2 = 2.0 * cos(omega);
    for (int kind = 0; kind < 2; kind++) {
        double y[400], worst = 0.0;
        int j = 0;
        for (int i = 0; i < 400; i++) {
            if (i == 200) j += kind == 0 ? 1 : -1; // drop one sample / repeat one sample
            y[i] = AMP * sin(omega * j++);
        }
        for (int i = 2; i < 400; i++) {
            const double res = fabs(y[i] + y[i - 2] - c2 * y[i - 1]);
            if (res > worst) worst = res;
        }
        CHECK(worst > 2e-3 * 5, "a %s sample is caught (error %.1e)", kind == 0 ? "dropped" : "repeated", worst);
    }
}

int main(int argc, char **argv) {
    double seconds = 600.0;
    for (int i = 1; i + 1 < argc; i++)
        if (!strcmp(argv[i], "--hours")) seconds = atof(argv[i + 1]) * 3600.0;
    if (seconds < WARMUP_S * 3) seconds = WARMUP_S * 3;
    detector_self_test();

    const double J = 0.0005; // half a millisecond of callback jitter: ordinary for USB
    scenario all[] = {
        { "Two 48 kHz devices 200 ppm apart (interface in, master out)", 2, 1,
          { { "SSL", 48000, -100, 128, J, 0, 0 }, { "Focusrite", 48000, +100, 128, J, 0, 0 } },
          { { 0, 1, 997.0, 0 } } },
        { "Digital piano 44.1 kHz into a 48 kHz master, big blocks", 2, 1,
          { { "Piano", 44100, +60, 512, J, 0, 0 }, { "SSL", 48000, -40, 128, J, 0, 0 } },
          { { 0, 1, 1234.5, 0 } } },
        { "48 kHz master out to the 44.1 kHz piano", 2, 1,
          { { "SSL", 48000, -40, 128, J, 0, 0 }, { "Piano", 44100, +60, 512, J, 0, 0 } },
          { { 0, 1, 440.0, 0 } } },
        { "Loopback (BlackHole) at 512 against a 64-frame master, 1 ms jitter", 2, 2,
          { { "BlackHole", 48000, 0, 512, 0.001, 0, 0 }, { "SSL", 48000, +35, 64, 0.0003, 0, 0 } },
          { { 0, 1, 3001.0, 0 }, { 1, 0, 777.0, 0 } } },
        { "Worst case: ±100 ppm, 44.1/48 kHz, both directions at once", 3, 4,
          { { "Focusrite", 48000, +100, 128, J, 0, 0 }, { "Piano", 44100, -100, 256, J, 0, 0 },
            { "BlackHole", 48000, 0, 512, J, 0, 0 } },
          { { 1, 0, 523.25, 0 }, { 0, 1, 659.25, 0 }, { 2, 0, 880.0, 0 }, { 0, 2, 1046.5, 0 } } },
        { "Fault: the piano disappears for 2 s; the loopback must not notice", 3, 2,
          { { "Focusrite", 48000, +20, 128, J, 0, 0 }, { "Piano", 44100, -50, 512, J, 120.0, 122.0 },
            { "BlackHole", 48000, 0, 512, J, 0, 0 } },
          { { 1, 0, 300.0, 1 }, { 2, 0, 1500.0, 0 } } },
    };
    for (size_t i = 0; i < sizeof all / sizeof all[0]; i++) run(&all[i], seconds);

    if (failures) {
        printf("\n%d FAILED\n", failures);
        return 1;
    }
    printf("\nall passed\n");
    return 0;
}
