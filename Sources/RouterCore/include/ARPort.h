// ARPort — carries audio from one clock to another without dropouts.
//
// A port is a lock-free ring buffer between two threads that run on different
// clocks (two audio devices), with a resampler on the reading side. The reader
// steers the resampling ratio with a slow PI control loop that keeps the ring
// at a target fill level, so it continuously follows the drift between the two
// clocks (a few ppm between "identical" devices, or a real rate difference such
// as 44.1 kHz into 48 kHz). Samples are never dropped or duplicated to stay in
// sync: the stream is resampled.
//
// If the writer stops (device unplugged, stalled), the reader fades out to
// silence on its own and waits until enough audio has arrived again, then fades
// back in. Nothing outside the port needs to know or react.
//
// Threading: exactly one writer thread and one reader thread at a time. The
// writer and reader may each be handed to a different thread, as long as the
// hand-over itself is ordered (the engine does it under its mix lock).
// ar_port_write / ar_port_read / ar_port_restart never allocate, lock, log or
// block. Create and destroy only off the audio threads.
//
// Plain C11, no Core Audio, so it is tested on any machine.

#ifndef AR_PORT_H
#define AR_PORT_H

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct ar_port ar_port;

enum { AR_PORT_PRIMING = 0, AR_PORT_RUNNING = 1 };

// The most frames one ar_port_read call delivers internally; longer reads are split.
#define AR_PORT_MAX_READ 4096

typedef struct {
    uint64_t underruns;     // the reader needed audio that hadn't arrived (audible gap)
    uint64_t overruns;      // the writer found the ring full and audio was dropped (events)
    uint64_t resyncs;       // the fill level ran far too high and was cut back (audible jump)
    uint64_t primes;        // times the port (re)started from silence
    double ratio;           // current resampling ratio, output frames per input frame
    double nominal_ratio;   // what the ratio would be with perfect clocks
    double correction_ppm;  // how far the control loop is steering from nominal
    double fill_ms;         // smoothed fill level
    double target_ms;       // the fill level the loop aims for
    double min_headroom_ms; // lowest fill seen just after a read since the last take (−1: no reads)
    int state;              // AR_PORT_PRIMING or AR_PORT_RUNNING
} ar_port_stats;

// writer_rate / reader_rate: nominal sample rates of the two sides.
// writer_block / reader_block: the largest number of frames each side moves per call.
// Returns NULL if allocation fails or a parameter is out of range.
ar_port *ar_port_create(int channels, double writer_rate, double reader_rate,
                        uint32_t writer_block, uint32_t reader_block);
void ar_port_destroy(ar_port *p);
int ar_port_channels(const ar_port *p);

// Writer side. src[c] points at channel c's first sample and stride[c] is the
// distance between its samples, in floats. A NULL src or src[c] writes silence.
// now_ns: when this block was captured, on a clock shared with the reader
// (Core Audio host time in nanoseconds).
void ar_port_write(ar_port *p, const float *const *src, const uint32_t *stride, uint32_t frames, uint64_t now_ns);

// Reader side. Always writes `frames` frames to dst (silence when it has none).
// A NULL dst[c] skips that channel. Returns true if every frame was real audio
// at full level (not silence and not part of a fade).
bool ar_port_read(ar_port *p, float *const *dst, const uint32_t *stride, uint32_t frames, uint64_t now_ns);

// Reader side: drop what is buffered and start again from silence. Called by a
// thread taking over as reader so it never plays audio queued for its predecessor.
void ar_port_restart(ar_port *p);

// Any thread. Counters are totals; min_headroom_ms resets on each call.
void ar_port_take_stats(ar_port *p, ar_port_stats *out);
// The same, without resetting anything.
void ar_port_peek_stats(ar_port *p, ar_port_stats *out);

#ifdef __cplusplus
}
#endif

#endif
