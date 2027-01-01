#ifndef NS_MIC_DRIVER_H
#define NS_MIC_DRIVER_H

#include <stdint.h>

#define NS_MIC_DRIVER_BUNDLE_ID "com.ns.mic.driver"
#define NS_MIC_DEVICE_UID "com.ns.mic.device"
#define NS_MIC_MODEL_UID "com.ns.mic.model"
#define NS_MIC_DEVICE_NAME "ns_mic"
#define NS_MIC_MANUFACTURER "Nanoscript"

#define NS_MIC_FACTORY_UUID_BYTES \
    0x7B, 0x4E, 0x2A, 0x10, 0x9F, 0x5C, 0x4D, 0x31, \
    0x8E, 0x22, 0x6A, 0x1B, 0x9C, 0x0D, 0x4E, 0x5F

#define NS_MIC_SAMPLE_RATE 48000.0
#define NS_MIC_CHANNELS 1u
#define NS_MIC_RING_CAPACITY 16384u
#define NS_MIC_RING_MASK (NS_MIC_RING_CAPACITY - 1u)
#define NS_MIC_MAX_PUSH_FRAMES 4096u
#define NS_MIC_ZERO_TS_PERIOD 4800u
#define NS_MIC_DEFAULT_BUFFER_FRAMES 256u
#define NS_MIC_SAFETY_OFFSET 64u
#define NS_MIC_STALE_TIMEOUT_NS 250000000ULL

#define NS_MIC_MAGIC 0x4E534D50u
#define NS_MIC_VERSION 1u
#define NS_MIC_PROP_PCM 0x6E737063u     /* 'nspc' */
#define NS_MIC_PROP_STATUS 0x6E737374u  /* 'nsst' */
#define NS_MIC_PROP_CONTROL 0x6E736366u /* 'nscf' */

#define NS_MIC_CMD_FLUSH 1u

typedef struct ns_mic_pcm_packet_hdr {
    uint32_t magic;
    uint32_t version;
    uint32_t sample_rate;
    uint32_t frame_count;
} ns_mic_pcm_packet_hdr;

typedef struct ns_mic_driver_status {
    uint32_t magic;
    uint32_t version;
    int32_t active_clients;
    int32_t ring_fill_frames;
    int32_t ring_capacity_frames;
    uint32_t reserved;
    uint64_t total_read_frames;
    uint32_t underruns;
    uint32_t overruns;
    uint32_t sample_rate;
    uint32_t pad;
} ns_mic_driver_status;

typedef struct ns_mic_control_cmd {
    uint32_t magic;
    uint32_t cmd;
} ns_mic_control_cmd;

#endif /* NS_MIC_DRIVER_H */
