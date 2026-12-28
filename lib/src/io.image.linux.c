#include "io.internal.h"

#include <limits.h>
#include <setjmp.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <jpeglib.h>
#include <png.h>
#include <webp/decode.h>
#include <sys/mman.h>
#include <sys/stat.h>

typedef struct io_mem_cursor {
    const u8 *bytes;
    size_t size;
    size_t offset;
} io_mem_cursor;

typedef struct io_png_read_state {
    png_structp png;
    png_infop info;
    u8 *pixels;
    png_bytep *rows;
    i32 width;
    i32 height;
    i32 channels;
} io_png_read_state;

typedef struct io_png_write_state {
    png_structp png;
    png_infop info;
    png_bytep *rows;
} io_png_write_state;

typedef struct io_jpeg_err {
    struct jpeg_error_mgr pub;
    jmp_buf jmp;
} io_jpeg_err;

typedef struct io_jpeg_read_state {
    struct jpeg_decompress_struct cinfo;
    struct io_jpeg_err jerr;
    u8 *pixels;
    u8 *scratch_row;
    i32 width;
    i32 height;
    i32 channels;
} io_jpeg_read_state;

static void io_png_error_fn(png_structp png, png_const_charp message) {
    ns_unused(message);
    longjmp(png_jmpbuf(png), 1);
}

static void io_png_warn_fn(png_structp png, png_const_charp message) {
    ns_unused(png);
    ns_unused(message);
}

static void io_png_read_mem_cb(png_structp png, png_bytep out, png_size_t count) {
    io_mem_cursor *cur = (io_mem_cursor *)png_get_io_ptr(png);
    if (!cur || count > cur->size - cur->offset) {
        png_error(png, "eof");
        return;
    }
    memcpy(out, cur->bytes + cur->offset, count);
    cur->offset += count;
}

static void io_jpeg_error_exit(j_common_ptr cinfo) {
    io_jpeg_err *err = (io_jpeg_err *)cinfo->err;
    longjmp(err->jmp, 1);
}

static void io_jpeg_output_message(j_common_ptr cinfo) {
    ns_unused(cinfo);
}

static ns_bool io_is_png(const u8 *bytes, size_t size) {
    return bytes && size >= 8 && png_sig_cmp((png_const_bytep)bytes, 0, 8) == 0;
}

static ns_bool io_is_jpeg(const u8 *bytes, size_t size) {
    return bytes && size >= 2 && bytes[0] == 0xFF && bytes[1] == 0xD8;
}

static ns_bool io_png_info_run(io_png_read_state *st, io_mem_cursor *cur) {
    if (setjmp(png_jmpbuf(st->png))) return false;
    png_set_read_fn(st->png, cur, io_png_read_mem_cb);
    png_read_info(st->png, st->info);
    const png_uint_32 w = png_get_image_width(st->png, st->info);
    const png_uint_32 h = png_get_image_height(st->png, st->info);
    if (w == 0 || h == 0 || w > (png_uint_32)INT32_MAX || h > (png_uint_32)INT32_MAX) {
        return false;
    }
    st->width = (i32)w;
    st->height = (i32)h;
    return true;
}

static ns_bool io_png_info_memory(const u8 *bytes, size_t size, i32 *width, i32 *height) {
    io_png_read_state st = {0};
    st.png = png_create_read_struct(PNG_LIBPNG_VER_STRING, NULL, io_png_error_fn, io_png_warn_fn);
    if (!st.png) return false;
    st.info = png_create_info_struct(st.png);
    if (!st.info) {
        png_destroy_read_struct(&st.png, NULL, NULL);
        return false;
    }
    io_mem_cursor cur = {bytes, size, 0};
    const ns_bool ok = io_png_info_run(&st, &cur);
    png_destroy_read_struct(&st.png, &st.info, NULL);
    if (ok) {
        if (width) *width = st.width;
        if (height) *height = st.height;
    }
    return ok;
}

static ns_bool io_jpeg_info_run(io_jpeg_read_state *st, const u8 *bytes, size_t size) {
    if (setjmp(st->jerr.jmp)) return false;
    jpeg_create_decompress(&st->cinfo);
    jpeg_mem_src(&st->cinfo, (unsigned char *)(uintptr_t)bytes, (unsigned long)size);
    if (jpeg_read_header(&st->cinfo, TRUE) != JPEG_HEADER_OK) return false;
    if (st->cinfo.image_width == 0 || st->cinfo.image_height == 0 ||
        st->cinfo.image_width > (JDIMENSION)INT32_MAX ||
        st->cinfo.image_height > (JDIMENSION)INT32_MAX) {
        return false;
    }
    st->width = (i32)st->cinfo.image_width;
    st->height = (i32)st->cinfo.image_height;
    return true;
}

static ns_bool io_jpeg_info_memory(const u8 *bytes, size_t size, i32 *width, i32 *height) {
    if (size > (size_t)ULONG_MAX) return false;
    io_jpeg_read_state st = {0};
    st.cinfo.err = jpeg_std_error(&st.jerr.pub);
    st.jerr.pub.error_exit = io_jpeg_error_exit;
    st.jerr.pub.output_message = io_jpeg_output_message;
    const ns_bool ok = io_jpeg_info_run(&st, bytes, size);
    jpeg_destroy_decompress(&st.cinfo);
    if (ok) {
        if (width) *width = st.width;
        if (height) *height = st.height;
    }
    return ok;
}

static ns_bool io_is_webp(const u8 *bytes, size_t size) {
    return bytes && size >= 12 && memcmp(bytes, "RIFF", 4) == 0 && memcmp(bytes + 8, "WEBP", 4) == 0;
}

// Linux desktop previews load the same icons as the browser. Decode into
// caller-owned memory so io_image_destroy can use free() for every format.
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

ns_bool io_image_info_memory(const u8 *bytes, size_t size, i32 *width, i32 *height) {
    if (io_is_png(bytes, size)) return io_png_info_memory(bytes, size, width, height);
    if (io_is_jpeg(bytes, size)) return io_jpeg_info_memory(bytes, size, width, height);
    if (io_is_webp(bytes, size)) return io_webp_read(bytes, size, width, height, NULL, 0, NULL);
    return false;
}

static ns_bool io_png_decode_run(io_png_read_state *st, FILE *fp, io_mem_cursor *cur,
                                 i32 desired_channels) {
    if (setjmp(png_jmpbuf(st->png))) return false;
    if (fp) {
        png_init_io(st->png, fp);
    } else {
        png_set_read_fn(st->png, cur, io_png_read_mem_cb);
    }
    png_read_info(st->png, st->info);

    const png_uint_32 w = png_get_image_width(st->png, st->info);
    const png_uint_32 h = png_get_image_height(st->png, st->info);
    const int bit_depth = png_get_bit_depth(st->png, st->info);
    const int color_type = png_get_color_type(st->png, st->info);
    const ns_bool has_trns = png_get_valid(st->png, st->info, PNG_INFO_tRNS) != 0;

    if (w == 0 || h == 0 || w > (png_uint_32)INT32_MAX || h > (png_uint_32)INT32_MAX ||
        (u64)w * (u64)h * 4u > (u64)INT32_MAX) {
        return false;
    }

    if (bit_depth == 16) png_set_strip_16(st->png);
    if (color_type == PNG_COLOR_TYPE_PALETTE) png_set_palette_to_rgb(st->png);
    if (color_type == PNG_COLOR_TYPE_GRAY && bit_depth < 8) {
        png_set_expand_gray_1_2_4_to_8(st->png);
    }
    if (has_trns) png_set_tRNS_to_alpha(st->png);
    if (desired_channels == 4) {
        if (color_type == PNG_COLOR_TYPE_GRAY || color_type == PNG_COLOR_TYPE_GRAY_ALPHA) {
            png_set_gray_to_rgb(st->png);
        }
        if (!(color_type & PNG_COLOR_MASK_ALPHA) && !has_trns) {
            png_set_filler(st->png, 0xFF, PNG_FILLER_AFTER);
        }
    }

    png_read_update_info(st->png, st->info);

    const int channels = (int)png_get_channels(st->png, st->info);
    const size_t rowbytes = png_get_rowbytes(st->png, st->info);
    if (channels < 1 || channels > 4 || rowbytes != (size_t)w * (size_t)channels) {
        return false;
    }

    st->pixels = (u8 *)malloc((size_t)h * rowbytes);
    st->rows = (png_bytep *)malloc((size_t)h * sizeof(png_bytep));
    if (!st->pixels || !st->rows) return false;

    for (png_uint_32 y = 0; y < h; y++) {
        st->rows[y] = st->pixels + (size_t)y * rowbytes;
    }
    png_read_image(st->png, st->rows);
    png_read_end(st->png, NULL);

    st->width = (i32)w;
    st->height = (i32)h;
    st->channels = channels;
    return true;
}

static u8 *io_png_decode_common(FILE *fp, const u8 *bytes, size_t size,
                                i32 *width, i32 *height, i32 *channels,
                                i32 desired_channels) {
    if (desired_channels != 0 && desired_channels != 4) return NULL;
    io_png_read_state st = {0};
    st.png = png_create_read_struct(PNG_LIBPNG_VER_STRING, NULL, io_png_error_fn, io_png_warn_fn);
    if (!st.png) return NULL;
    st.info = png_create_info_struct(st.png);
    if (!st.info) {
        png_destroy_read_struct(&st.png, NULL, NULL);
        return NULL;
    }
    io_mem_cursor cur = {bytes, size, 0};
    const ns_bool ok = io_png_decode_run(&st, fp, &cur, desired_channels);
    free(st.rows);
    png_destroy_read_struct(&st.png, &st.info, NULL);
    if (!ok) {
        free(st.pixels);
        return NULL;
    }
    if (width) *width = st.width;
    if (height) *height = st.height;
    if (channels) *channels = st.channels;
    return st.pixels;
}

static ns_bool io_jpeg_decode_run(io_jpeg_read_state *st, FILE *fp, const u8 *bytes,
                                  size_t size, i32 desired_channels) {
    if (setjmp(st->jerr.jmp)) return false;
    jpeg_create_decompress(&st->cinfo);
    if (fp) {
        jpeg_stdio_src(&st->cinfo, fp);
    } else {
        jpeg_mem_src(&st->cinfo, (unsigned char *)(uintptr_t)bytes, (unsigned long)size);
    }
    if (jpeg_read_header(&st->cinfo, TRUE) != JPEG_HEADER_OK) return false;

    const ns_bool cmyk = (st->cinfo.jpeg_color_space == JCS_CMYK ||
                          st->cinfo.jpeg_color_space == JCS_YCCK);
    const ns_bool gray = (st->cinfo.jpeg_color_space == JCS_GRAYSCALE && desired_channels == 0);
    st->cinfo.out_color_space = cmyk ? JCS_CMYK : (gray ? JCS_GRAYSCALE : JCS_RGB);

    jpeg_start_decompress(&st->cinfo);

    const JDIMENSION w = st->cinfo.output_width;
    const JDIMENSION h = st->cinfo.output_height;
    const int src_comp = st->cinfo.output_components;
    if (w == 0 || h == 0 || w > (JDIMENSION)INT32_MAX || h > (JDIMENSION)INT32_MAX ||
        (u64)w * (u64)h * 4u > (u64)INT32_MAX) {
        return false;
    }

    const i32 out_ch = (desired_channels == 4) ? 4 : (gray ? 1 : 3);
    if ((cmyk && src_comp != 4) || (gray && src_comp != 1) || (!cmyk && !gray && src_comp != 3)) {
        return false;
    }

    st->pixels = (u8 *)malloc((size_t)w * (size_t)h * (size_t)out_ch);
    if (!st->pixels) return false;

    const ns_bool direct_row = (!cmyk && out_ch == src_comp);
    if (!direct_row) {
        st->scratch_row = (u8 *)malloc((size_t)w * (size_t)src_comp);
        if (!st->scratch_row) return false;
    }

    while (st->cinfo.output_scanline < h) {
        const JDIMENSION y = st->cinfo.output_scanline;
        u8 *dst = st->pixels + (size_t)y * (size_t)w * (size_t)out_ch;
        JSAMPROW row_ptr = direct_row ? dst : st->scratch_row;
        if (jpeg_read_scanlines(&st->cinfo, &row_ptr, 1) != 1) return false;
        if (cmyk) {
            for (JDIMENSION x = 0; x < w; x++) {
                const u32 c = st->scratch_row[x * 4 + 0];
                const u32 m = st->scratch_row[x * 4 + 1];
                const u32 yk = st->scratch_row[x * 4 + 2];
                const u32 k = st->scratch_row[x * 4 + 3];
                dst[x * out_ch + 0] = (u8)((c * k + 127u) / 255u);
                dst[x * out_ch + 1] = (u8)((m * k + 127u) / 255u);
                dst[x * out_ch + 2] = (u8)((yk * k + 127u) / 255u);
                if (out_ch == 4) dst[x * out_ch + 3] = 255;
            }
        } else if (!direct_row) {
            for (JDIMENSION x = 0; x < w; x++) {
                dst[x * 4 + 0] = st->scratch_row[x * 3 + 0];
                dst[x * 4 + 1] = st->scratch_row[x * 3 + 1];
                dst[x * 4 + 2] = st->scratch_row[x * 3 + 2];
                dst[x * 4 + 3] = 255;
            }
        }
    }

    jpeg_finish_decompress(&st->cinfo);
    st->width = (i32)w;
    st->height = (i32)h;
    st->channels = out_ch;
    return true;
}

static u8 *io_jpeg_decode_common(FILE *fp, const u8 *bytes, size_t size,
                                 i32 *width, i32 *height, i32 *channels,
                                 i32 desired_channels) {
    if (desired_channels != 0 && desired_channels != 4) return NULL;
    if (!fp && size > (size_t)ULONG_MAX) return NULL;
    io_jpeg_read_state st = {0};
    st.cinfo.err = jpeg_std_error(&st.jerr.pub);
    st.jerr.pub.error_exit = io_jpeg_error_exit;
    st.jerr.pub.output_message = io_jpeg_output_message;
    const ns_bool ok = io_jpeg_decode_run(&st, fp, bytes, size, desired_channels);
    free(st.scratch_row);
    jpeg_destroy_decompress(&st.cinfo);
    if (!ok) {
        free(st.pixels);
        return NULL;
    }
    if (width) *width = st.width;
    if (height) *height = st.height;
    if (channels) *channels = st.channels;
    return st.pixels;
}

u8 *io_image_decode_memory(const u8 *bytes, size_t size, i32 *width, i32 *height,
                           i32 *channels, i32 desired_channels) {
    if (io_is_png(bytes, size)) {
        return io_png_decode_common(NULL, bytes, size, width, height, channels, desired_channels);
    }
    if (io_is_jpeg(bytes, size)) {
        return io_jpeg_decode_common(NULL, bytes, size, width, height, channels, desired_channels);
    }
    if (io_is_webp(bytes, size)) {
        u8 *pixels = NULL;
        io_webp_read(bytes, size, width, height, channels, desired_channels, &pixels);
        return pixels;
    }
    return NULL;
}

u8 *io_image_decode_file(const char *path, i32 *width, i32 *height,
                         i32 *channels, i32 desired_channels) {
    if (!path || !path[0]) return NULL;
    FILE *fp = fopen(path, "rb");
    if (!fp) return NULL;

    u8 hdr[12];
    const size_t n = fread(hdr, 1, sizeof(hdr), fp);
    if (fseek(fp, 0, SEEK_SET) != 0) {
        fclose(fp);
        return NULL;
    }

    u8 *pixels = NULL;
    if (io_is_png(hdr, n)) {
        pixels = io_png_decode_common(fp, NULL, 0, width, height, channels, desired_channels);
    } else if (io_is_jpeg(hdr, n)) {
        pixels = io_jpeg_decode_common(fp, NULL, 0, width, height, channels, desired_channels);
    } else if (io_is_webp(hdr, n)) {
        struct stat st;
        if (fstat(fileno(fp), &st) == 0 && st.st_size >= 12 && st.st_size <= INT_MAX) {
            size_t size = (size_t)st.st_size;
            void *bytes = mmap(NULL, size, PROT_READ, MAP_PRIVATE, fileno(fp), 0);
            if (bytes != MAP_FAILED) {
                io_webp_read(bytes, size, width, height, channels, desired_channels, &pixels);
                munmap(bytes, size);
            }
        }
    }
    fclose(fp);
    return pixels;
}

static ns_bool io_png_write_run(io_png_write_state *st, FILE *fp, i32 width,
                                i32 height, i32 channels, const u8 *data) {
    if (setjmp(png_jmpbuf(st->png))) return false;
    png_init_io(st->png, fp);

    const int color_type = (channels == 1) ? PNG_COLOR_TYPE_GRAY
                         : (channels == 2) ? PNG_COLOR_TYPE_GRAY_ALPHA
                         : (channels == 3) ? PNG_COLOR_TYPE_RGB
                                           : PNG_COLOR_TYPE_RGB_ALPHA;
    png_set_IHDR(st->png, st->info, (png_uint_32)width, (png_uint_32)height,
                 8, color_type, PNG_INTERLACE_NONE,
                 PNG_COMPRESSION_TYPE_DEFAULT, PNG_FILTER_TYPE_DEFAULT);
    png_write_info(st->png, st->info);

    st->rows = (png_bytep *)malloc((size_t)height * sizeof(png_bytep));
    if (!st->rows) return false;
    const size_t stride = (size_t)width * (size_t)channels;
    for (i32 y = 0; y < height; y++) {
        st->rows[y] = (png_bytep)(uintptr_t)(data + (size_t)y * stride);
    }
    png_write_image(st->png, st->rows);
    png_write_end(st->png, NULL);
    return true;
}

ns_bool io_image_encode_png_file(const char *path, i32 width, i32 height,
                                 i32 channels, const u8 *data) {
    if (!path || !path[0] || !data || width <= 0 || height <= 0 ||
        channels < 1 || channels > 4) {
        return false;
    }
    if ((u64)width * (u64)height * (u64)channels > (u64)INT32_MAX) return false;

    FILE *fp = fopen(path, "wb");
    if (!fp) return false;

    io_png_write_state st = {0};
    st.png = png_create_write_struct(PNG_LIBPNG_VER_STRING, NULL, io_png_error_fn, io_png_warn_fn);
    if (!st.png) {
        fclose(fp);
        remove(path);
        return false;
    }
    st.info = png_create_info_struct(st.png);
    if (!st.info) {
        png_destroy_write_struct(&st.png, NULL);
        fclose(fp);
        remove(path);
        return false;
    }

    ns_bool ok = io_png_write_run(&st, fp, width, height, channels, data);
    free(st.rows);
    png_destroy_write_struct(&st.png, &st.info);
    if (fclose(fp) != 0) ok = false;
    if (!ok) remove(path);
    return ok;
}
