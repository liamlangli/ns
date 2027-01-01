#include "ns_mic_driver.h"

#include <CoreAudio/AudioServerPlugIn.h>
#include <CoreFoundation/CoreFoundation.h>
#include <mach/mach_time.h>
#include <math.h>
#include <pthread.h>
#include <stdatomic.h>
#include <string.h>

enum {
    kObjectID_PlugIn = kAudioObjectPlugInObject,
    kObjectID_Device = 2,
    kObjectID_Stream_Input = 3,
    kObjectID_Volume_Input_Master = 4,
    kObjectID_Mute_Input_Master = 5
};

static const AudioObjectPropertyElement kElemMain = 0;

static pthread_mutex_t g_state_lock = PTHREAD_MUTEX_INITIALIZER;
static AudioServerPlugInHostRef g_host = NULL;
static UInt32 g_ref_count = 0;
static UInt32 g_io_clients = 0;
static UInt64 g_number_time_stamps = 0;
static UInt64 g_anchor_host_time = 0;
static Float64 g_host_ticks_per_frame = 0.0;
static mach_timebase_info_data_t g_timebase;

static Float32 g_volume_scalar = 1.0f;
static UInt32 g_mute = 0;
static Float32 g_last_sample = 0.0f;

static float g_ring[NS_MIC_RING_CAPACITY];
static _Atomic uint32_t g_ring_wr;
static _Atomic uint32_t g_ring_rd;
static _Atomic uint64_t g_last_write_host_time;
static _Atomic uint64_t g_total_read_frames;
static _Atomic uint32_t g_underruns;
static _Atomic uint32_t g_overruns;
static _Atomic int32_t g_active_clients_atomic;

static AudioStreamBasicDescription ns_mic_stream_asbd(void) {
    AudioStreamBasicDescription asbd;
    memset(&asbd, 0, sizeof(asbd));
    asbd.mSampleRate = NS_MIC_SAMPLE_RATE;
    asbd.mFormatID = kAudioFormatLinearPCM;
    asbd.mFormatFlags = kAudioFormatFlagIsFloat | kAudioFormatFlagIsPacked;
    asbd.mBytesPerPacket = sizeof(float) * NS_MIC_CHANNELS;
    asbd.mFramesPerPacket = 1;
    asbd.mBytesPerFrame = sizeof(float) * NS_MIC_CHANNELS;
    asbd.mChannelsPerFrame = NS_MIC_CHANNELS;
    asbd.mBitsPerChannel = 32;
    return asbd;
}

static uint64_t ns_mic_host_to_ns(uint64_t host_ticks) {
    if (g_timebase.denom == 0) {
        mach_timebase_info(&g_timebase);
    }
    return (host_ticks * g_timebase.numer) / g_timebase.denom;
}

static void ns_mic_ring_flush(void) {
    uint32_t wr = atomic_load_explicit(&g_ring_wr, memory_order_acquire);
    atomic_store_explicit(&g_ring_rd, wr, memory_order_release);
}

static void ns_mic_ring_write(const float *samples, uint32_t count) {
    if (!samples || count == 0) return;
    uint32_t wr = atomic_load_explicit(&g_ring_wr, memory_order_relaxed);
    uint32_t rd = atomic_load_explicit(&g_ring_rd, memory_order_acquire);
    uint32_t free_slots = NS_MIC_RING_CAPACITY - (wr - rd);
    if (count > free_slots) {
        atomic_fetch_add_explicit(&g_overruns, 1, memory_order_relaxed);
        uint32_t drop = count - free_slots;
        if (drop > NS_MIC_RING_CAPACITY) drop = NS_MIC_RING_CAPACITY;
        rd += drop;
        atomic_store_explicit(&g_ring_rd, rd, memory_order_release);
        if (count > NS_MIC_RING_CAPACITY) {
            samples += (count - NS_MIC_RING_CAPACITY);
            count = NS_MIC_RING_CAPACITY;
        }
    }
    uint32_t idx = wr & NS_MIC_RING_MASK;
    uint32_t first = NS_MIC_RING_CAPACITY - idx;
    if (count <= first) {
        memcpy(g_ring + idx, samples, (size_t)count * sizeof(float));
    } else {
        memcpy(g_ring + idx, samples, (size_t)first * sizeof(float));
        memcpy(g_ring, samples + first, (size_t)(count - first) * sizeof(float));
    }
    atomic_store_explicit(&g_ring_wr, wr + count, memory_order_release);
    atomic_store_explicit(&g_last_write_host_time, mach_absolute_time(), memory_order_release);
}

static Float32 ns_mic_volume_scalar_to_db(Float32 scalar) {
    if (scalar <= 0.0001f) return -96.0f;
    Float32 db = 20.0f * log10f(scalar);
    if (db < -96.0f) db = -96.0f;
    if (db > 0.0f) db = 0.0f;
    return db;
}

static Float32 ns_mic_volume_db_to_scalar(Float32 db) {
    if (db <= -96.0f) return 0.0f;
    if (db >= 0.0f) return 1.0f;
    return powf(10.0f, db / 20.0f);
}

// Forward declarations for the COM vtable.
static HRESULT STDMETHODCALLTYPE ns_mic_query_interface(void *in_driver, REFIID in_uuid, LPVOID *out_interface);
static ULONG STDMETHODCALLTYPE ns_mic_add_ref(void *in_driver);
static ULONG STDMETHODCALLTYPE ns_mic_release(void *in_driver);
static OSStatus ns_mic_initialize(AudioServerPlugInDriverRef in_driver, AudioServerPlugInHostRef in_host);
static OSStatus ns_mic_create_device(AudioServerPlugInDriverRef in_driver, CFDictionaryRef in_desc, const AudioServerPlugInClientInfo *in_client, AudioObjectID *out_device_id);
static OSStatus ns_mic_destroy_device(AudioServerPlugInDriverRef in_driver, AudioObjectID in_device_id);
static OSStatus ns_mic_add_device_client(AudioServerPlugInDriverRef in_driver, AudioObjectID in_device_id, const AudioServerPlugInClientInfo *in_client);
static OSStatus ns_mic_remove_device_client(AudioServerPlugInDriverRef in_driver, AudioObjectID in_device_id, const AudioServerPlugInClientInfo *in_client);
static OSStatus ns_mic_perform_device_config_change(AudioServerPlugInDriverRef in_driver, AudioObjectID in_device_id, UInt64 in_action, void *in_info);
static OSStatus ns_mic_abort_device_config_change(AudioServerPlugInDriverRef in_driver, AudioObjectID in_device_id, UInt64 in_action, void *in_info);
static Boolean ns_mic_has_property(AudioServerPlugInDriverRef in_driver, AudioObjectID in_object_id, pid_t in_client_pid, const AudioObjectPropertyAddress *in_address);
static OSStatus ns_mic_is_property_settable(AudioServerPlugInDriverRef in_driver, AudioObjectID in_object_id, pid_t in_client_pid, const AudioObjectPropertyAddress *in_address, Boolean *out_is_settable);
static OSStatus ns_mic_get_property_data_size(AudioServerPlugInDriverRef in_driver, AudioObjectID in_object_id, pid_t in_client_pid, const AudioObjectPropertyAddress *in_address, UInt32 in_qual_size, const void *in_qual, UInt32 *out_size);
static OSStatus ns_mic_get_property_data(AudioServerPlugInDriverRef in_driver, AudioObjectID in_object_id, pid_t in_client_pid, const AudioObjectPropertyAddress *in_address, UInt32 in_qual_size, const void *in_qual, UInt32 in_size, UInt32 *out_size, void *out_data);
static OSStatus ns_mic_set_property_data(AudioServerPlugInDriverRef in_driver, AudioObjectID in_object_id, pid_t in_client_pid, const AudioObjectPropertyAddress *in_address, UInt32 in_qual_size, const void *in_qual, UInt32 in_size, const void *in_data);
static OSStatus ns_mic_start_io(AudioServerPlugInDriverRef in_driver, AudioObjectID in_device_id, UInt32 in_client_id);
static OSStatus ns_mic_stop_io(AudioServerPlugInDriverRef in_driver, AudioObjectID in_device_id, UInt32 in_client_id);
static OSStatus ns_mic_get_zero_timestamp(AudioServerPlugInDriverRef in_driver, AudioObjectID in_device_id, UInt32 in_client_id, Float64 *out_sample_time, UInt64 *out_host_time, UInt64 *out_seed);
static OSStatus ns_mic_will_do_io_operation(AudioServerPlugInDriverRef in_driver, AudioObjectID in_device_id, UInt32 in_client_id, UInt32 in_op_id, Boolean *out_will_do, Boolean *out_in_place);
static OSStatus ns_mic_begin_io_operation(AudioServerPlugInDriverRef in_driver, AudioObjectID in_device_id, UInt32 in_client_id, UInt32 in_op_id, UInt32 in_io_buffer_frame_size, const AudioServerPlugInIOCycleInfo *in_cycle_info);
static OSStatus ns_mic_do_io_operation(AudioServerPlugInDriverRef in_driver, AudioObjectID in_device_id, AudioObjectID in_stream_id, UInt32 in_client_id, UInt32 in_op_id, UInt32 in_io_buffer_frame_size, const AudioServerPlugInIOCycleInfo *in_cycle_info, void *io_main_buffer, void *io_secondary_buffer);
static OSStatus ns_mic_end_io_operation(AudioServerPlugInDriverRef in_driver, AudioObjectID in_device_id, UInt32 in_client_id, UInt32 in_op_id, UInt32 in_io_buffer_frame_size, const AudioServerPlugInIOCycleInfo *in_cycle_info);

static AudioServerPlugInDriverInterface g_driver_interface = {
    NULL,
    ns_mic_query_interface,
    ns_mic_add_ref,
    ns_mic_release,
    ns_mic_initialize,
    ns_mic_create_device,
    ns_mic_destroy_device,
    ns_mic_add_device_client,
    ns_mic_remove_device_client,
    ns_mic_perform_device_config_change,
    ns_mic_abort_device_config_change,
    ns_mic_has_property,
    ns_mic_is_property_settable,
    ns_mic_get_property_data_size,
    ns_mic_get_property_data,
    ns_mic_set_property_data,
    ns_mic_start_io,
    ns_mic_stop_io,
    ns_mic_get_zero_timestamp,
    ns_mic_will_do_io_operation,
    ns_mic_begin_io_operation,
    ns_mic_do_io_operation,
    ns_mic_end_io_operation
};

static AudioServerPlugInDriverInterface *g_driver_ptr = &g_driver_interface;
static AudioServerPlugInDriverRef g_driver_ref = &g_driver_ptr;

void *NSMicDriver_Create(CFAllocatorRef in_allocator, CFUUIDRef in_requested_type_uuid) {
    (void)in_allocator;
    if (!in_requested_type_uuid || !CFEqual(in_requested_type_uuid, kAudioServerPlugInTypeUUID)) {
        return NULL;
    }
    ns_mic_add_ref(g_driver_ref);
    return g_driver_ref;
}

static HRESULT STDMETHODCALLTYPE ns_mic_query_interface(void *in_driver, REFIID in_uuid, LPVOID *out_interface) {
    if (in_driver != g_driver_ref || !out_interface) return kAudioHardwareBadObjectError;
    CFUUIDRef req = CFUUIDCreateFromUUIDBytes(NULL, in_uuid);
    if (!req) return E_NOINTERFACE;
    Boolean match = CFEqual(req, IUnknownUUID) || CFEqual(req, kAudioServerPlugInDriverInterfaceUUID);
    CFRelease(req);
    if (!match) {
        *out_interface = NULL;
        return E_NOINTERFACE;
    }
    ns_mic_add_ref(in_driver);
    *out_interface = in_driver;
    return S_OK;
}

static ULONG STDMETHODCALLTYPE ns_mic_add_ref(void *in_driver) {
    if (in_driver != g_driver_ref) return 0;
    pthread_mutex_lock(&g_state_lock);
    ULONG count = ++g_ref_count;
    pthread_mutex_unlock(&g_state_lock);
    return count;
}

static ULONG STDMETHODCALLTYPE ns_mic_release(void *in_driver) {
    if (in_driver != g_driver_ref) return 0;
    pthread_mutex_lock(&g_state_lock);
    ULONG count = (g_ref_count > 0) ? --g_ref_count : 0;
    pthread_mutex_unlock(&g_state_lock);
    return count;
}

static OSStatus ns_mic_initialize(AudioServerPlugInDriverRef in_driver, AudioServerPlugInHostRef in_host) {
    if (in_driver != g_driver_ref) return kAudioHardwareBadObjectError;
    pthread_mutex_lock(&g_state_lock);
    g_host = in_host;
    mach_timebase_info(&g_timebase);
    double host_freq = 1.0e9 * ((double)g_timebase.denom / (double)g_timebase.numer);
    g_host_ticks_per_frame = host_freq / NS_MIC_SAMPLE_RATE;
    pthread_mutex_unlock(&g_state_lock);
    return 0;
}

static OSStatus ns_mic_create_device(AudioServerPlugInDriverRef d, CFDictionaryRef desc, const AudioServerPlugInClientInfo *c, AudioObjectID *out) {
    (void)d; (void)desc; (void)c; (void)out;
    return kAudioHardwareUnsupportedOperationError;
}

static OSStatus ns_mic_destroy_device(AudioServerPlugInDriverRef d, AudioObjectID id) {
    (void)d; (void)id;
    return kAudioHardwareUnsupportedOperationError;
}

static OSStatus ns_mic_add_device_client(AudioServerPlugInDriverRef d, AudioObjectID id, const AudioServerPlugInClientInfo *c) {
    (void)d; (void)id; (void)c;
    return 0;
}

static OSStatus ns_mic_remove_device_client(AudioServerPlugInDriverRef d, AudioObjectID id, const AudioServerPlugInClientInfo *c) {
    (void)d; (void)id; (void)c;
    return 0;
}

static OSStatus ns_mic_perform_device_config_change(AudioServerPlugInDriverRef d, AudioObjectID id, UInt64 a, void *info) {
    (void)d; (void)id; (void)a; (void)info;
    return 0;
}

static OSStatus ns_mic_abort_device_config_change(AudioServerPlugInDriverRef d, AudioObjectID id, UInt64 a, void *info) {
    (void)d; (void)id; (void)a; (void)info;
    return 0;
}

static Boolean ns_mic_has_property(AudioServerPlugInDriverRef in_driver, AudioObjectID in_object_id, pid_t in_client_pid,
                                   const AudioObjectPropertyAddress *in_address) {
    (void)in_client_pid;
    if (in_driver != g_driver_ref || !in_address) return false;
    AudioObjectPropertySelector sel = in_address->mSelector;
    AudioObjectPropertyScope scope = in_address->mScope;

    if (in_object_id == kObjectID_PlugIn) {
        switch (sel) {
        case kAudioObjectPropertyBaseClass:
        case kAudioObjectPropertyClass:
        case kAudioObjectPropertyOwner:
        case kAudioObjectPropertyManufacturer:
        case kAudioObjectPropertyOwnedObjects:
        case kAudioPlugInPropertyDeviceList:
        case kAudioPlugInPropertyTranslateUIDToDevice:
        case kAudioPlugInPropertyResourceBundle:
            return true;
        default:
            return false;
        }
    }
    if (in_object_id == kObjectID_Device) {
        switch (sel) {
        case kAudioObjectPropertyBaseClass:
        case kAudioObjectPropertyClass:
        case kAudioObjectPropertyOwner:
        case kAudioObjectPropertyName:
        case kAudioObjectPropertyManufacturer:
        case kAudioObjectPropertyOwnedObjects:
        case kAudioObjectPropertyControlList:
        case kAudioObjectPropertyCustomPropertyInfoList:
        case kAudioDevicePropertyDeviceUID:
        case kAudioDevicePropertyModelUID:
        case kAudioDevicePropertyTransportType:
        case kAudioDevicePropertyRelatedDevices:
        case kAudioDevicePropertyClockDomain:
        case kAudioDevicePropertyDeviceIsAlive:
        case kAudioDevicePropertyDeviceIsRunning:
        case kAudioDevicePropertyDeviceCanBeDefaultDevice:
        case kAudioDevicePropertyDeviceCanBeDefaultSystemDevice:
        case kAudioDevicePropertyLatency:
        case kAudioDevicePropertyStreams:
        case kAudioDevicePropertySafetyOffset:
        case kAudioDevicePropertyNominalSampleRate:
        case kAudioDevicePropertyAvailableNominalSampleRates:
        case kAudioDevicePropertyIsHidden:
        case kAudioDevicePropertyPreferredChannelsForStereo:
        case kAudioDevicePropertyPreferredChannelLayout:
        case kAudioDevicePropertyZeroTimeStampPeriod:
        case kAudioDevicePropertyClockAlgorithm:
        case kAudioDevicePropertyClockIsStable:
        case NS_MIC_PROP_PCM:
        case NS_MIC_PROP_STATUS:
        case NS_MIC_PROP_CONTROL:
            return true;
        default:
            (void)scope;
            return false;
        }
    }
    if (in_object_id == kObjectID_Stream_Input) {
        switch (sel) {
        case kAudioObjectPropertyBaseClass:
        case kAudioObjectPropertyClass:
        case kAudioObjectPropertyOwner:
        case kAudioObjectPropertyOwnedObjects:
        case kAudioStreamPropertyIsActive:
        case kAudioStreamPropertyDirection:
        case kAudioStreamPropertyTerminalType:
        case kAudioStreamPropertyStartingChannel:
        case kAudioStreamPropertyLatency:
        case kAudioStreamPropertyVirtualFormat:
        case kAudioStreamPropertyPhysicalFormat:
        case kAudioStreamPropertyAvailableVirtualFormats:
        case kAudioStreamPropertyAvailablePhysicalFormats:
            return true;
        default:
            return false;
        }
    }
    if (in_object_id == kObjectID_Volume_Input_Master) {
        switch (sel) {
        case kAudioObjectPropertyBaseClass:
        case kAudioObjectPropertyClass:
        case kAudioObjectPropertyOwner:
        case kAudioObjectPropertyOwnedObjects:
        case kAudioControlPropertyScope:
        case kAudioControlPropertyElement:
        case kAudioLevelControlPropertyScalarValue:
        case kAudioLevelControlPropertyDecibelValue:
        case kAudioLevelControlPropertyDecibelRange:
        case kAudioLevelControlPropertyConvertScalarToDecibels:
        case kAudioLevelControlPropertyConvertDecibelsToScalar:
            return true;
        default:
            return false;
        }
    }
    if (in_object_id == kObjectID_Mute_Input_Master) {
        switch (sel) {
        case kAudioObjectPropertyBaseClass:
        case kAudioObjectPropertyClass:
        case kAudioObjectPropertyOwner:
        case kAudioObjectPropertyOwnedObjects:
        case kAudioControlPropertyScope:
        case kAudioControlPropertyElement:
        case kAudioBooleanControlPropertyValue:
            return true;
        default:
            return false;
        }
    }
    return false;
}

static OSStatus ns_mic_is_property_settable(AudioServerPlugInDriverRef in_driver, AudioObjectID in_object_id, pid_t in_client_pid,
                                           const AudioObjectPropertyAddress *in_address, Boolean *out_is_settable) {
    (void)in_client_pid;
    if (in_driver != g_driver_ref || !in_address || !out_is_settable) return kAudioHardwareBadObjectError;
    *out_is_settable = false;
    AudioObjectPropertySelector sel = in_address->mSelector;
    if (in_object_id == kObjectID_Device) {
        if (sel == NS_MIC_PROP_PCM || sel == NS_MIC_PROP_CONTROL ||
            sel == kAudioDevicePropertyNominalSampleRate) {
            *out_is_settable = true;
        }
        return 0;
    }
    if (in_object_id == kObjectID_Volume_Input_Master) {
        if (sel == kAudioLevelControlPropertyScalarValue || sel == kAudioLevelControlPropertyDecibelValue) {
            *out_is_settable = true;
        }
        return 0;
    }
    if (in_object_id == kObjectID_Mute_Input_Master) {
        if (sel == kAudioBooleanControlPropertyValue) {
            *out_is_settable = true;
        }
        return 0;
    }
    return 0;
}

static OSStatus ns_mic_get_property_data_size(AudioServerPlugInDriverRef in_driver, AudioObjectID in_object_id, pid_t in_client_pid,
                                              const AudioObjectPropertyAddress *in_address, UInt32 in_qual_size,
                                              const void *in_qual, UInt32 *out_size) {
    (void)in_client_pid; (void)in_qual_size; (void)in_qual;
    if (in_driver != g_driver_ref || !in_address || !out_size) return kAudioHardwareBadObjectError;
    AudioObjectPropertySelector sel = in_address->mSelector;
    AudioObjectPropertyScope scope = in_address->mScope;

    if (in_object_id == kObjectID_PlugIn) {
        switch (sel) {
        case kAudioObjectPropertyBaseClass:
        case kAudioObjectPropertyClass:
        case kAudioObjectPropertyOwner:
        case kAudioPlugInPropertyDeviceList:
        case kAudioObjectPropertyOwnedObjects:
        case kAudioPlugInPropertyTranslateUIDToDevice:
            *out_size = sizeof(AudioObjectID);
            return 0;
        case kAudioObjectPropertyManufacturer:
        case kAudioPlugInPropertyResourceBundle:
            *out_size = sizeof(CFStringRef);
            return 0;
        default:
            return kAudioHardwareUnknownPropertyError;
        }
    }
    if (in_object_id == kObjectID_Device) {
        switch (sel) {
        case kAudioObjectPropertyBaseClass:
        case kAudioObjectPropertyClass:
        case kAudioObjectPropertyOwner:
        case kAudioDevicePropertyTransportType:
        case kAudioDevicePropertyRelatedDevices:
        case kAudioDevicePropertyClockDomain:
        case kAudioDevicePropertyDeviceIsAlive:
        case kAudioDevicePropertyDeviceIsRunning:
        case kAudioDevicePropertyDeviceCanBeDefaultDevice:
        case kAudioDevicePropertyDeviceCanBeDefaultSystemDevice:
        case kAudioDevicePropertyLatency:
        case kAudioDevicePropertySafetyOffset:
        case kAudioDevicePropertyIsHidden:
        case kAudioDevicePropertyZeroTimeStampPeriod:
        case kAudioDevicePropertyClockAlgorithm:
        case kAudioDevicePropertyClockIsStable:
            *out_size = sizeof(UInt32);
            return 0;
        case kAudioObjectPropertyName:
        case kAudioObjectPropertyManufacturer:
        case kAudioDevicePropertyDeviceUID:
        case kAudioDevicePropertyModelUID:
            *out_size = sizeof(CFStringRef);
            return 0;
        case kAudioObjectPropertyOwnedObjects:
            if (scope == kAudioObjectPropertyScopeOutput) *out_size = 0;
            else *out_size = 3 * sizeof(AudioObjectID);
            return 0;
        case kAudioObjectPropertyControlList:
            *out_size = 2 * sizeof(AudioObjectID);
            return 0;
        case kAudioObjectPropertyCustomPropertyInfoList:
            *out_size = 3 * sizeof(AudioServerPlugInCustomPropertyInfo);
            return 0;
        case kAudioDevicePropertyStreams:
            if (scope == kAudioObjectPropertyScopeOutput) *out_size = 0;
            else *out_size = sizeof(AudioObjectID);
            return 0;
        case kAudioDevicePropertyNominalSampleRate:
            *out_size = sizeof(Float64);
            return 0;
        case kAudioDevicePropertyAvailableNominalSampleRates:
            *out_size = sizeof(AudioValueRange);
            return 0;
        case kAudioDevicePropertyPreferredChannelsForStereo:
            *out_size = 2 * sizeof(UInt32);
            return 0;
        case kAudioDevicePropertyPreferredChannelLayout:
            *out_size = (UInt32)offsetof(AudioChannelLayout, mChannelDescriptions);
            return 0;
        case NS_MIC_PROP_STATUS:
            *out_size = sizeof(CFDataRef);
            return 0;
        case NS_MIC_PROP_PCM:
        case NS_MIC_PROP_CONTROL:
            *out_size = sizeof(CFDataRef);
            return 0;
        default:
            return kAudioHardwareUnknownPropertyError;
        }
    }
    if (in_object_id == kObjectID_Stream_Input) {
        switch (sel) {
        case kAudioObjectPropertyBaseClass:
        case kAudioObjectPropertyClass:
        case kAudioObjectPropertyOwner:
        case kAudioStreamPropertyIsActive:
        case kAudioStreamPropertyDirection:
        case kAudioStreamPropertyTerminalType:
        case kAudioStreamPropertyStartingChannel:
        case kAudioStreamPropertyLatency:
            *out_size = sizeof(UInt32);
            return 0;
        case kAudioObjectPropertyOwnedObjects:
            *out_size = 0;
            return 0;
        case kAudioStreamPropertyVirtualFormat:
        case kAudioStreamPropertyPhysicalFormat:
            *out_size = sizeof(AudioStreamBasicDescription);
            return 0;
        case kAudioStreamPropertyAvailableVirtualFormats:
        case kAudioStreamPropertyAvailablePhysicalFormats:
            *out_size = sizeof(AudioStreamRangedDescription);
            return 0;
        default:
            return kAudioHardwareUnknownPropertyError;
        }
    }
    if (in_object_id == kObjectID_Volume_Input_Master) {
        switch (sel) {
        case kAudioObjectPropertyBaseClass:
        case kAudioObjectPropertyClass:
        case kAudioObjectPropertyOwner:
        case kAudioControlPropertyScope:
        case kAudioControlPropertyElement:
            *out_size = sizeof(UInt32);
            return 0;
        case kAudioObjectPropertyOwnedObjects:
            *out_size = 0;
            return 0;
        case kAudioLevelControlPropertyScalarValue:
        case kAudioLevelControlPropertyDecibelValue:
        case kAudioLevelControlPropertyConvertScalarToDecibels:
        case kAudioLevelControlPropertyConvertDecibelsToScalar:
            *out_size = sizeof(Float32);
            return 0;
        case kAudioLevelControlPropertyDecibelRange:
            *out_size = sizeof(AudioValueRange);
            return 0;
        default:
            return kAudioHardwareUnknownPropertyError;
        }
    }
    if (in_object_id == kObjectID_Mute_Input_Master) {
        switch (sel) {
        case kAudioObjectPropertyBaseClass:
        case kAudioObjectPropertyClass:
        case kAudioObjectPropertyOwner:
        case kAudioControlPropertyScope:
        case kAudioControlPropertyElement:
        case kAudioBooleanControlPropertyValue:
            *out_size = sizeof(UInt32);
            return 0;
        case kAudioObjectPropertyOwnedObjects:
            *out_size = 0;
            return 0;
        default:
            return kAudioHardwareUnknownPropertyError;
        }
    }
    return kAudioHardwareBadObjectError;
}

static OSStatus ns_mic_get_property_data(AudioServerPlugInDriverRef in_driver, AudioObjectID in_object_id, pid_t in_client_pid,
                                         const AudioObjectPropertyAddress *in_address, UInt32 in_qual_size,
                                         const void *in_qual, UInt32 in_size, UInt32 *out_size, void *out_data) {
    (void)in_client_pid;
    if (in_driver != g_driver_ref || !in_address || !out_size || !out_data) return kAudioHardwareBadObjectError;
    AudioObjectPropertySelector sel = in_address->mSelector;
    AudioObjectPropertyScope scope = in_address->mScope;

    if (in_object_id == kObjectID_PlugIn) {
        switch (sel) {
        case kAudioObjectPropertyBaseClass:
            if (in_size < sizeof(AudioClassID)) return kAudioHardwareBadPropertySizeError;
            *(AudioClassID *)out_data = kAudioObjectClassID;
            *out_size = sizeof(AudioClassID);
            return 0;
        case kAudioObjectPropertyClass:
            if (in_size < sizeof(AudioClassID)) return kAudioHardwareBadPropertySizeError;
            *(AudioClassID *)out_data = kAudioPlugInClassID;
            *out_size = sizeof(AudioClassID);
            return 0;
        case kAudioObjectPropertyOwner:
            if (in_size < sizeof(AudioObjectID)) return kAudioHardwareBadPropertySizeError;
            *(AudioObjectID *)out_data = kAudioObjectUnknown;
            *out_size = sizeof(AudioObjectID);
            return 0;
        case kAudioObjectPropertyManufacturer:
            if (in_size < sizeof(CFStringRef)) return kAudioHardwareBadPropertySizeError;
            *(CFStringRef *)out_data = CFSTR(NS_MIC_MANUFACTURER);
            CFRetain(*(CFStringRef *)out_data);
            *out_size = sizeof(CFStringRef);
            return 0;
        case kAudioObjectPropertyOwnedObjects:
        case kAudioPlugInPropertyDeviceList:
            if (in_size < sizeof(AudioObjectID)) return kAudioHardwareBadPropertySizeError;
            *(AudioObjectID *)out_data = kObjectID_Device;
            *out_size = sizeof(AudioObjectID);
            return 0;
        case kAudioPlugInPropertyTranslateUIDToDevice:
            if (in_size < sizeof(AudioObjectID) || in_qual_size < sizeof(CFStringRef) || !in_qual) {
                return kAudioHardwareBadPropertySizeError;
            }
            {
                CFStringRef uid = *(const CFStringRef *)in_qual;
                if (uid && CFStringCompare(uid, CFSTR(NS_MIC_DEVICE_UID), 0) == kCFCompareEqualTo) {
                    *(AudioObjectID *)out_data = kObjectID_Device;
                } else {
                    *(AudioObjectID *)out_data = kAudioObjectUnknown;
                }
                *out_size = sizeof(AudioObjectID);
                return 0;
            }
        case kAudioPlugInPropertyResourceBundle:
            if (in_size < sizeof(CFStringRef)) return kAudioHardwareBadPropertySizeError;
            *(CFStringRef *)out_data = CFSTR("");
            CFRetain(*(CFStringRef *)out_data);
            *out_size = sizeof(CFStringRef);
            return 0;
        default:
            return kAudioHardwareUnknownPropertyError;
        }
    }

    if (in_object_id == kObjectID_Device) {
        switch (sel) {
        case kAudioObjectPropertyBaseClass:
            if (in_size < sizeof(AudioClassID)) return kAudioHardwareBadPropertySizeError;
            *(AudioClassID *)out_data = kAudioObjectClassID;
            *out_size = sizeof(AudioClassID);
            return 0;
        case kAudioObjectPropertyClass:
            if (in_size < sizeof(AudioClassID)) return kAudioHardwareBadPropertySizeError;
            *(AudioClassID *)out_data = kAudioDeviceClassID;
            *out_size = sizeof(AudioClassID);
            return 0;
        case kAudioObjectPropertyOwner:
            if (in_size < sizeof(AudioObjectID)) return kAudioHardwareBadPropertySizeError;
            *(AudioObjectID *)out_data = kObjectID_PlugIn;
            *out_size = sizeof(AudioObjectID);
            return 0;
        case kAudioObjectPropertyName:
            if (in_size < sizeof(CFStringRef)) return kAudioHardwareBadPropertySizeError;
            *(CFStringRef *)out_data = CFSTR(NS_MIC_DEVICE_NAME);
            CFRetain(*(CFStringRef *)out_data);
            *out_size = sizeof(CFStringRef);
            return 0;
        case kAudioObjectPropertyManufacturer:
            if (in_size < sizeof(CFStringRef)) return kAudioHardwareBadPropertySizeError;
            *(CFStringRef *)out_data = CFSTR(NS_MIC_MANUFACTURER);
            CFRetain(*(CFStringRef *)out_data);
            *out_size = sizeof(CFStringRef);
            return 0;
        case kAudioDevicePropertyDeviceUID:
            if (in_size < sizeof(CFStringRef)) return kAudioHardwareBadPropertySizeError;
            *(CFStringRef *)out_data = CFSTR(NS_MIC_DEVICE_UID);
            CFRetain(*(CFStringRef *)out_data);
            *out_size = sizeof(CFStringRef);
            return 0;
        case kAudioDevicePropertyModelUID:
            if (in_size < sizeof(CFStringRef)) return kAudioHardwareBadPropertySizeError;
            *(CFStringRef *)out_data = CFSTR(NS_MIC_MODEL_UID);
            CFRetain(*(CFStringRef *)out_data);
            *out_size = sizeof(CFStringRef);
            return 0;
        case kAudioDevicePropertyTransportType:
            if (in_size < sizeof(UInt32)) return kAudioHardwareBadPropertySizeError;
            *(UInt32 *)out_data = kAudioDeviceTransportTypeVirtual;
            *out_size = sizeof(UInt32);
            return 0;
        case kAudioDevicePropertyRelatedDevices:
            if (in_size < sizeof(AudioObjectID)) return kAudioHardwareBadPropertySizeError;
            *(AudioObjectID *)out_data = kObjectID_Device;
            *out_size = sizeof(AudioObjectID);
            return 0;
        case kAudioDevicePropertyClockDomain:
            if (in_size < sizeof(UInt32)) return kAudioHardwareBadPropertySizeError;
            *(UInt32 *)out_data = 0;
            *out_size = sizeof(UInt32);
            return 0;
        case kAudioDevicePropertyDeviceIsAlive:
            if (in_size < sizeof(UInt32)) return kAudioHardwareBadPropertySizeError;
            *(UInt32 *)out_data = 1;
            *out_size = sizeof(UInt32);
            return 0;
        case kAudioDevicePropertyDeviceIsRunning:
            if (in_size < sizeof(UInt32)) return kAudioHardwareBadPropertySizeError;
            *(UInt32 *)out_data = atomic_load_explicit(&g_active_clients_atomic, memory_order_relaxed) > 0 ? 1 : 0;
            *out_size = sizeof(UInt32);
            return 0;
        case kAudioDevicePropertyDeviceCanBeDefaultDevice:
            if (in_size < sizeof(UInt32)) return kAudioHardwareBadPropertySizeError;
            *(UInt32 *)out_data = (scope == kAudioObjectPropertyScopeOutput) ? 0 : 1;
            *out_size = sizeof(UInt32);
            return 0;
        case kAudioDevicePropertyDeviceCanBeDefaultSystemDevice:
            if (in_size < sizeof(UInt32)) return kAudioHardwareBadPropertySizeError;
            *(UInt32 *)out_data = 0;
            *out_size = sizeof(UInt32);
            return 0;
        case kAudioDevicePropertyLatency:
            if (in_size < sizeof(UInt32)) return kAudioHardwareBadPropertySizeError;
            *(UInt32 *)out_data = 0;
            *out_size = sizeof(UInt32);
            return 0;
        case kAudioDevicePropertySafetyOffset:
            if (in_size < sizeof(UInt32)) return kAudioHardwareBadPropertySizeError;
            *(UInt32 *)out_data = NS_MIC_SAFETY_OFFSET;
            *out_size = sizeof(UInt32);
            return 0;
        case kAudioDevicePropertyIsHidden:
            if (in_size < sizeof(UInt32)) return kAudioHardwareBadPropertySizeError;
            *(UInt32 *)out_data = 0;
            *out_size = sizeof(UInt32);
            return 0;
        case kAudioDevicePropertyZeroTimeStampPeriod:
            if (in_size < sizeof(UInt32)) return kAudioHardwareBadPropertySizeError;
            *(UInt32 *)out_data = NS_MIC_ZERO_TS_PERIOD;
            *out_size = sizeof(UInt32);
            return 0;
        case kAudioDevicePropertyClockAlgorithm:
            if (in_size < sizeof(UInt32)) return kAudioHardwareBadPropertySizeError;
            *(UInt32 *)out_data = kAudioDeviceClockAlgorithmSimpleIIR;
            *out_size = sizeof(UInt32);
            return 0;
        case kAudioDevicePropertyClockIsStable:
            if (in_size < sizeof(UInt32)) return kAudioHardwareBadPropertySizeError;
            *(UInt32 *)out_data = 1;
            *out_size = sizeof(UInt32);
            return 0;
        case kAudioDevicePropertyNominalSampleRate:
            if (in_size < sizeof(Float64)) return kAudioHardwareBadPropertySizeError;
            *(Float64 *)out_data = NS_MIC_SAMPLE_RATE;
            *out_size = sizeof(Float64);
            return 0;
        case kAudioDevicePropertyAvailableNominalSampleRates:
            if (in_size < sizeof(AudioValueRange)) return kAudioHardwareBadPropertySizeError;
            {
                AudioValueRange *r = (AudioValueRange *)out_data;
                r->mMinimum = NS_MIC_SAMPLE_RATE;
                r->mMaximum = NS_MIC_SAMPLE_RATE;
                *out_size = sizeof(AudioValueRange);
                return 0;
            }
        case kAudioObjectPropertyOwnedObjects:
            if (scope == kAudioObjectPropertyScopeOutput) {
                *out_size = 0;
                return 0;
            }
            if (in_size < 3 * sizeof(AudioObjectID)) return kAudioHardwareBadPropertySizeError;
            {
                AudioObjectID *ids = (AudioObjectID *)out_data;
                ids[0] = kObjectID_Stream_Input;
                ids[1] = kObjectID_Volume_Input_Master;
                ids[2] = kObjectID_Mute_Input_Master;
                *out_size = 3 * sizeof(AudioObjectID);
                return 0;
            }
        case kAudioObjectPropertyControlList:
            if (in_size < 2 * sizeof(AudioObjectID)) return kAudioHardwareBadPropertySizeError;
            {
                AudioObjectID *ids = (AudioObjectID *)out_data;
                ids[0] = kObjectID_Volume_Input_Master;
                ids[1] = kObjectID_Mute_Input_Master;
                *out_size = 2 * sizeof(AudioObjectID);
                return 0;
            }
        case kAudioObjectPropertyCustomPropertyInfoList:
            if (in_size < 3 * sizeof(AudioServerPlugInCustomPropertyInfo)) return kAudioHardwareBadPropertySizeError;
            {
                AudioServerPlugInCustomPropertyInfo *info = (AudioServerPlugInCustomPropertyInfo *)out_data;
                info[0].mSelector = NS_MIC_PROP_PCM;
                info[0].mPropertyDataType = kAudioServerPlugInCustomPropertyDataTypeCFPropertyList;
                info[0].mQualifierDataType = kAudioServerPlugInCustomPropertyDataTypeNone;
                info[1].mSelector = NS_MIC_PROP_STATUS;
                info[1].mPropertyDataType = kAudioServerPlugInCustomPropertyDataTypeCFPropertyList;
                info[1].mQualifierDataType = kAudioServerPlugInCustomPropertyDataTypeNone;
                info[2].mSelector = NS_MIC_PROP_CONTROL;
                info[2].mPropertyDataType = kAudioServerPlugInCustomPropertyDataTypeCFPropertyList;
                info[2].mQualifierDataType = kAudioServerPlugInCustomPropertyDataTypeNone;
                *out_size = 3 * sizeof(AudioServerPlugInCustomPropertyInfo);
                return 0;
            }
        case kAudioDevicePropertyStreams:
            if (scope == kAudioObjectPropertyScopeOutput) {
                *out_size = 0;
                return 0;
            }
            if (in_size < sizeof(AudioObjectID)) return kAudioHardwareBadPropertySizeError;
            *(AudioObjectID *)out_data = kObjectID_Stream_Input;
            *out_size = sizeof(AudioObjectID);
            return 0;
        case kAudioDevicePropertyPreferredChannelsForStereo:
            if (in_size < 2 * sizeof(UInt32)) return kAudioHardwareBadPropertySizeError;
            {
                UInt32 *ch = (UInt32 *)out_data;
                ch[0] = 1;
                ch[1] = 1;
                *out_size = 2 * sizeof(UInt32);
                return 0;
            }
        case kAudioDevicePropertyPreferredChannelLayout:
            {
                UInt32 need = (UInt32)offsetof(AudioChannelLayout, mChannelDescriptions);
                if (in_size < need) return kAudioHardwareBadPropertySizeError;
                AudioChannelLayout *layout = (AudioChannelLayout *)out_data;
                memset(layout, 0, need);
                layout->mChannelLayoutTag = kAudioChannelLayoutTag_Mono;
                *out_size = need;
                return 0;
            }
        case NS_MIC_PROP_STATUS:
            if (in_size < sizeof(CFDataRef)) return kAudioHardwareBadPropertySizeError;
            {
                ns_mic_driver_status st;
                memset(&st, 0, sizeof(st));
                st.magic = NS_MIC_MAGIC;
                st.version = NS_MIC_VERSION;
                st.active_clients = atomic_load_explicit(&g_active_clients_atomic, memory_order_relaxed);
                uint32_t wr = atomic_load_explicit(&g_ring_wr, memory_order_acquire);
                uint32_t rd = atomic_load_explicit(&g_ring_rd, memory_order_relaxed);
                st.ring_fill_frames = (int32_t)(wr - rd);
                st.ring_capacity_frames = (int32_t)NS_MIC_RING_CAPACITY;
                st.total_read_frames = atomic_load_explicit(&g_total_read_frames, memory_order_relaxed);
                st.underruns = atomic_load_explicit(&g_underruns, memory_order_relaxed);
                st.overruns = atomic_load_explicit(&g_overruns, memory_order_relaxed);
                st.sample_rate = (uint32_t)NS_MIC_SAMPLE_RATE;
                CFDataRef data = CFDataCreate(kCFAllocatorDefault, (const UInt8 *)&st, (CFIndex)sizeof(st));
                *(CFDataRef *)out_data = data;
                *out_size = sizeof(CFDataRef);
                return 0;
            }
        default:
            return kAudioHardwareUnknownPropertyError;
        }
    }

    if (in_object_id == kObjectID_Stream_Input) {
        switch (sel) {
        case kAudioObjectPropertyBaseClass:
            if (in_size < sizeof(AudioClassID)) return kAudioHardwareBadPropertySizeError;
            *(AudioClassID *)out_data = kAudioObjectClassID;
            *out_size = sizeof(AudioClassID);
            return 0;
        case kAudioObjectPropertyClass:
            if (in_size < sizeof(AudioClassID)) return kAudioHardwareBadPropertySizeError;
            *(AudioClassID *)out_data = kAudioStreamClassID;
            *out_size = sizeof(AudioClassID);
            return 0;
        case kAudioObjectPropertyOwner:
            if (in_size < sizeof(AudioObjectID)) return kAudioHardwareBadPropertySizeError;
            *(AudioObjectID *)out_data = kObjectID_Device;
            *out_size = sizeof(AudioObjectID);
            return 0;
        case kAudioObjectPropertyOwnedObjects:
            *out_size = 0;
            return 0;
        case kAudioStreamPropertyIsActive:
            if (in_size < sizeof(UInt32)) return kAudioHardwareBadPropertySizeError;
            *(UInt32 *)out_data = 1;
            *out_size = sizeof(UInt32);
            return 0;
        case kAudioStreamPropertyDirection:
            if (in_size < sizeof(UInt32)) return kAudioHardwareBadPropertySizeError;
            *(UInt32 *)out_data = 1; /* input */
            *out_size = sizeof(UInt32);
            return 0;
        case kAudioStreamPropertyTerminalType:
            if (in_size < sizeof(UInt32)) return kAudioHardwareBadPropertySizeError;
            *(UInt32 *)out_data = kAudioStreamTerminalTypeMicrophone;
            *out_size = sizeof(UInt32);
            return 0;
        case kAudioStreamPropertyStartingChannel:
            if (in_size < sizeof(UInt32)) return kAudioHardwareBadPropertySizeError;
            *(UInt32 *)out_data = 1;
            *out_size = sizeof(UInt32);
            return 0;
        case kAudioStreamPropertyLatency:
            if (in_size < sizeof(UInt32)) return kAudioHardwareBadPropertySizeError;
            *(UInt32 *)out_data = 0;
            *out_size = sizeof(UInt32);
            return 0;
        case kAudioStreamPropertyVirtualFormat:
        case kAudioStreamPropertyPhysicalFormat:
            if (in_size < sizeof(AudioStreamBasicDescription)) return kAudioHardwareBadPropertySizeError;
            *(AudioStreamBasicDescription *)out_data = ns_mic_stream_asbd();
            *out_size = sizeof(AudioStreamBasicDescription);
            return 0;
        case kAudioStreamPropertyAvailableVirtualFormats:
        case kAudioStreamPropertyAvailablePhysicalFormats:
            if (in_size < sizeof(AudioStreamRangedDescription)) return kAudioHardwareBadPropertySizeError;
            {
                AudioStreamRangedDescription *rd = (AudioStreamRangedDescription *)out_data;
                rd->mFormat = ns_mic_stream_asbd();
                rd->mSampleRateRange.mMinimum = NS_MIC_SAMPLE_RATE;
                rd->mSampleRateRange.mMaximum = NS_MIC_SAMPLE_RATE;
                *out_size = sizeof(AudioStreamRangedDescription);
                return 0;
            }
        default:
            return kAudioHardwareUnknownPropertyError;
        }
    }

    if (in_object_id == kObjectID_Volume_Input_Master) {
        switch (sel) {
        case kAudioObjectPropertyBaseClass:
            if (in_size < sizeof(AudioClassID)) return kAudioHardwareBadPropertySizeError;
            *(AudioClassID *)out_data = kAudioLevelControlClassID;
            *out_size = sizeof(AudioClassID);
            return 0;
        case kAudioObjectPropertyClass:
            if (in_size < sizeof(AudioClassID)) return kAudioHardwareBadPropertySizeError;
            *(AudioClassID *)out_data = kAudioVolumeControlClassID;
            *out_size = sizeof(AudioClassID);
            return 0;
        case kAudioObjectPropertyOwner:
            if (in_size < sizeof(AudioObjectID)) return kAudioHardwareBadPropertySizeError;
            *(AudioObjectID *)out_data = kObjectID_Device;
            *out_size = sizeof(AudioObjectID);
            return 0;
        case kAudioObjectPropertyOwnedObjects:
            *out_size = 0;
            return 0;
        case kAudioControlPropertyScope:
            if (in_size < sizeof(AudioObjectPropertyScope)) return kAudioHardwareBadPropertySizeError;
            *(AudioObjectPropertyScope *)out_data = kAudioObjectPropertyScopeInput;
            *out_size = sizeof(AudioObjectPropertyScope);
            return 0;
        case kAudioControlPropertyElement:
            if (in_size < sizeof(AudioObjectPropertyElement)) return kAudioHardwareBadPropertySizeError;
            *(AudioObjectPropertyElement *)out_data = kElemMain;
            *out_size = sizeof(AudioObjectPropertyElement);
            return 0;
        case kAudioLevelControlPropertyScalarValue:
            if (in_size < sizeof(Float32)) return kAudioHardwareBadPropertySizeError;
            pthread_mutex_lock(&g_state_lock);
            *(Float32 *)out_data = g_volume_scalar;
            pthread_mutex_unlock(&g_state_lock);
            *out_size = sizeof(Float32);
            return 0;
        case kAudioLevelControlPropertyDecibelValue:
            if (in_size < sizeof(Float32)) return kAudioHardwareBadPropertySizeError;
            pthread_mutex_lock(&g_state_lock);
            *(Float32 *)out_data = ns_mic_volume_scalar_to_db(g_volume_scalar);
            pthread_mutex_unlock(&g_state_lock);
            *out_size = sizeof(Float32);
            return 0;
        case kAudioLevelControlPropertyDecibelRange:
            if (in_size < sizeof(AudioValueRange)) return kAudioHardwareBadPropertySizeError;
            {
                AudioValueRange *r = (AudioValueRange *)out_data;
                r->mMinimum = -96.0;
                r->mMaximum = 0.0;
                *out_size = sizeof(AudioValueRange);
                return 0;
            }
        case kAudioLevelControlPropertyConvertScalarToDecibels:
            if (in_size < sizeof(Float32)) return kAudioHardwareBadPropertySizeError;
            *(Float32 *)out_data = ns_mic_volume_scalar_to_db(*(Float32 *)out_data);
            *out_size = sizeof(Float32);
            return 0;
        case kAudioLevelControlPropertyConvertDecibelsToScalar:
            if (in_size < sizeof(Float32)) return kAudioHardwareBadPropertySizeError;
            *(Float32 *)out_data = ns_mic_volume_db_to_scalar(*(Float32 *)out_data);
            *out_size = sizeof(Float32);
            return 0;
        default:
            return kAudioHardwareUnknownPropertyError;
        }
    }

    if (in_object_id == kObjectID_Mute_Input_Master) {
        switch (sel) {
        case kAudioObjectPropertyBaseClass:
            if (in_size < sizeof(AudioClassID)) return kAudioHardwareBadPropertySizeError;
            *(AudioClassID *)out_data = kAudioBooleanControlClassID;
            *out_size = sizeof(AudioClassID);
            return 0;
        case kAudioObjectPropertyClass:
            if (in_size < sizeof(AudioClassID)) return kAudioHardwareBadPropertySizeError;
            *(AudioClassID *)out_data = kAudioMuteControlClassID;
            *out_size = sizeof(AudioClassID);
            return 0;
        case kAudioObjectPropertyOwner:
            if (in_size < sizeof(AudioObjectID)) return kAudioHardwareBadPropertySizeError;
            *(AudioObjectID *)out_data = kObjectID_Device;
            *out_size = sizeof(AudioObjectID);
            return 0;
        case kAudioObjectPropertyOwnedObjects:
            *out_size = 0;
            return 0;
        case kAudioControlPropertyScope:
            if (in_size < sizeof(AudioObjectPropertyScope)) return kAudioHardwareBadPropertySizeError;
            *(AudioObjectPropertyScope *)out_data = kAudioObjectPropertyScopeInput;
            *out_size = sizeof(AudioObjectPropertyScope);
            return 0;
        case kAudioControlPropertyElement:
            if (in_size < sizeof(AudioObjectPropertyElement)) return kAudioHardwareBadPropertySizeError;
            *(AudioObjectPropertyElement *)out_data = kElemMain;
            *out_size = sizeof(AudioObjectPropertyElement);
            return 0;
        case kAudioBooleanControlPropertyValue:
            if (in_size < sizeof(UInt32)) return kAudioHardwareBadPropertySizeError;
            pthread_mutex_lock(&g_state_lock);
            *(UInt32 *)out_data = g_mute;
            pthread_mutex_unlock(&g_state_lock);
            *out_size = sizeof(UInt32);
            return 0;
        default:
            return kAudioHardwareUnknownPropertyError;
        }
    }

    return kAudioHardwareBadObjectError;
}

static OSStatus ns_mic_set_property_data(AudioServerPlugInDriverRef in_driver, AudioObjectID in_object_id, pid_t in_client_pid,
                                         const AudioObjectPropertyAddress *in_address, UInt32 in_qual_size,
                                         const void *in_qual, UInt32 in_size, const void *in_data) {
    (void)in_client_pid; (void)in_qual_size; (void)in_qual;
    if (in_driver != g_driver_ref || !in_address || !in_data) return kAudioHardwareBadObjectError;
    AudioObjectPropertySelector sel = in_address->mSelector;

    if (in_object_id == kObjectID_Device) {
        if (sel == NS_MIC_PROP_PCM) {
            if (in_size < sizeof(CFDataRef)) return kAudioHardwareBadPropertySizeError;
            CFDataRef data = *(const CFDataRef *)in_data;
            if (!data || CFGetTypeID(data) != CFDataGetTypeID()) return kAudioHardwareIllegalOperationError;
            CFIndex len = CFDataGetLength(data);
            if ((size_t)len < sizeof(ns_mic_pcm_packet_hdr)) return kAudioHardwareBadPropertySizeError;
            const UInt8 *bytes = CFDataGetBytePtr(data);
            ns_mic_pcm_packet_hdr hdr;
            memcpy(&hdr, bytes, sizeof(hdr));
            if (hdr.magic != NS_MIC_MAGIC || hdr.version != NS_MIC_VERSION || hdr.frame_count > NS_MIC_MAX_PUSH_FRAMES) {
                return kAudioHardwareIllegalOperationError;
            }
            size_t need = sizeof(hdr) + (size_t)hdr.frame_count * sizeof(float);
            if ((size_t)len < need) return kAudioHardwareBadPropertySizeError;
            ns_mic_ring_write((const float *)(bytes + sizeof(hdr)), hdr.frame_count);
            return 0;
        }
        if (sel == NS_MIC_PROP_CONTROL) {
            if (in_size < sizeof(CFDataRef)) return kAudioHardwareBadPropertySizeError;
            CFDataRef data = *(const CFDataRef *)in_data;
            if (!data || CFGetTypeID(data) != CFDataGetTypeID()) return kAudioHardwareIllegalOperationError;
            if ((size_t)CFDataGetLength(data) < sizeof(ns_mic_control_cmd)) return kAudioHardwareBadPropertySizeError;
            ns_mic_control_cmd cmd;
            memcpy(&cmd, CFDataGetBytePtr(data), sizeof(cmd));
            if (cmd.magic != NS_MIC_MAGIC) return kAudioHardwareIllegalOperationError;
            if (cmd.cmd == NS_MIC_CMD_FLUSH) {
                ns_mic_ring_flush();
            }
            return 0;
        }
        if (sel == kAudioDevicePropertyNominalSampleRate) {
            if (in_size < sizeof(Float64)) return kAudioHardwareBadPropertySizeError;
            Float64 rate = *(const Float64 *)in_data;
            if (fabs(rate - NS_MIC_SAMPLE_RATE) > 1.0) return kAudioDeviceUnsupportedFormatError;
            return 0;
        }
        return kAudioHardwareUnsupportedOperationError;
    }

    if (in_object_id == kObjectID_Volume_Input_Master) {
        if (in_size < sizeof(Float32)) return kAudioHardwareBadPropertySizeError;
        Float32 val = *(const Float32 *)in_data;
        pthread_mutex_lock(&g_state_lock);
        if (sel == kAudioLevelControlPropertyScalarValue) {
            if (val < 0.0f) val = 0.0f;
            if (val > 1.0f) val = 1.0f;
            g_volume_scalar = val;
        } else if (sel == kAudioLevelControlPropertyDecibelValue) {
            g_volume_scalar = ns_mic_volume_db_to_scalar(val);
        } else {
            pthread_mutex_unlock(&g_state_lock);
            return kAudioHardwareUnsupportedOperationError;
        }
        pthread_mutex_unlock(&g_state_lock);
        if (g_host && g_host->PropertiesChanged) {
            AudioObjectPropertyAddress changed[2] = {
                { kAudioLevelControlPropertyScalarValue, kAudioObjectPropertyScopeGlobal, kElemMain },
                { kAudioLevelControlPropertyDecibelValue, kAudioObjectPropertyScopeGlobal, kElemMain }
            };
            g_host->PropertiesChanged(g_host, kObjectID_Volume_Input_Master, 2, changed);
        }
        return 0;
    }

    if (in_object_id == kObjectID_Mute_Input_Master) {
        if (sel != kAudioBooleanControlPropertyValue) return kAudioHardwareUnsupportedOperationError;
        if (in_size < sizeof(UInt32)) return kAudioHardwareBadPropertySizeError;
        pthread_mutex_lock(&g_state_lock);
        g_mute = *(const UInt32 *)in_data ? 1 : 0;
        pthread_mutex_unlock(&g_state_lock);
        if (g_host && g_host->PropertiesChanged) {
            AudioObjectPropertyAddress changed = { kAudioBooleanControlPropertyValue, kAudioObjectPropertyScopeGlobal, kElemMain };
            g_host->PropertiesChanged(g_host, kObjectID_Mute_Input_Master, 1, &changed);
        }
        return 0;
    }

    return kAudioHardwareUnsupportedOperationError;
}

static OSStatus ns_mic_start_io(AudioServerPlugInDriverRef in_driver, AudioObjectID in_device_id, UInt32 in_client_id) {
    (void)in_client_id;
    if (in_driver != g_driver_ref || in_device_id != kObjectID_Device) return kAudioHardwareBadObjectError;
    pthread_mutex_lock(&g_state_lock);
    if (g_io_clients == 0) {
        g_number_time_stamps = 0;
        g_anchor_host_time = mach_absolute_time();
        g_last_sample = 0.0f;
    }
    g_io_clients++;
    atomic_store_explicit(&g_active_clients_atomic, (int32_t)g_io_clients, memory_order_release);
    pthread_mutex_unlock(&g_state_lock);
    return 0;
}

static OSStatus ns_mic_stop_io(AudioServerPlugInDriverRef in_driver, AudioObjectID in_device_id, UInt32 in_client_id) {
    (void)in_client_id;
    if (in_driver != g_driver_ref || in_device_id != kObjectID_Device) return kAudioHardwareBadObjectError;
    pthread_mutex_lock(&g_state_lock);
    if (g_io_clients > 0) g_io_clients--;
    atomic_store_explicit(&g_active_clients_atomic, (int32_t)g_io_clients, memory_order_release);
    pthread_mutex_unlock(&g_state_lock);
    return 0;
}

static OSStatus ns_mic_get_zero_timestamp(AudioServerPlugInDriverRef in_driver, AudioObjectID in_device_id, UInt32 in_client_id,
                                          Float64 *out_sample_time, UInt64 *out_host_time, UInt64 *out_seed) {
    (void)in_client_id;
    if (in_driver != g_driver_ref || in_device_id != kObjectID_Device) return kAudioHardwareBadObjectError;
    if (!out_sample_time || !out_host_time || !out_seed) return kAudioHardwareIllegalOperationError;

    pthread_mutex_lock(&g_state_lock);
    UInt64 now = mach_absolute_time();
    Float64 ticks_per_ring = g_host_ticks_per_frame * (Float64)NS_MIC_ZERO_TS_PERIOD;
    UInt64 next_host = g_anchor_host_time + (UInt64)((Float64)(g_number_time_stamps + 1) * ticks_per_ring);
    if (now >= next_host) {
        g_number_time_stamps++;
    }
    *out_sample_time = (Float64)(g_number_time_stamps * NS_MIC_ZERO_TS_PERIOD);
    *out_host_time = g_anchor_host_time + (UInt64)((Float64)g_number_time_stamps * ticks_per_ring);
    *out_seed = 1;
    pthread_mutex_unlock(&g_state_lock);
    return 0;
}

static OSStatus ns_mic_will_do_io_operation(AudioServerPlugInDriverRef in_driver, AudioObjectID in_device_id, UInt32 in_client_id,
                                            UInt32 in_op_id, Boolean *out_will_do, Boolean *out_in_place) {
    (void)in_client_id;
    if (in_driver != g_driver_ref || in_device_id != kObjectID_Device || !out_will_do || !out_in_place) {
        return kAudioHardwareBadObjectError;
    }
    if (in_op_id == kAudioServerPlugInIOOperationReadInput) {
        *out_will_do = true;
        *out_in_place = true;
    } else {
        *out_will_do = false;
        *out_in_place = true;
    }
    return 0;
}

static OSStatus ns_mic_begin_io_operation(AudioServerPlugInDriverRef d, AudioObjectID dev, UInt32 cid, UInt32 op,
                                          UInt32 frames, const AudioServerPlugInIOCycleInfo *info) {
    (void)d; (void)dev; (void)cid; (void)op; (void)frames; (void)info;
    return 0;
}

static OSStatus ns_mic_do_io_operation(AudioServerPlugInDriverRef in_driver, AudioObjectID in_device_id, AudioObjectID in_stream_id,
                                       UInt32 in_client_id, UInt32 in_op_id, UInt32 in_io_buffer_frame_size,
                                       const AudioServerPlugInIOCycleInfo *in_cycle_info,
                                       void *io_main_buffer, void *io_secondary_buffer) {
    (void)in_stream_id; (void)in_client_id; (void)in_cycle_info; (void)io_secondary_buffer;
    if (in_driver != g_driver_ref || in_device_id != kObjectID_Device) return kAudioHardwareBadObjectError;
    if (in_op_id != kAudioServerPlugInIOOperationReadInput || !io_main_buffer) return 0;

    float *out = (float *)io_main_buffer;
    uint32_t need = in_io_buffer_frame_size;
    uint64_t last_wr = atomic_load_explicit(&g_last_write_host_time, memory_order_acquire);
    uint64_t now = mach_absolute_time();
    int stale = (last_wr == 0) || (ns_mic_host_to_ns(now - last_wr) > NS_MIC_STALE_TIMEOUT_NS);

    uint32_t wr = atomic_load_explicit(&g_ring_wr, memory_order_acquire);
    uint32_t rd = atomic_load_explicit(&g_ring_rd, memory_order_relaxed);
    uint32_t avail = wr - rd;
    Float32 gain = g_mute ? 0.0f : g_volume_scalar;

    if (stale || avail == 0) {
        if (!stale && avail == 0) {
            atomic_fetch_add_explicit(&g_underruns, 1, memory_order_relaxed);
        }
        float start = g_last_sample;
        uint32_t fade = need < 32 ? need : 32;
        for (uint32_t i = 0; i < fade; ++i) {
            float t = 1.0f - (float)(i + 1) / (float)fade;
            out[i] = start * t;
        }
        if (fade < need) {
            memset(out + fade, 0, (size_t)(need - fade) * sizeof(float));
        }
        g_last_sample = 0.0f;
        atomic_fetch_add_explicit(&g_total_read_frames, (uint64_t)need, memory_order_relaxed);
        return 0;
    }

    uint32_t take = avail < need ? avail : need;
    uint32_t idx = rd & NS_MIC_RING_MASK;
    uint32_t first = NS_MIC_RING_CAPACITY - idx;
    if (take <= first) {
        for (uint32_t i = 0; i < take; ++i) out[i] = g_ring[idx + i] * gain;
    } else {
        for (uint32_t i = 0; i < first; ++i) out[i] = g_ring[idx + i] * gain;
        for (uint32_t i = first; i < take; ++i) out[i] = g_ring[i - first] * gain;
    }
    atomic_store_explicit(&g_ring_rd, rd + take, memory_order_release);

    if (take < need) {
        atomic_fetch_add_explicit(&g_underruns, 1, memory_order_relaxed);
        float start = out[take - 1];
        uint32_t rem = need - take;
        uint32_t fade = rem < 32 ? rem : 32;
        for (uint32_t i = 0; i < fade; ++i) {
            float t = 1.0f - (float)(i + 1) / (float)fade;
            out[take + i] = start * t;
        }
        if (fade < rem) {
            memset(out + take + fade, 0, (size_t)(rem - fade) * sizeof(float));
        }
        g_last_sample = 0.0f;
    } else {
        g_last_sample = out[need - 1];
    }

    atomic_fetch_add_explicit(&g_total_read_frames, (uint64_t)need, memory_order_relaxed);
    return 0;
}

static OSStatus ns_mic_end_io_operation(AudioServerPlugInDriverRef d, AudioObjectID dev, UInt32 cid, UInt32 op,
                                        UInt32 frames, const AudioServerPlugInIOCycleInfo *info) {
    (void)d; (void)dev; (void)cid; (void)op; (void)frames; (void)info;
    return 0;
}
