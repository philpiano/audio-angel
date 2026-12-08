// Hardware glue: one Core Audio IOProc per device, each feeding ar_engine_process.
// Elsewhere (tests on Linux) the hooks do nothing and the tests drive
// ar_engine_process themselves.

#include "router_internal.h"

#ifdef __APPLE__

static OSStatus ar_ioproc(AudioObjectID device, const AudioTimeStamp *now,
                          const AudioBufferList *inData, const AudioTimeStamp *inTime,
                          AudioBufferList *outData, const AudioTimeStamp *outTime,
                          void *ctx) {
    (void)device; (void)inTime; (void)outTime;
    ar_dev *dv = ctx;
    // The cycle's host time: smooth, and on the clock every device shares.
    const uint64_t ticks = (now && (now->mFlags & kAudioTimeStampHostTimeValid)) ? now->mHostTime : ar_host_ticks();
    ar_engine_process(dv->e, dv->index, ar_ticks_to_ns(ticks), inData, outData);
    return noErr;
}

OSStatus ar_hal_start_device(ar_engine *e, int d) {
    ar_dev *dv = &e->dev[d];
    if (dv->hal_running) return noErr;
    if (dv->id == kAudioObjectUnknown) return kAudioHardwareBadDeviceError;
    AudioDeviceIOProcID proc = NULL;
    OSStatus s = AudioDeviceCreateIOProcID(dv->id, ar_ioproc, dv, &proc);
    if (s != noErr) return s;
    s = AudioDeviceStart(dv->id, proc);
    if (s != noErr) {
        AudioDeviceDestroyIOProcID(dv->id, proc);
        return s;
    }
    dv->proc = proc;
    dv->hal_running = true;
    return noErr;
}

void ar_hal_stop_device(ar_engine *e, int d) {
    ar_dev *dv = &e->dev[d];
    if (!dv->hal_running) return;
    // Called off the IOProc, AudioDeviceStop returns once the proc has stopped
    // running. If the device has vanished it may fail; clean up anyway.
    AudioDeviceStop(dv->id, dv->proc);
    AudioDeviceDestroyIOProcID(dv->id, dv->proc);
    dv->proc = NULL;
    dv->hal_running = false;
}

#else

OSStatus ar_hal_start_device(ar_engine *e, int d) {
    e->dev[d].hal_running = true;
    return noErr;
}

void ar_hal_stop_device(ar_engine *e, int d) { e->dev[d].hal_running = false; }

#endif
