#pragma once

#include "io.internal.h"
#include <limits.h>
#include <stdlib.h>
#include <string.h>
#include <webp/decode.h>

static ns_bool io_is_webp(const u8 *bytes, size_t size) {
    return bytes && size >= 12 && memcmp(bytes, "RIFF", 4) == 0 && memcmp(bytes + 8, "WEBP", 4) == 0;
}

// Decode into caller-owned memory so io_image_destroy can use free() for every format.
static ns_bool io_webp_read(const u8 *bytes, size_t size, i32 *width, i32 *height,
                            i32 *channels, i32 desired_channels, u8 **pixels) {
    if (desired_channels != 0 && desired_channels != 4) return false;
    WebPBitstreamFeatures info;
    if (WebPGetFeatures(bytes, size, &info) != VP8_STATUS_OK || info.has_animation ||
        info.width <= 0 || info.height <= 0) return false;
    i32 count = (desired_channels == 4 || info.has_alpha) ? 4 : 3;
    if (pixels) {
        if (info.width > INT_MAX / count / info.height) return false;
        int stride = info.width * count;
        size_t length = (size_t)stride * info.height;
        u8 *data = malloc(length);
        if (!data) return false;
        u8 *decoded = count == 4 ? WebPDecodeRGBAInto(bytes, size, data, length, stride)
                                 : WebPDecodeRGBInto(bytes, size, data, length, stride);
        if (!decoded) {
            free(data);
            return false;
        }
        *pixels = data;
    }
    if (width) *width = info.width;
    if (height) *height = info.height;
    if (channels) *channels = count;
    return true;
}
