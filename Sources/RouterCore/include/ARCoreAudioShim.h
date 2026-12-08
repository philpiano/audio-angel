// The handful of Core Audio types RouterCore needs, for building and testing the
// engine on machines without Core Audio (the hardware glue is macOS-only).
#ifndef AR_COREAUDIO_SHIM_H
#define AR_COREAUDIO_SHIM_H

#ifndef __APPLE__
#include <stdint.h>

typedef uint32_t UInt32;
typedef int32_t OSStatus;
typedef UInt32 AudioObjectID;
typedef void *AudioDeviceIOProcID;

typedef struct AudioBuffer {
    UInt32 mNumberChannels;
    UInt32 mDataByteSize;
    void *mData;
} AudioBuffer;

typedef struct AudioBufferList {
    UInt32 mNumberBuffers;
    AudioBuffer mBuffers[1];
} AudioBufferList;

enum { noErr = 0 };
#define kAudioObjectUnknown 0u
#define kAudioHardwareIllegalOperationError ((OSStatus)0x6E6F7065) /* 'nope' */
#define kAudioHardwareBadDeviceError ((OSStatus)0x21646576)        /* '!dev' */
#endif

#endif
