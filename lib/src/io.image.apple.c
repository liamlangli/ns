#include "io.internal.h"

#include <CoreFoundation/CoreFoundation.h>
#include <CoreGraphics/CoreGraphics.h>
#include <ImageIO/ImageIO.h>
#include <limits.h>

static void io_apple_set_meta(i32 *width, i32 *height, i32 *channels,
                              i32 w, i32 h, i32 ch) {
    if (width) *width = w;
    if (height) *height = h;
    if (channels) *channels = ch;
}

static ns_bool io_apple_cfnumber_i32(CFDictionaryRef dict, const void *key, i32 *out) {
    const void *value = CFDictionaryGetValue(dict, key);
    if (!value || CFGetTypeID(value) != CFNumberGetTypeID()) return false;
    i32 n = 0;
    if (!CFNumberGetValue((CFNumberRef)value, kCFNumberSInt32Type, &n)) return false;
    *out = n;
    return true;
}

ns_bool io_image_info_memory(const u8 *bytes, size_t size, i32 *width, i32 *height) {
    if (!bytes || size == 0 || size > (size_t)LONG_MAX) return false;
    CFDataRef data = CFDataCreateWithBytesNoCopy(kCFAllocatorDefault, bytes, (CFIndex)size, kCFAllocatorNull);
    if (!data) return false;
    CGImageSourceRef src = CGImageSourceCreateWithData(data, NULL);
    if (!src || !CGImageSourceGetType(src) || CGImageSourceGetCount(src) == 0) {
        if (src) CFRelease(src);
        CFRelease(data);
        return false;
    }
    CFDictionaryRef props = CGImageSourceCopyPropertiesAtIndex(src, 0, NULL);
    i32 w = 0;
    i32 h = 0;
    ns_bool ok = props &&
                 io_apple_cfnumber_i32(props, kCGImagePropertyPixelWidth, &w) &&
                 io_apple_cfnumber_i32(props, kCGImagePropertyPixelHeight, &h) &&
                 w > 0 && h > 0;
    if (ok) {
        if (width) *width = w;
        if (height) *height = h;
    }
    if (props) CFRelease(props);
    CFRelease(src);
    CFRelease(data);
    return ok;
}

static ns_bool io_apple_direct_layout(CGColorSpaceModel model, CGImageAlphaInfo alpha,
                                      size_t bpc, size_t bpp, uint32_t byte_order,
                                      size_t *out_comps, i32 *out_natural_ch) {
    if (bpc != 8 && bpc != 16) return false;
    size_t expected_comps = 0;
    i32 natural_ch = 0;
    if (model == kCGColorSpaceModelMonochrome) {
        switch (alpha) {
        case kCGImageAlphaNone:
            expected_comps = 1;
            natural_ch = 1;
            break;
        case kCGImageAlphaNoneSkipLast:
        case kCGImageAlphaNoneSkipFirst:
            expected_comps = 2;
            natural_ch = 1;
            break;
        case kCGImageAlphaLast:
        case kCGImageAlphaFirst:
            expected_comps = 2;
            natural_ch = 2;
            break;
        default:
            return false;
        }
    } else if (model == kCGColorSpaceModelRGB) {
        switch (alpha) {
        case kCGImageAlphaNone:
            expected_comps = 3;
            natural_ch = 3;
            break;
        case kCGImageAlphaNoneSkipLast:
        case kCGImageAlphaNoneSkipFirst:
            expected_comps = 4;
            natural_ch = 3;
            break;
        case kCGImageAlphaLast:
        case kCGImageAlphaFirst:
            expected_comps = 4;
            natural_ch = 4;
            break;
        default:
            return false;
        }
    } else {
        return false;
    }

    if (bpp != expected_comps * bpc) return false;
    if (bpc == 8) {
        if (bpp == 32) {
            if (byte_order != kCGBitmapByteOrderDefault &&
                byte_order != kCGBitmapByteOrder32Big &&
                byte_order != kCGBitmapByteOrder32Little) {
                return false;
            }
        } else if (byte_order != kCGBitmapByteOrderDefault) {
            return false;
        }
    } else {
        if (byte_order != kCGBitmapByteOrderDefault &&
            byte_order != kCGBitmapByteOrder16Big &&
            byte_order != kCGBitmapByteOrder16Little) {
            return false;
        }
    }
    *out_comps = expected_comps;
    *out_natural_ch = natural_ch;
    return true;
}

static u8 *io_apple_decode_direct(CGImageRef cg_img, size_t w, size_t h,
                                  i32 desired_channels, i32 *out_channels) {
    const size_t bpc = CGImageGetBitsPerComponent(cg_img);
    const size_t bpp = CGImageGetBitsPerPixel(cg_img);
    const size_t bpr = CGImageGetBytesPerRow(cg_img);
    const CGBitmapInfo info = CGImageGetBitmapInfo(cg_img);
    const CGImageAlphaInfo alpha = (CGImageAlphaInfo)(info & kCGBitmapAlphaInfoMask);
    const uint32_t byte_order = (uint32_t)(info & kCGBitmapByteOrderMask);
    const ns_bool is_float = (info & kCGBitmapFloatComponents) != 0;
    const ns_bool is_premul = (alpha == kCGImageAlphaPremultipliedLast ||
                               alpha == kCGImageAlphaPremultipliedFirst);
    if (is_float || is_premul) return NULL;

    CGColorSpaceRef cs = CGImageGetColorSpace(cg_img);
    const CGColorSpaceModel model = cs ? CGColorSpaceGetModel(cs) : kCGColorSpaceModelUnknown;
    size_t comps = 0;
    i32 natural_ch = 0;
    if (!io_apple_direct_layout(model, alpha, bpc, bpp, byte_order, &comps, &natural_ch)) {
        return NULL;
    }

    const size_t pixel_bytes = bpp / 8;
    if (bpr < w * pixel_bytes) return NULL;

    CGDataProviderRef provider = CGImageGetDataProvider(cg_img);
    if (!provider) return NULL;
    CFDataRef raw = CGDataProviderCopyData(provider);
    if (!raw) return NULL;

    const size_t needed = (h - 1) * bpr + w * pixel_bytes;
    if (CFDataGetLength(raw) < (CFIndex)needed) {
        CFRelease(raw);
        return NULL;
    }

    const i32 out_ch = (desired_channels == 4) ? 4 : natural_ch;
    u8 *out = (u8 *)malloc(w * h * (size_t)out_ch);
    if (!out) {
        CFRelease(raw);
        return NULL;
    }

    const u8 *src_bytes = CFDataGetBytePtr(raw);
    const ns_bool can_memcpy_rows =
        (bpc == 8 && out_ch == (i32)comps &&
         byte_order != kCGBitmapByteOrder32Little &&
         (alpha == kCGImageAlphaNone || alpha == kCGImageAlphaLast));

    if (can_memcpy_rows) {
        const size_t row_bytes = w * (size_t)out_ch;
        for (size_t y = 0; y < h; y++) {
            memcpy(out + y * row_bytes, src_bytes + y * bpr, row_bytes);
        }
    } else {
        const ns_bool little32 = (bpc == 8 && bpp == 32 && byte_order == kCGBitmapByteOrder32Little);
        const ns_bool little16 = (bpc == 16 && byte_order == kCGBitmapByteOrder16Little);
        for (size_t y = 0; y < h; y++) {
            const u8 *row = src_bytes + y * bpr;
            u8 *dst = out + y * w * (size_t)out_ch;
            for (size_t x = 0; x < w; x++) {
                const u8 *p = row + x * pixel_bytes;
                u8 c[4] = {0, 0, 0, 255};
                if (bpc == 8) {
                    if (little32) {
                        c[0] = p[3];
                        c[1] = p[2];
                        c[2] = p[1];
                        c[3] = p[0];
                    } else {
                        for (size_t k = 0; k < comps; k++) c[k] = p[k];
                    }
                } else {
                    for (size_t k = 0; k < comps; k++) {
                        c[k] = little16 ? p[k * 2 + 1] : p[k * 2];
                    }
                }

                if (model == kCGColorSpaceModelMonochrome) {
                    const u8 g = (alpha == kCGImageAlphaFirst || alpha == kCGImageAlphaNoneSkipFirst) ? c[1] : c[0];
                    const u8 a = (alpha == kCGImageAlphaLast)  ? c[1]
                               : (alpha == kCGImageAlphaFirst) ? c[0]
                                                               : 255;
                    if (out_ch == 1) {
                        dst[0] = g;
                    } else if (out_ch == 2) {
                        dst[0] = g;
                        dst[1] = a;
                    } else {
                        dst[0] = g;
                        dst[1] = g;
                        dst[2] = g;
                        dst[3] = a;
                    }
                } else {
                    const ns_bool alpha_first = (alpha == kCGImageAlphaFirst || alpha == kCGImageAlphaNoneSkipFirst);
                    const u8 r = alpha_first ? c[1] : c[0];
                    const u8 g = alpha_first ? c[2] : c[1];
                    const u8 b = alpha_first ? c[3] : c[2];
                    const u8 a = (alpha == kCGImageAlphaLast)  ? c[3]
                               : (alpha == kCGImageAlphaFirst) ? c[0]
                                                               : 255;
                    dst[0] = r;
                    dst[1] = g;
                    dst[2] = b;
                    if (out_ch == 4) dst[3] = a;
                }
                dst += out_ch;
            }
        }
    }

    CFRelease(raw);
    *out_channels = out_ch;
    return out;
}

static u8 *io_apple_decode_bitmap_context(CGImageRef cg_img, size_t w, size_t h,
                                          i32 desired_channels, i32 *out_channels) {
    const CGBitmapInfo info = CGImageGetBitmapInfo(cg_img);
    const CGImageAlphaInfo alpha = (CGImageAlphaInfo)(info & kCGBitmapAlphaInfoMask);
    CGColorSpaceRef src_cs = CGImageGetColorSpace(cg_img);
    const CGColorSpaceModel model = src_cs ? CGColorSpaceGetModel(src_cs) : kCGColorSpaceModelUnknown;
    const ns_bool has_alpha =
        (alpha == kCGImageAlphaLast || alpha == kCGImageAlphaFirst ||
         alpha == kCGImageAlphaPremultipliedLast || alpha == kCGImageAlphaPremultipliedFirst ||
         alpha == kCGImageAlphaOnly);

    if (desired_channels == 0 && model == kCGColorSpaceModelMonochrome && !has_alpha) {
        CGColorSpaceRef gray_cs = CGColorSpaceCreateDeviceGray();
        if (!gray_cs) return NULL;
        u8 *out = (u8 *)calloc(w * h, 1);
        if (!out) {
            CGColorSpaceRelease(gray_cs);
            return NULL;
        }
        CGContextRef ctx = CGBitmapContextCreate(out, w, h, 8, w, gray_cs, kCGImageAlphaNone);
        CGColorSpaceRelease(gray_cs);
        if (!ctx) {
            free(out);
            return NULL;
        }
        CGContextDrawImage(ctx, CGRectMake(0, 0, (CGFloat)w, (CGFloat)h), cg_img);
        CGContextRelease(ctx);
        *out_channels = 1;
        return out;
    }

    CGColorSpaceRef srgb = CGColorSpaceCreateWithName(kCGColorSpaceSRGB);
    if (!srgb) srgb = CGColorSpaceCreateDeviceRGB();
    if (!srgb) return NULL;

    u8 *rgba = (u8 *)calloc(w * h, 4);
    if (!rgba) {
        CGColorSpaceRelease(srgb);
        return NULL;
    }

    const uint32_t ctx_info = has_alpha
        ? ((uint32_t)kCGImageAlphaPremultipliedLast | (uint32_t)kCGBitmapByteOrder32Big)
        : ((uint32_t)kCGImageAlphaNoneSkipLast | (uint32_t)kCGBitmapByteOrder32Big);
    CGContextRef ctx = CGBitmapContextCreate(rgba, w, h, 8, w * 4, srgb, ctx_info);
    CGColorSpaceRelease(srgb);
    if (!ctx) {
        free(rgba);
        return NULL;
    }
    CGContextDrawImage(ctx, CGRectMake(0, 0, (CGFloat)w, (CGFloat)h), cg_img);
    CGContextRelease(ctx);

    const size_t pixels = w * h;
    if (!has_alpha) {
        if (desired_channels == 4) {
            for (size_t i = 0; i < pixels; i++) rgba[i * 4 + 3] = 255;
            *out_channels = 4;
            return rgba;
        }
        u8 *rgb = (u8 *)malloc(pixels * 3);
        if (!rgb) {
            free(rgba);
            return NULL;
        }
        for (size_t i = 0; i < pixels; i++) {
            rgb[i * 3 + 0] = rgba[i * 4 + 0];
            rgb[i * 3 + 1] = rgba[i * 4 + 1];
            rgb[i * 3 + 2] = rgba[i * 4 + 2];
        }
        free(rgba);
        *out_channels = 3;
        return rgb;
    }

    for (size_t i = 0; i < pixels; i++) {
        u8 *p = rgba + i * 4;
        const u8 a = p[3];
        if (a > 0 && a < 255) {
            for (size_t c = 0; c < 3; c++) {
                u32 v = ((u32)p[c] * 255u + (u32)a / 2u) / (u32)a;
                p[c] = (u8)(v > 255u ? 255u : v);
            }
        }
    }
    *out_channels = 4;
    return rgba;
}

static u8 *io_apple_decode_source(CGImageSourceRef src, i32 *width, i32 *height,
                                  i32 *channels, i32 desired_channels) {
    if (!src || !CGImageSourceGetType(src) || CGImageSourceGetCount(src) == 0) return NULL;
    if (desired_channels != 0 && desired_channels != 4) return NULL;

    CGImageRef cg_img = CGImageSourceCreateImageAtIndex(src, 0, NULL);
    if (!cg_img) return NULL;

    const size_t w = CGImageGetWidth(cg_img);
    const size_t h = CGImageGetHeight(cg_img);
    if (w == 0 || h == 0 || w > (size_t)INT32_MAX || h > (size_t)INT32_MAX ||
        (u64)w * (u64)h * 4u > (u64)INT32_MAX) {
        CGImageRelease(cg_img);
        return NULL;
    }

    i32 out_ch = 0;
    u8 *pixels = io_apple_decode_direct(cg_img, w, h, desired_channels, &out_ch);
    if (!pixels) {
        pixels = io_apple_decode_bitmap_context(cg_img, w, h, desired_channels, &out_ch);
    }
    CGImageRelease(cg_img);
    if (!pixels) return NULL;

    io_apple_set_meta(width, height, channels, (i32)w, (i32)h, out_ch);
    return pixels;
}

u8 *io_image_decode_memory(const u8 *bytes, size_t size, i32 *width, i32 *height,
                           i32 *channels, i32 desired_channels) {
    if (!bytes || size == 0 || size > (size_t)LONG_MAX) return NULL;
    CFDataRef data = CFDataCreateWithBytesNoCopy(kCFAllocatorDefault, bytes, (CFIndex)size, kCFAllocatorNull);
    if (!data) return NULL;
    CGImageSourceRef src = CGImageSourceCreateWithData(data, NULL);
    u8 *pixels = io_apple_decode_source(src, width, height, channels, desired_channels);
    if (src) CFRelease(src);
    CFRelease(data);
    return pixels;
}

u8 *io_image_decode_file(const char *path, i32 *width, i32 *height,
                         i32 *channels, i32 desired_channels) {
    if (!path || !path[0]) return NULL;
    CFURLRef url = CFURLCreateFromFileSystemRepresentation(
        kCFAllocatorDefault, (const UInt8 *)path, (CFIndex)strlen(path), false);
    if (!url) return NULL;
    CGImageSourceRef src = CGImageSourceCreateWithURL(url, NULL);
    u8 *pixels = io_apple_decode_source(src, width, height, channels, desired_channels);
    if (src) CFRelease(src);
    CFRelease(url);
    return pixels;
}

ns_bool io_image_encode_png_file(const char *path, i32 width, i32 height,
                                 i32 channels, const u8 *data) {
    if (!path || !path[0] || !data || width <= 0 || height <= 0 ||
        channels < 1 || channels > 4) {
        return false;
    }
    const u64 byte_count_64 = (u64)width * (u64)height * (u64)channels;
    if (byte_count_64 == 0 || byte_count_64 > (u64)INT32_MAX) return false;

    CGColorSpaceRef cs = (channels <= 2) ? CGColorSpaceCreateDeviceGray()
                                         : CGColorSpaceCreateDeviceRGB();
    if (!cs) return false;

    const CGBitmapInfo bitmap_info =
        (channels == 1) ? (CGBitmapInfo)kCGImageAlphaNone
      : (channels == 2) ? (CGBitmapInfo)kCGImageAlphaLast
      : (channels == 3) ? (CGBitmapInfo)kCGImageAlphaNone
                        : (CGBitmapInfo)((uint32_t)kCGImageAlphaLast | (uint32_t)kCGBitmapByteOrderDefault);

    CGDataProviderRef provider = CGDataProviderCreateWithData(NULL, data, (size_t)byte_count_64, NULL);
    if (!provider) {
        CGColorSpaceRelease(cs);
        return false;
    }

    const size_t bits_per_pixel = (size_t)channels * 8u;
    const size_t bytes_per_row = (size_t)width * (size_t)channels;
    CGImageRef cg_img = CGImageCreate((size_t)width, (size_t)height, 8, bits_per_pixel,
                                      bytes_per_row, cs, bitmap_info, provider,
                                      NULL, false, kCGRenderingIntentDefault);
    CGDataProviderRelease(provider);
    CGColorSpaceRelease(cs);
    if (!cg_img) return false;

    CFURLRef url = CFURLCreateFromFileSystemRepresentation(
        kCFAllocatorDefault, (const UInt8 *)path, (CFIndex)strlen(path), false);
    if (!url) {
        CGImageRelease(cg_img);
        return false;
    }

    CGImageDestinationRef dst = CGImageDestinationCreateWithURL(url, CFSTR("public.png"), 1, NULL);
    CFRelease(url);
    if (!dst) {
        CGImageRelease(cg_img);
        return false;
    }

    CGImageDestinationAddImage(dst, cg_img, NULL);
    const ns_bool ok = CGImageDestinationFinalize(dst);
    CFRelease(dst);
    CGImageRelease(cg_img);
    return ok;
}
