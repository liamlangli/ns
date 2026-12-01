#ifndef NS_FP4_H
#define NS_FP4_H

#include <stdint.h>
#include <string.h>

// Positive E2M1 magnitudes in half-units, one nibble per code.
#define NS_FP4_HALF_UNITS UINT32_C(0xc8643210)
#define NS_FP4_F32_ABS_MASK UINT32_C(0x7fffffff)
#define NS_FP4_F32_INFINITY UINT32_C(0x7f800000)

// Positive binary32 midpoints between adjacent E2M1 values. At a tie the
// upper code wins when it is even, otherwise the lower code wins.
#define NS_FP4_MIDPOINT_COUNT 7u

static inline uint32_t ns_fp4_midpoint(unsigned index) {
    static const uint32_t midpoints[NS_FP4_MIDPOINT_COUNT] = {
        0x3e800000u, 0x3f400000u, 0x3fa00000u, 0x3fe00000u,
        0x40200000u, 0x40600000u, 0x40a00000u,
    };
    return midpoints[index];
}

static inline uint8_t ns_fp4_encode(uint32_t bits) {
    uint32_t magnitude = bits & NS_FP4_F32_ABS_MASK;
    if (magnitude > NS_FP4_F32_INFINITY) return 7;

    uint8_t code = (bits >> 28) & 8;
    for (unsigned i = 0; i < NS_FP4_MIDPOINT_COUNT; ++i) {
        uint32_t midpoint = ns_fp4_midpoint(i);
        if (magnitude > midpoint || (magnitude == midpoint && (i & 1))) ++code;
    }
    return code;
}

static inline uint32_t ns_fp4_decode(uint8_t code) {
    unsigned units = (NS_FP4_HALF_UNITS >> ((code & 7u) * 4u)) & 15u;
    float magnitude = (float)units * 0.5f;
    uint32_t bits;
    memcpy(&bits, &magnitude, sizeof(bits));
    return bits | ((uint32_t)(code & 8u) << 28);
}

#endif
