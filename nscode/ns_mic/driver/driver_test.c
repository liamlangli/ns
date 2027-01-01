#include "ns_mic_driver.h"

#include <CoreAudio/AudioServerPlugIn.h>
#include <CoreFoundation/CoreFoundation.h>
#include <dlfcn.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef void *(*create_fn)(CFAllocatorRef, CFUUIDRef);

static void fail(const char *msg) {
    fprintf(stderr, "FAIL: %s\n", msg);
    exit(1);
}

static void check(int cond, const char *msg) {
    if (!cond) fail(msg);
    printf("PASS: %s\n", msg);
}

int main(int argc, char **argv) {
    const char *path = (argc > 1) ? argv[1] : "nscode/ns_mic/.bin/NSMicDriver.driver/Contents/MacOS/NSMicDriver";
    void *lib = dlopen(path, RTLD_NOW | RTLD_LOCAL);
    if (!lib) {
        fprintf(stderr, "dlopen(%s): %s\n", path, dlerror());
        return 1;
    }
    create_fn create = (create_fn)dlsym(lib, "NSMicDriver_Create");
    check(create != NULL, "resolved NSMicDriver_Create");

    void *raw = create(kCFAllocatorDefault, kAudioServerPlugInTypeUUID);
    check(raw != NULL, "factory returned driver instance");

    AudioServerPlugInDriverRef drv = NULL;
    HRESULT hr = (*(AudioServerPlugInDriverRef)raw)->QueryInterface(
        raw, CFUUIDGetUUIDBytes(kAudioServerPlugInDriverInterfaceUUID), (LPVOID *)&drv);
    check(hr == S_OK && drv != NULL, "QueryInterface returned AudioServerPlugInDriverInterface");

    AudioServerPlugInHostInterface host_if;
    memset(&host_if, 0, sizeof(host_if));
    check((*drv)->Initialize(drv, &host_if) == 0, "Initialize succeeded");

    // Verify plugin translates UID to device object ID.
    CFStringRef uid = CFSTR(NS_MIC_DEVICE_UID);
    AudioObjectID dev = kAudioObjectUnknown;
    UInt32 sz = sizeof(dev);
    AudioObjectPropertyAddress addr = { kAudioPlugInPropertyTranslateUIDToDevice, kAudioObjectPropertyScopeGlobal, 0 };
    check((*drv)->GetPropertyData(drv, kAudioObjectPlugInObject, 0, &addr, sizeof(uid), &uid, sizeof(dev), &sz, &dev) == 0 && dev == 2,
          "TranslateUIDToDevice returned device 2");

    // Verify device name and stream format.
    CFStringRef name = NULL;
    sz = sizeof(name);
    addr = (AudioObjectPropertyAddress){ kAudioObjectPropertyName, kAudioObjectPropertyScopeGlobal, 0 };
    check((*drv)->GetPropertyData(drv, dev, 0, &addr, 0, NULL, sizeof(name), &sz, &name) == 0 &&
          name && CFStringCompare(name, CFSTR(NS_MIC_DEVICE_NAME), 0) == kCFCompareEqualTo,
          "Device name is ns_mic");
    if (name) CFRelease(name);

    AudioStreamBasicDescription asbd;
    sz = sizeof(asbd);
    addr = (AudioObjectPropertyAddress){ kAudioStreamPropertyVirtualFormat, kAudioObjectPropertyScopeGlobal, 0 };
    check((*drv)->GetPropertyData(drv, 3, 0, &addr, 0, NULL, sizeof(asbd), &sz, &asbd) == 0 &&
          asbd.mSampleRate == 48000.0 && asbd.mChannelsPerFrame == 1 && asbd.mBitsPerChannel == 32,
          "Input stream is 48kHz mono Float32");

    // Push 480 frames of known 1 kHz sine wave.
    const uint32_t frames = 480;
    uint8_t pkt[sizeof(ns_mic_pcm_packet_hdr) + 480 * sizeof(float)];
    ns_mic_pcm_packet_hdr hdr = { NS_MIC_MAGIC, NS_MIC_VERSION, 48000, frames };
    memcpy(pkt, &hdr, sizeof(hdr));
    float *src = (float *)(pkt + sizeof(hdr));
    for (uint32_t i = 0; i < frames; ++i) {
        src[i] = 0.5f * sinf(2.0f * 3.14159265358979f * 1000.0f * (float)i / 48000.0f);
    }
    CFDataRef cf_pkt = CFDataCreate(kCFAllocatorDefault, pkt, (CFIndex)sizeof(pkt));
    addr = (AudioObjectPropertyAddress){ NS_MIC_PROP_PCM, kAudioObjectPropertyScopeGlobal, 0 };
    check((*drv)->SetPropertyData(drv, dev, 0, &addr, 0, NULL, sizeof(cf_pkt), &cf_pkt) == 0,
          "SetPropertyData('nspc') accepted 480 PCM frames");
    CFRelease(cf_pkt);

    // Start IO and verify WillDoIOOperation / GetZeroTimeStamp.
    check((*drv)->StartIO(drv, dev, 1) == 0, "StartIO succeeded");
    Boolean will_do = false, in_place = false;
    check((*drv)->WillDoIOOperation(drv, dev, 1, kAudioServerPlugInIOOperationReadInput, &will_do, &in_place) == 0 &&
          will_do && in_place,
          "WillDoIOOperation supports in-place ReadInput");
    Float64 sample_time = 0.0;
    UInt64 host_time = 0, seed = 0;
    check((*drv)->GetZeroTimeStamp(drv, dev, 1, &sample_time, &host_time, &seed) == 0 && seed == 1 && host_time > 0,
          "GetZeroTimeStamp returned valid anchor");

    // Read back 240 frames and verify bit-exact match.
    float out[240];
    memset(out, 0, sizeof(out));
    AudioServerPlugInIOCycleInfo cycle;
    memset(&cycle, 0, sizeof(cycle));
    check((*drv)->DoIOOperation(drv, dev, 3, 1, kAudioServerPlugInIOOperationReadInput, 240, &cycle, out, NULL) == 0,
          "DoIOOperation(ReadInput) succeeded (first 240)");
    float max_err = 0.0f;
    for (uint32_t i = 0; i < 240; ++i) {
        float err = fabsf(out[i] - src[i]);
        if (err > max_err) max_err = err;
    }
    check(max_err == 0.0f, "First 240 frames are bit-exact");

    // Check status telemetry ('nsst').
    CFDataRef cf_st = NULL;
    sz = sizeof(cf_st);
    addr = (AudioObjectPropertyAddress){ NS_MIC_PROP_STATUS, kAudioObjectPropertyScopeGlobal, 0 };
    check((*drv)->GetPropertyData(drv, dev, 0, &addr, 0, NULL, sizeof(cf_st), &sz, &cf_st) == 0 && cf_st != NULL,
          "GetPropertyData('nsst') returned status");
    ns_mic_driver_status st;
    memcpy(&st, CFDataGetBytePtr(cf_st), sizeof(st));
    CFRelease(cf_st);
    check(st.magic == NS_MIC_MAGIC && st.active_clients == 1 && st.ring_fill_frames == 240 && st.total_read_frames == 240,
          "Driver status matches active_clients=1, ring_fill=240, total_read=240");

    // Read remaining 240 frames, then trigger underrun fade to silence.
    check((*drv)->DoIOOperation(drv, dev, 3, 1, kAudioServerPlugInIOOperationReadInput, 240, &cycle, out, NULL) == 0,
          "DoIOOperation(ReadInput) succeeded (second 240)");
    check((*drv)->DoIOOperation(drv, dev, 3, 1, kAudioServerPlugInIOOperationReadInput, 240, &cycle, out, NULL) == 0,
          "DoIOOperation(ReadInput) succeeded on empty ring (underrun fade)");
    check(out[239] == 0.0f, "Underrun smoothly faded tail to 0.0");

    // Flush command.
    ns_mic_control_cmd cmd = { NS_MIC_MAGIC, NS_MIC_CMD_FLUSH };
    CFDataRef cf_cmd = CFDataCreate(kCFAllocatorDefault, (const UInt8 *)&cmd, (CFIndex)sizeof(cmd));
    addr = (AudioObjectPropertyAddress){ NS_MIC_PROP_CONTROL, kAudioObjectPropertyScopeGlobal, 0 };
    check((*drv)->SetPropertyData(drv, dev, 0, &addr, 0, NULL, sizeof(cf_cmd), &cf_cmd) == 0,
          "SetPropertyData('nscf') flush succeeded");
    CFRelease(cf_cmd);

    check((*drv)->StopIO(drv, dev, 1) == 0, "StopIO succeeded");
    (*drv)->Release(drv);
    (*drv)->Release(raw);
    dlclose(lib);
    printf("ALL DRIVER TESTS PASSED\n");
    return 0;
}
