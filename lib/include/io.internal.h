#pragma once

#include "ns_type.h"

// Read image dimensions from encoded bytes in memory without full pixel decode.
// Returns true on success and writes width/height when non-NULL.
ns_bool io_image_info_memory(const u8 *bytes, size_t size, i32 *width, i32 *height);

// Decode encoded image bytes from memory into a malloc()-allocated buffer of
// tightly packed 8-bit pixels (top-to-bottom).
// desired_channels == 0 preserves the image's natural channel count (1..4);
// desired_channels == 4 forces 4-channel straight (non-premultiplied) RGBA8.
// Returns NULL silently on invalid/unsupported data.
u8 *io_image_decode_memory(const u8 *bytes, size_t size, i32 *width, i32 *height,
                           i32 *channels, i32 desired_channels);

// Same as io_image_decode_memory, reading from a UTF-8 file path.
// Must return NULL silently if the file does not exist or is not an image
// (used by io_try_load_image for arbitrary project file previews).
u8 *io_image_decode_file(const char *path, i32 *width, i32 *height,
                         i32 *channels, i32 desired_channels);

// Encode tightly packed 8-bit straight-alpha pixels (channels 1..4: Gray,
// Gray+Alpha, RGB, RGBA) to a PNG file at path. Returns true on success.
ns_bool io_image_encode_png_file(const char *path, i32 width, i32 height,
                                 i32 channels, const u8 *data);
