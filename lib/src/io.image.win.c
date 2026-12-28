#define COBJMACROS
#define WIN32_LEAN_AND_MEAN
#include "io.internal.h"
#include "io.webp.internal.h"

#include <initguid.h>
#include <windows.h>
#include <wincodec.h>

#ifdef _MSC_VER
// Windows SDK wincodec.h declares IID_IWICImagingFactory extern; define it locally
// so static linking does not require redistributing uuid.lib.
const GUID IID_IWICImagingFactory = {
    0xec5ec8a9, 0xc395, 0x4314, {0x9c, 0x77, 0x54, 0xd7, 0xa9, 0x35, 0xff, 0x70}
};
#endif
#include <limits.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static ns_bool io_win_com_init(ns_bool *need_uninit) {
    *need_uninit = false;
    const HRESULT hr = CoInitializeEx(NULL, COINIT_APARTMENTTHREADED);
    if (hr == S_OK || hr == S_FALSE) {
        *need_uninit = true;
        return true;
    }
    return hr == RPC_E_CHANGED_MODE;
}

static wchar_t *io_win_utf8_to_wide(const char *path) {
    if (!path || !path[0]) return NULL;
    const int needed = MultiByteToWideChar(CP_UTF8, 0, path, -1, NULL, 0);
    if (needed <= 0) return NULL;
    wchar_t *wide = (wchar_t *)malloc((size_t)needed * sizeof(wchar_t));
    if (!wide) return NULL;
    if (MultiByteToWideChar(CP_UTF8, 0, path, -1, wide, needed) <= 0) {
        free(wide);
        return NULL;
    }
    return wide;
}

static ns_bool io_win_create_factory(IWICImagingFactory **out_factory) {
    return SUCCEEDED(CoCreateInstance(&CLSID_WICImagingFactory, NULL, CLSCTX_INPROC_SERVER,
                                      &IID_IWICImagingFactory, (void **)out_factory));
}

ns_bool io_image_info_memory(const u8 *bytes, size_t size, i32 *width, i32 *height) {
    if (!bytes || size == 0 || size > (size_t)UINT32_MAX) return false;
    if (io_is_webp(bytes, size)) return io_webp_read(bytes, size, width, height, NULL, 0, NULL);
    ns_bool need_uninit = false;
    if (!io_win_com_init(&need_uninit)) return false;

    ns_bool ok = false;
    IWICImagingFactory *factory = NULL;
    IWICStream *stream = NULL;
    IWICBitmapDecoder *decoder = NULL;
    IWICBitmapFrameDecode *frame = NULL;

    if (io_win_create_factory(&factory) &&
        SUCCEEDED(IWICImagingFactory_CreateStream(factory, &stream)) &&
        SUCCEEDED(IWICStream_InitializeFromMemory(stream, (BYTE *)(uintptr_t)bytes, (DWORD)size)) &&
        SUCCEEDED(IWICImagingFactory_CreateDecoderFromStream(factory, (IStream *)stream, NULL,
                                                             WICDecodeMetadataCacheOnDemand, &decoder)) &&
        SUCCEEDED(IWICBitmapDecoder_GetFrame(decoder, 0, &frame))) {
        UINT w = 0;
        UINT h = 0;
        if (SUCCEEDED(IWICBitmapFrameDecode_GetSize(frame, &w, &h)) &&
            w > 0 && h > 0 && w <= (UINT)INT32_MAX && h <= (UINT)INT32_MAX) {
            if (width) *width = (i32)w;
            if (height) *height = (i32)h;
            ok = true;
        }
    }

    if (frame) IWICBitmapFrameDecode_Release(frame);
    if (decoder) IWICBitmapDecoder_Release(decoder);
    if (stream) IWICStream_Release(stream);
    if (factory) IWICImagingFactory_Release(factory);
    if (need_uninit) CoUninitialize();
    return ok;
}

static ns_bool io_win_is_gray_opaque(const WICPixelFormatGUID *fmt) {
    return IsEqualGUID(fmt, &GUID_WICPixelFormatBlackWhite) ||
           IsEqualGUID(fmt, &GUID_WICPixelFormat2bppGray) ||
           IsEqualGUID(fmt, &GUID_WICPixelFormat4bppGray) ||
           IsEqualGUID(fmt, &GUID_WICPixelFormat8bppGray) ||
           IsEqualGUID(fmt, &GUID_WICPixelFormat16bppGray) ||
           IsEqualGUID(fmt, &GUID_WICPixelFormat32bppGrayFloat);
}

static ns_bool io_win_is_indexed(const WICPixelFormatGUID *fmt) {
    return IsEqualGUID(fmt, &GUID_WICPixelFormat1bppIndexed) ||
           IsEqualGUID(fmt, &GUID_WICPixelFormat2bppIndexed) ||
           IsEqualGUID(fmt, &GUID_WICPixelFormat4bppIndexed) ||
           IsEqualGUID(fmt, &GUID_WICPixelFormat8bppIndexed);
}

static ns_bool io_win_is_rgb_opaque(const WICPixelFormatGUID *fmt) {
    return IsEqualGUID(fmt, &GUID_WICPixelFormat24bppRGB) ||
           IsEqualGUID(fmt, &GUID_WICPixelFormat24bppBGR) ||
           IsEqualGUID(fmt, &GUID_WICPixelFormat32bppBGR) ||
           IsEqualGUID(fmt, &GUID_WICPixelFormat32bppRGB) ||
           IsEqualGUID(fmt, &GUID_WICPixelFormat32bppBGR101010) ||
           IsEqualGUID(fmt, &GUID_WICPixelFormat48bppRGB) ||
           IsEqualGUID(fmt, &GUID_WICPixelFormat48bppBGR) ||
           IsEqualGUID(fmt, &GUID_WICPixelFormat16bppBGR555) ||
           IsEqualGUID(fmt, &GUID_WICPixelFormat16bppBGR565) ||
           IsEqualGUID(fmt, &GUID_WICPixelFormat32bppCMYK) ||
           IsEqualGUID(fmt, &GUID_WICPixelFormat64bppCMYK) ||
           IsEqualGUID(fmt, &GUID_WICPixelFormat96bppRGBFloat) ||
           IsEqualGUID(fmt, &GUID_WICPixelFormat128bppRGBFloat);
}

static ns_bool io_win_palette_has_alpha(IWICImagingFactory *factory, IWICBitmapFrameDecode *frame) {
    IWICPalette *palette = NULL;
    if (FAILED(IWICImagingFactory_CreatePalette(factory, &palette))) return true;
    BOOL has_alpha = FALSE;
    if (FAILED(IWICBitmapFrameDecode_CopyPalette(frame, palette)) ||
        FAILED(IWICPalette_HasAlpha(palette, &has_alpha))) {
        IWICPalette_Release(palette);
        return true;
    }
    IWICPalette_Release(palette);
    return has_alpha != FALSE;
}

static u8 *io_win_decode_frame(IWICImagingFactory *factory, IWICBitmapFrameDecode *frame,
                               i32 *width, i32 *height, i32 *channels,
                               i32 desired_channels) {
    if (desired_channels != 0 && desired_channels != 4) return NULL;
    UINT w = 0;
    UINT h = 0;
    if (FAILED(IWICBitmapFrameDecode_GetSize(frame, &w, &h)) ||
        w == 0 || h == 0 || w > (UINT)INT32_MAX || h > (UINT)INT32_MAX ||
        (u64)w * (u64)h * 4u > (u64)INT32_MAX) {
        return NULL;
    }

    WICPixelFormatGUID src_fmt;
    if (FAILED(IWICBitmapFrameDecode_GetPixelFormat(frame, &src_fmt))) return NULL;

    WICPixelFormatGUID dst_fmt = GUID_WICPixelFormat32bppRGBA;
    i32 out_ch = 4;
    if (desired_channels == 0) {
        if (io_win_is_gray_opaque(&src_fmt)) {
            dst_fmt = GUID_WICPixelFormat8bppGray;
            out_ch = 1;
        } else if (io_win_is_indexed(&src_fmt)) {
            if (!io_win_palette_has_alpha(factory, frame)) {
                dst_fmt = GUID_WICPixelFormat24bppRGB;
                out_ch = 3;
            }
        } else if (io_win_is_rgb_opaque(&src_fmt)) {
            dst_fmt = GUID_WICPixelFormat24bppRGB;
            out_ch = 3;
        }
    }

    const UINT stride = w * (UINT)out_ch;
    const UINT byte_size = stride * h;
    u8 *pixels = (u8 *)malloc((size_t)byte_size);
    if (!pixels) return NULL;

    HRESULT hr = E_FAIL;
    if (IsEqualGUID(&src_fmt, &dst_fmt)) {
        hr = IWICBitmapFrameDecode_CopyPixels(frame, NULL, stride, byte_size, pixels);
    } else {
        IWICFormatConverter *converter = NULL;
        if (SUCCEEDED(IWICImagingFactory_CreateFormatConverter(factory, &converter)) &&
            SUCCEEDED(IWICFormatConverter_Initialize(converter, (IWICBitmapSource *)frame,
                                                     &dst_fmt, WICBitmapDitherTypeNone,
                                                     NULL, 0.0, WICBitmapPaletteTypeCustom))) {
            hr = IWICFormatConverter_CopyPixels(converter, NULL, stride, byte_size, pixels);
        }
        if (converter) IWICFormatConverter_Release(converter);
    }

    if (FAILED(hr)) {
        free(pixels);
        return NULL;
    }

    if (width) *width = (i32)w;
    if (height) *height = (i32)h;
    if (channels) *channels = out_ch;
    return pixels;
}

u8 *io_image_decode_memory(const u8 *bytes, size_t size, i32 *width, i32 *height,
                           i32 *channels, i32 desired_channels) {
    if (!bytes || size == 0 || size > (size_t)UINT32_MAX) return NULL;
    if (io_is_webp(bytes, size)) {
        u8 *data = NULL;
        io_webp_read(bytes, size, width, height, channels, desired_channels, &data);
        return data;
    }
    ns_bool need_uninit = false;
    if (!io_win_com_init(&need_uninit)) return NULL;

    u8 *pixels = NULL;
    IWICImagingFactory *factory = NULL;
    IWICStream *stream = NULL;
    IWICBitmapDecoder *decoder = NULL;
    IWICBitmapFrameDecode *frame = NULL;

    if (io_win_create_factory(&factory) &&
        SUCCEEDED(IWICImagingFactory_CreateStream(factory, &stream)) &&
        SUCCEEDED(IWICStream_InitializeFromMemory(stream, (BYTE *)(uintptr_t)bytes, (DWORD)size)) &&
        SUCCEEDED(IWICImagingFactory_CreateDecoderFromStream(factory, (IStream *)stream, NULL,
                                                             WICDecodeMetadataCacheOnDemand, &decoder)) &&
        SUCCEEDED(IWICBitmapDecoder_GetFrame(decoder, 0, &frame))) {
        pixels = io_win_decode_frame(factory, frame, width, height, channels, desired_channels);
    }

    if (frame) IWICBitmapFrameDecode_Release(frame);
    if (decoder) IWICBitmapDecoder_Release(decoder);
    if (stream) IWICStream_Release(stream);
    if (factory) IWICImagingFactory_Release(factory);
    if (need_uninit) CoUninitialize();
    return pixels;
}

u8 *io_image_decode_file(const char *path, i32 *width, i32 *height,
                         i32 *channels, i32 desired_channels) {
    wchar_t *wpath = io_win_utf8_to_wide(path);
    if (!wpath) return NULL;

    // Use the same decoder for paths and embedded bytes. Windows does not
    // always have a WebP WIC codec installed.
    HANDLE file = CreateFileW(wpath, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_DELETE, NULL,
                              OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    free(wpath);
    if (file == INVALID_HANDLE_VALUE) return NULL;
    LARGE_INTEGER size;
    u8 *pixels = NULL;
    if (GetFileSizeEx(file, &size) && size.QuadPart > 0 && size.QuadPart <= UINT32_MAX) {
        HANDLE map = CreateFileMappingW(file, NULL, PAGE_READONLY, 0, 0, NULL);
        if (map) {
            const u8 *bytes = MapViewOfFile(map, FILE_MAP_READ, 0, 0, 0);
            if (bytes) {
                pixels = io_image_decode_memory(bytes, (size_t)size.QuadPart, width, height,
                                                channels, desired_channels);
                UnmapViewOfFile(bytes);
            }
            CloseHandle(map);
        }
    }
    CloseHandle(file);
    return pixels;
}

ns_bool io_image_encode_png_file(const char *path, i32 width, i32 height,
                                 i32 channels, const u8 *data) {
    if (!path || !path[0] || !data || width <= 0 || height <= 0 ||
        channels < 1 || channels > 4) {
        return false;
    }
    if ((u64)width * (u64)height * 4u > (u64)INT32_MAX) return false;

    wchar_t *wpath = io_win_utf8_to_wide(path);
    if (!wpath) return false;

    ns_bool need_uninit = false;
    if (!io_win_com_init(&need_uninit)) {
        free(wpath);
        return false;
    }

    const size_t pixel_count = (size_t)width * (size_t)height;
    const u8 *src_bytes = data;
    u8 *converted = NULL;
    WICPixelFormatGUID wanted_fmt;
    UINT stride = 0;

    if (channels == 1) {
        wanted_fmt = GUID_WICPixelFormat8bppGray;
        stride = (UINT)width;
    } else if (channels == 3) {
        wanted_fmt = GUID_WICPixelFormat24bppBGR;
        stride = (UINT)width * 3u;
        converted = (u8 *)malloc(pixel_count * 3u);
        if (!converted) {
            if (need_uninit) CoUninitialize();
            free(wpath);
            return false;
        }
        for (size_t i = 0; i < pixel_count; i++) {
            converted[i * 3 + 0] = data[i * 3 + 2];
            converted[i * 3 + 1] = data[i * 3 + 1];
            converted[i * 3 + 2] = data[i * 3 + 0];
        }
        src_bytes = converted;
    } else {
        wanted_fmt = GUID_WICPixelFormat32bppBGRA;
        stride = (UINT)width * 4u;
        converted = (u8 *)malloc(pixel_count * 4u);
        if (!converted) {
            if (need_uninit) CoUninitialize();
            free(wpath);
            return false;
        }
        if (channels == 4) {
            for (size_t i = 0; i < pixel_count; i++) {
                converted[i * 4 + 0] = data[i * 4 + 2];
                converted[i * 4 + 1] = data[i * 4 + 1];
                converted[i * 4 + 2] = data[i * 4 + 0];
                converted[i * 4 + 3] = data[i * 4 + 3];
            }
        } else {
            for (size_t i = 0; i < pixel_count; i++) {
                const u8 g = data[i * 2 + 0];
                const u8 a = data[i * 2 + 1];
                converted[i * 4 + 0] = g;
                converted[i * 4 + 1] = g;
                converted[i * 4 + 2] = g;
                converted[i * 4 + 3] = a;
            }
        }
        src_bytes = converted;
    }

    ns_bool ok = false;
    IWICImagingFactory *factory = NULL;
    IWICStream *stream = NULL;
    IWICBitmapEncoder *encoder = NULL;
    IWICBitmapFrameEncode *frame = NULL;
    WICPixelFormatGUID actual_fmt = wanted_fmt;

    if (io_win_create_factory(&factory) &&
        SUCCEEDED(IWICImagingFactory_CreateStream(factory, &stream)) &&
        SUCCEEDED(IWICStream_InitializeFromFilename(stream, wpath, GENERIC_WRITE)) &&
        SUCCEEDED(IWICImagingFactory_CreateEncoder(factory, &GUID_ContainerFormatPng, NULL, &encoder)) &&
        SUCCEEDED(IWICBitmapEncoder_Initialize(encoder, (IStream *)stream, WICBitmapEncoderNoCache)) &&
        SUCCEEDED(IWICBitmapEncoder_CreateNewFrame(encoder, &frame, NULL)) &&
        SUCCEEDED(IWICBitmapFrameEncode_Initialize(frame, NULL)) &&
        SUCCEEDED(IWICBitmapFrameEncode_SetSize(frame, (UINT)width, (UINT)height)) &&
        SUCCEEDED(IWICBitmapFrameEncode_SetPixelFormat(frame, &actual_fmt)) &&
        IsEqualGUID(&actual_fmt, &wanted_fmt) &&
        SUCCEEDED(IWICBitmapFrameEncode_WritePixels(frame, (UINT)height, stride,
                                                    stride * (UINT)height, (BYTE *)(uintptr_t)src_bytes)) &&
        SUCCEEDED(IWICBitmapFrameEncode_Commit(frame)) &&
        SUCCEEDED(IWICBitmapEncoder_Commit(encoder))) {
        ok = true;
    }

    if (frame) IWICBitmapFrameEncode_Release(frame);
    if (encoder) IWICBitmapEncoder_Release(encoder);
    if (stream) IWICStream_Release(stream);
    if (factory) IWICImagingFactory_Release(factory);
    free(converted);
    if (!ok) _wremove(wpath);
    if (need_uninit) CoUninitialize();
    free(wpath);
    return ok;
}
