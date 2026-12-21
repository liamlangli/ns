#include "compress.h"

#include <zlib.h>

#include <stddef.h>
#include <stdlib.h>
#include <string.h>

// zlib window-bit selectors. A negative value asks for a raw deflate stream
// with no wrapper, 15 is the zlib wrapper, and 15 + 16 is the gzip wrapper.
enum {
    COMPRESS_WINDOW_RAW = -15,
    COMPRESS_WINDOW_ZLIB = 15,
    COMPRESS_WINDOW_GZIP = 15 + 16,
    COMPRESS_MEMORY_LEVEL = 8,
    // 10-byte gzip header plus the 8-byte CRC32/ISIZE trailer.
    COMPRESS_GZIP_FRAME_MIN = 18
};

static int32_t compress_zlib_status(int status) {
    switch (status) {
        case Z_BUF_ERROR: return NS_COMPRESS_ERROR_BUFFER;
        case Z_MEM_ERROR: return NS_COMPRESS_ERROR_MEMORY;
        case Z_DATA_ERROR: return NS_COMPRESS_ERROR_DATA;
        case Z_STREAM_ERROR: return NS_COMPRESS_ERROR_ARGUMENT;
        case Z_VERSION_ERROR: return NS_COMPRESS_ERROR_UNSUPPORTED;
        default: return NS_COMPRESS_ERROR_INTERNAL;
    }
}

static int32_t compress_bound_bits(int32_t size, int window_bits) {
    if (size < 0) return NS_COMPRESS_ERROR_ARGUMENT;

    z_stream stream;
    memset(&stream, 0, sizeof(stream));
    int status = deflateInit2(&stream, Z_DEFAULT_COMPRESSION, Z_DEFLATED, window_bits,
                              COMPRESS_MEMORY_LEVEL, Z_DEFAULT_STRATEGY);
    if (status != Z_OK) return compress_zlib_status(status);

    uLong bound = deflateBound(&stream, (uLong)size);
    deflateEnd(&stream);
    if (bound > (uLong)INT32_MAX) return NS_COMPRESS_ERROR_BUFFER;
    return (int32_t)bound;
}

static int32_t compress_deflate_bits(const uint8_t *src, int32_t size, uint8_t *dst, int32_t capacity,
                                     int32_t level, int window_bits) {
    if (src == NULL || dst == NULL || size < 0 || capacity < 0) return NS_COMPRESS_ERROR_ARGUMENT;
    if (level < Z_DEFAULT_COMPRESSION || level > Z_BEST_COMPRESSION) return NS_COMPRESS_ERROR_ARGUMENT;

    z_stream stream;
    memset(&stream, 0, sizeof(stream));
    int status = deflateInit2(&stream, level, Z_DEFLATED, window_bits,
                              COMPRESS_MEMORY_LEVEL, Z_DEFAULT_STRATEGY);
    if (status != Z_OK) return compress_zlib_status(status);

    stream.next_in = (Bytef *)src;
    stream.avail_in = (uInt)size;
    stream.next_out = (Bytef *)dst;
    stream.avail_out = (uInt)capacity;

    status = deflate(&stream, Z_FINISH);
    if (status != Z_STREAM_END) {
        // Z_OK or Z_BUF_ERROR after Z_FINISH means the whole stream did not
        // fit; deflate never needs more input once Z_FINISH is requested.
        int32_t result = (status == Z_OK || status == Z_BUF_ERROR)
            ? NS_COMPRESS_ERROR_BUFFER
            : compress_zlib_status(status);
        deflateEnd(&stream);
        return result;
    }

    int32_t written = (int32_t)stream.total_out;
    deflateEnd(&stream);
    return written;
}

static int32_t compress_inflate_bits(const uint8_t *src, int32_t size, uint8_t *dst, int32_t capacity,
                                     int window_bits) {
    if (src == NULL || dst == NULL || size < 0 || capacity < 0) return NS_COMPRESS_ERROR_ARGUMENT;

    z_stream stream;
    memset(&stream, 0, sizeof(stream));
    int status = inflateInit2(&stream, window_bits);
    if (status != Z_OK) return compress_zlib_status(status);

    stream.next_in = (Bytef *)src;
    stream.avail_in = (uInt)size;
    stream.next_out = (Bytef *)dst;
    stream.avail_out = (uInt)capacity;

    status = inflate(&stream, Z_FINISH);
    if (status != Z_STREAM_END) {
        int32_t result;
        if (status == Z_MEM_ERROR) {
            result = NS_COMPRESS_ERROR_MEMORY;
        } else if (stream.avail_out == 0) {
            // The decoder stopped because it ran out of room, not because the
            // input ended.
            result = NS_COMPRESS_ERROR_BUFFER;
        } else {
            result = NS_COMPRESS_ERROR_DATA;
        }
        inflateEnd(&stream);
        return result;
    }

    int32_t written = (int32_t)stream.total_out;
    inflateEnd(&stream);
    return written;
}

int32_t compress_deflate_bound(int32_t size) {
    return compress_bound_bits(size, COMPRESS_WINDOW_RAW);
}

int32_t compress_zlib_bound(int32_t size) {
    return compress_bound_bits(size, COMPRESS_WINDOW_ZLIB);
}

int32_t compress_gzip_bound(int32_t size) {
    return compress_bound_bits(size, COMPRESS_WINDOW_GZIP);
}

int32_t compress_deflate(const uint8_t *src, int32_t size, uint8_t *dst, int32_t capacity, int32_t level) {
    return compress_deflate_bits(src, size, dst, capacity, level, COMPRESS_WINDOW_RAW);
}

int32_t compress_zlib_deflate(const uint8_t *src, int32_t size, uint8_t *dst, int32_t capacity, int32_t level) {
    return compress_deflate_bits(src, size, dst, capacity, level, COMPRESS_WINDOW_ZLIB);
}

int32_t compress_gzip_deflate(const uint8_t *src, int32_t size, uint8_t *dst, int32_t capacity, int32_t level) {
    return compress_deflate_bits(src, size, dst, capacity, level, COMPRESS_WINDOW_GZIP);
}

int32_t compress_inflate(const uint8_t *src, int32_t size, uint8_t *dst, int32_t capacity) {
    return compress_inflate_bits(src, size, dst, capacity, COMPRESS_WINDOW_RAW);
}

int32_t compress_zlib_inflate(const uint8_t *src, int32_t size, uint8_t *dst, int32_t capacity) {
    return compress_inflate_bits(src, size, dst, capacity, COMPRESS_WINDOW_ZLIB);
}

int32_t compress_gzip_inflate(const uint8_t *src, int32_t size, uint8_t *dst, int32_t capacity) {
    return compress_inflate_bits(src, size, dst, capacity, COMPRESS_WINDOW_GZIP);
}

int32_t compress_gzip_decoded_size(const uint8_t *src, int32_t size) {
    if (src == NULL || size < 0) return NS_COMPRESS_ERROR_ARGUMENT;
    if (size < COMPRESS_GZIP_FRAME_MIN || src[0] != 0x1f || src[1] != 0x8b) return NS_COMPRESS_ERROR_DATA;

    uint32_t decoded = (uint32_t)src[size - 4] |
                       ((uint32_t)src[size - 3] << 8) |
                       ((uint32_t)src[size - 2] << 16) |
                       ((uint32_t)src[size - 1] << 24);
    if (decoded > (uint32_t)INT32_MAX) return NS_COMPRESS_ERROR_BUFFER;
    return (int32_t)decoded;
}

uint32_t compress_crc32(uint32_t crc, const uint8_t *data, int32_t size) {
    if (data == NULL || size <= 0) return crc;
    return (uint32_t)crc32((uLong)crc, (const Bytef *)data, (uInt)size);
}

uint32_t compress_adler32(uint32_t adler, const uint8_t *data, int32_t size) {
    if (data == NULL || size <= 0) return adler;
    return (uint32_t)adler32((uLong)adler, (const Bytef *)data, (uInt)size);
}

const char *compress_status_str(int32_t status) {
    switch (status) {
        case NS_COMPRESS_ERROR_ARGUMENT: return "invalid argument";
        case NS_COMPRESS_ERROR_BUFFER: return "destination buffer too small";
        case NS_COMPRESS_ERROR_DATA: return "corrupt or truncated input";
        case NS_COMPRESS_ERROR_MEMORY: return "out of memory";
        case NS_COMPRESS_ERROR_UNSUPPORTED: return "unsupported stream";
        case NS_COMPRESS_ERROR_INTERNAL: return "internal codec failure";
        default: return status < 0 ? "unknown status" : "ok";
    }
}

const char *compress_zlib_version(void) {
    return zlibVersion();
}

// ---- Lossless glyph-tiled MSDF range codec (MSDF-RC) ----------------------

enum {
    MSDF_RC_MODE_CTXS = 125,
    MSDF_RC_MODE_PROBS = MSDF_RC_MODE_CTXS * 4,
    MSDF_RC_RES_SLOTS = 3,
    MSDF_RC_RES_CTXS = 16,
    MSDF_RC_RES_STRIDE = 40,
    MSDF_RC_RES_PROBS = MSDF_RC_RES_SLOTS * MSDF_RC_RES_CTXS * MSDF_RC_RES_STRIDE,
    MSDF_RC_VALID_FLAGS = NS_COMPRESS_MSDF_ALPHA | NS_COMPRESS_MSDF_BG_ALPHA_255
};

typedef struct msdf_rc_enc {
    uint64_t low;
    uint32_t range;
    uint8_t cache;
    uint32_t cache_size;
    uint8_t *out;
    int32_t len;
    int32_t cap;
    int32_t overflow;
} msdf_rc_enc;

typedef struct msdf_rc_dec {
    uint32_t range;
    uint32_t code;
    const uint8_t *in;
    int32_t pos;
    int32_t size;
} msdf_rc_dec;

static void msdf_rc_shift(msdf_rc_enc *e) {
    if ((uint32_t)e->low < 0xFF000000u || (e->low >> 32) != 0) {
        uint8_t temp = e->cache;
        uint8_t carry = (uint8_t)(e->low >> 32);
        do {
            if (e->len < e->cap) {
                e->out[e->len++] = (uint8_t)(temp + carry);
            } else {
                e->overflow = 1;
                return;
            }
            temp = 0xFFu;
        } while (--e->cache_size != 0);
        e->cache = (uint8_t)(e->low >> 24);
    }
    e->cache_size++;
    e->low = (uint64_t)(uint32_t)(e->low << 8);
}

static void msdf_rc_enc_bit(msdf_rc_enc *e, uint16_t *prob, int bit) {
    uint32_t p = *prob;
    uint32_t bound = (e->range >> 11) * p;
    if (bit == 0) {
        e->range = bound;
        *prob = (uint16_t)(p + ((2048u - p) >> 5));
    } else {
        e->low += bound;
        e->range -= bound;
        *prob = (uint16_t)(p - (p >> 5));
    }
    if (e->range < 0x01000000u) {
        e->range <<= 8;
        msdf_rc_shift(e);
    }
}

static void msdf_rc_dec_init(msdf_rc_dec *d, const uint8_t *in, int32_t size) {
    d->range = 0xFFFFFFFFu;
    d->code = 0;
    d->in = in;
    d->pos = 0;
    d->size = size;
    for (int i = 0; i < 5; i++) {
        uint8_t b = d->pos < d->size ? d->in[d->pos++] : 0;
        d->code = (d->code << 8) | b;
    }
}

static int msdf_rc_dec_bit(msdf_rc_dec *d, uint16_t *prob) {
    uint32_t p = *prob;
    uint32_t bound = (d->range >> 11) * p;
    int bit;
    if (d->code < bound) {
        d->range = bound;
        *prob = (uint16_t)(p + ((2048u - p) >> 5));
        bit = 0;
    } else {
        d->range -= bound;
        d->code -= bound;
        *prob = (uint16_t)(p - (p >> 5));
        bit = 1;
    }
    if (d->range < 0x01000000u) {
        d->range <<= 8;
        uint8_t b = d->pos < d->size ? d->in[d->pos++] : 0;
        d->code = (d->code << 8) | b;
    }
    return bit;
}

static int msdf_rc_cgrad(int a, int b, int c) {
    int v = a + b - c;
    return v < 0 ? 0 : (v > 255 ? 255 : v);
}

static int msdf_rc_abs(int x) {
    return x < 0 ? -x : x;
}

static int msdf_rc_err_abs(uint8_t e) {
    return e >= 128u ? 256 - (int)e : (int)e;
}

static int msdf_rc_res_ctx(int a, int b, int c, int d, int pred, int pe) {
    int g = msdf_rc_abs(a - c) + msdf_rc_abs(b - c) + msdf_rc_abs(b - d) + pe * 2;
    int bk = g == 0 ? 0 : g <= 4 ? 1 : g <= 12 ? 2 : g <= 28 ? 3 :
             g <= 64 ? 4 : g <= 140 ? 5 : g <= 280 ? 6 : 7;
    return bk * 2 + ((pred == 0 || pred == 255) ? 1 : 0);
}

static void msdf_rc_enc_mode(msdf_rc_enc *rc, uint16_t *mp, int ctx, int m) {
    uint16_t *p = mp + ctx * 4;
    if (m == 0) {
        msdf_rc_enc_bit(rc, p + 0, 0);
        return;
    }
    msdf_rc_enc_bit(rc, p + 0, 1);
    if (m == 1) {
        msdf_rc_enc_bit(rc, p + 1, 0);
        return;
    }
    msdf_rc_enc_bit(rc, p + 1, 1);
    if (m == 2) {
        msdf_rc_enc_bit(rc, p + 2, 0);
        return;
    }
    msdf_rc_enc_bit(rc, p + 2, 1);
    msdf_rc_enc_bit(rc, p + 3, m == 3 ? 0 : 1);
}

static int msdf_rc_dec_mode(msdf_rc_dec *rc, uint16_t *mp, int ctx) {
    uint16_t *p = mp + ctx * 4;
    if (!msdf_rc_dec_bit(rc, p + 0)) return 0;
    if (!msdf_rc_dec_bit(rc, p + 1)) return 1;
    if (!msdf_rc_dec_bit(rc, p + 2)) return 2;
    return msdf_rc_dec_bit(rc, p + 3) ? 4 : 3;
}

static void msdf_rc_enc_res(msdf_rc_enc *rc, uint16_t *rp, int slot, int ctx, uint8_t err) {
    int s = err >= 128u ? (int)err - 256 : (int)err;
    uint16_t *p = rp + (slot * MSDF_RC_RES_CTXS + ctx) * MSDF_RC_RES_STRIDE;
    if (s == 0) {
        msdf_rc_enc_bit(rc, p + 0, 0);
        return;
    }
    msdf_rc_enc_bit(rc, p + 0, 1);
    int sign = s < 0 ? 1 : 0;
    msdf_rc_enc_bit(rc, p + 1, sign);
    int mag = (sign ? -s : s) - 1;
    if (mag < 4) {
        for (int k = 0; k < mag; k++) msdf_rc_enc_bit(rc, p + 2 + k, 1);
        msdf_rc_enc_bit(rc, p + 2 + mag, 0);
        return;
    }
    for (int k = 0; k < 4; k++) msdf_rc_enc_bit(rc, p + 2 + k, 1);
    int k = 2;
    while (k < 6 && mag >= (1 << (k + 1))) k++;
    for (int j = 0; j < k - 2; j++) msdf_rc_enc_bit(rc, p + 6 + j, 1);
    if (k < 6) msdf_rc_enc_bit(rc, p + 6 + (k - 2), 0);
    for (int b = k - 1; b >= 0; b--) {
        msdf_rc_enc_bit(rc, p + 12 + k * 4 + (b < 4 ? b : 3), (mag >> b) & 1);
    }
}

static uint8_t msdf_rc_dec_res(msdf_rc_dec *rc, uint16_t *rp, int slot, int ctx) {
    uint16_t *p = rp + (slot * MSDF_RC_RES_CTXS + ctx) * MSDF_RC_RES_STRIDE;
    if (!msdf_rc_dec_bit(rc, p + 0)) return 0;
    int sign = msdf_rc_dec_bit(rc, p + 1);
    int mag = 0;
    while (mag < 4 && msdf_rc_dec_bit(rc, p + 2 + mag)) mag++;
    if (mag == 4) {
        int k = 2;
        while (k < 6 && msdf_rc_dec_bit(rc, p + 6 + (k - 2))) k++;
        mag = 1 << k;
        for (int b = k - 1; b >= 0; b--) {
            if (msdf_rc_dec_bit(rc, p + 12 + k * 4 + (b < 4 ? b : 3))) mag |= (1 << b);
        }
    }
    int s = sign ? -(mag + 1) : (mag + 1);
    return (uint8_t)(s & 255);
}

static int32_t msdf_rc_check_dims(int32_t atlas_w, int32_t atlas_h, int64_t *out_bytes) {
    if (atlas_w <= 0 || atlas_h <= 0) return NS_COMPRESS_ERROR_ARGUMENT;
    int64_t bytes = (int64_t)atlas_w * (int64_t)atlas_h * 4;
    if (bytes <= 0 || bytes > INT32_MAX) return NS_COMPRESS_ERROR_BUFFER;
    *out_bytes = bytes;
    return 0;
}

static int32_t msdf_rc_check_rects(int32_t atlas_w, int32_t atlas_h,
                                   const int32_t *rects, int32_t rect_count) {
    if (rect_count < 0) return NS_COMPRESS_ERROR_ARGUMENT;
    if (rect_count > 0 && rects == NULL) return NS_COMPRESS_ERROR_ARGUMENT;
    for (int32_t i = 0; i < rect_count; i++) {
        int32_t gx = rects[i * 4 + 0];
        int32_t gy = rects[i * 4 + 1];
        int32_t gw = rects[i * 4 + 2];
        int32_t gh = rects[i * 4 + 3];
        if (gx < 0 || gy < 0 || gw <= 0 || gh <= 0) return NS_COMPRESS_ERROR_ARGUMENT;
        if ((int64_t)gx + gw > atlas_w || (int64_t)gy + gh > atlas_h) return NS_COMPRESS_ERROR_ARGUMENT;
    }
    return 0;
}

int32_t compress_msdf_bound(int32_t atlas_w, int32_t atlas_h) {
    int64_t bytes = 0;
    int32_t err = msdf_rc_check_dims(atlas_w, atlas_h, &bytes);
    if (err != 0) return err;
    int64_t bound = bytes + (bytes >> 2) + 1024;
    if (bound > INT32_MAX) return NS_COMPRESS_ERROR_BUFFER;
    return (int32_t)bound;
}

static void msdf_rc_init_probs(uint16_t *mode_probs, uint16_t *res_probs) {
    for (int i = 0; i < MSDF_RC_MODE_PROBS; i++) mode_probs[i] = 1024u;
    for (int i = 0; i < MSDF_RC_RES_PROBS; i++) res_probs[i] = 1024u;
}

static void msdf_rc_encode_rect(msdf_rc_enc *rc, uint16_t *mode_probs, uint16_t *res_probs,
                                const uint8_t *rgba, int32_t aw,
                                int32_t gx, int32_t gy, int32_t gw, int32_t gh,
                                int has_alpha, uint8_t *prev_m, uint8_t *cur_m) {
    memset(prev_m, 0, (size_t)gw);
    for (int32_t y = 0; y < gh && !rc->overflow; y++) {
        int pe0 = 0, pe1 = 0, pea = 0;
        const uint8_t *row = rgba + ((size_t)(gy + y) * (size_t)aw + (size_t)gx) * 4;
        const uint8_t *up = y > 0 ? row - (size_t)aw * 4 : NULL;
        for (int32_t x = 0; x < gw && !rc->overflow; x++) {
            int rv = row[x * 4 + 0], gv = row[x * 4 + 1], bv = row[x * 4 + 2];
            int m = (rv == gv && gv == bv) ? 0 : (rv == gv) ? 1 : (gv == bv) ? 2 : (rv == bv) ? 3 : 4;
            int ma = x > 0 ? cur_m[x - 1] : 0;
            int mb = prev_m[x];
            int mc = (x > 0 && y > 0) ? prev_m[x - 1] : 0;
            cur_m[x] = (uint8_t)m;
            msdf_rc_enc_mode(rc, mode_probs, ma * 25 + mb * 5 + mc, m);

            int xl = (x - 1) * 4, xr = (x + 1 < gw ? x + 1 : x) * 4;
            int ra = x > 0 ? row[xl + 0] : 0, rb = up ? up[x * 4 + 0] : 0;
            int rcv = (up && x > 0) ? up[xl + 0] : 0, rd = up ? up[xr + 0] : 0;
            int ga = x > 0 ? row[xl + 1] : 0, gb = up ? up[x * 4 + 1] : 0;
            int gcv = (up && x > 0) ? up[xl + 1] : 0, gd = up ? up[xr + 1] : 0;
            int ba = x > 0 ? row[xl + 2] : 0, bb = up ? up[x * 4 + 2] : 0;
            int bcv = (up && x > 0) ? up[xl + 2] : 0, bd = up ? up[xr + 2] : 0;
            int pr = msdf_rc_cgrad(ra, rb, rcv);
            int pg = msdf_rc_cgrad(ga, gb, gcv);
            int pb = msdf_rc_cgrad(ba, bb, bcv);
            uint8_t er = (uint8_t)(rv - pr), eg = (uint8_t)(gv - pg), eb = (uint8_t)(bv - pb);
            if (m == 0) {
                msdf_rc_enc_res(rc, res_probs, 0, msdf_rc_res_ctx(ra, rb, rcv, rd, pr, pe0), er);
                pe0 = msdf_rc_err_abs(er);
                pe1 = 0;
            } else if (m == 1) {
                msdf_rc_enc_res(rc, res_probs, 0, msdf_rc_res_ctx(ra, rb, rcv, rd, pr, pe0), er);
                msdf_rc_enc_res(rc, res_probs, 1, msdf_rc_res_ctx(ba, bb, bcv, bd, pb, pe1), eb);
                pe0 = msdf_rc_err_abs(er);
                pe1 = msdf_rc_err_abs(eb);
            } else if (m == 2) {
                msdf_rc_enc_res(rc, res_probs, 0, msdf_rc_res_ctx(ga, gb, gcv, gd, pg, pe0), eg);
                msdf_rc_enc_res(rc, res_probs, 1, msdf_rc_res_ctx(ra, rb, rcv, rd, pr, pe1), er);
                pe0 = msdf_rc_err_abs(eg);
                pe1 = msdf_rc_err_abs(er);
            } else if (m == 3) {
                msdf_rc_enc_res(rc, res_probs, 0, msdf_rc_res_ctx(ra, rb, rcv, rd, pr, pe0), er);
                msdf_rc_enc_res(rc, res_probs, 1, msdf_rc_res_ctx(ga, gb, gcv, gd, pg, pe1), eg);
                pe0 = msdf_rc_err_abs(er);
                pe1 = msdf_rc_err_abs(eg);
            } else {
                msdf_rc_enc_res(rc, res_probs, 0, msdf_rc_res_ctx(ra, rb, rcv, rd, pr, pe0), er);
                msdf_rc_enc_res(rc, res_probs, 1, msdf_rc_res_ctx(ga, gb, gcv, gd, pg, pe1), eg);
                msdf_rc_enc_res(rc, res_probs, 1, msdf_rc_res_ctx(ba, bb, bcv, bd, pb, pe1), eb);
                pe0 = msdf_rc_err_abs(er);
                pe1 = msdf_rc_err_abs(eg);
            }
            if (has_alpha) {
                int av = row[x * 4 + 3];
                int aa = x > 0 ? row[xl + 3] : 0, ab = up ? up[x * 4 + 3] : 0;
                int acv = (up && x > 0) ? up[xl + 3] : 0, ad = up ? up[xr + 3] : 0;
                int pa = msdf_rc_cgrad(aa, ab, acv);
                uint8_t ea = (uint8_t)(av - pa);
                msdf_rc_enc_res(rc, res_probs, 2, msdf_rc_res_ctx(aa, ab, acv, ad, pa, pea), ea);
                pea = msdf_rc_err_abs(ea);
            }
        }
        uint8_t *tmp = prev_m;
        prev_m = cur_m;
        cur_m = tmp;
    }
}

static void msdf_rc_decode_rect(msdf_rc_dec *dc, uint16_t *mode_probs, uint16_t *res_probs,
                                uint8_t *rgba, int32_t aw,
                                int32_t gx, int32_t gy, int32_t gw, int32_t gh,
                                int has_alpha, uint8_t *prev_m, uint8_t *cur_m) {
    memset(prev_m, 0, (size_t)gw);
    for (int32_t y = 0; y < gh; y++) {
        int pe0 = 0, pe1 = 0, pea = 0;
        uint8_t *row = rgba + ((size_t)(gy + y) * (size_t)aw + (size_t)gx) * 4;
        const uint8_t *up = y > 0 ? row - (size_t)aw * 4 : NULL;
        for (int32_t x = 0; x < gw; x++) {
            int ma = x > 0 ? cur_m[x - 1] : 0;
            int mb = prev_m[x];
            int mc = (x > 0 && y > 0) ? prev_m[x - 1] : 0;
            int m = msdf_rc_dec_mode(dc, mode_probs, ma * 25 + mb * 5 + mc);
            cur_m[x] = (uint8_t)m;

            int xl = (x - 1) * 4, xr = (x + 1 < gw ? x + 1 : x) * 4;
            int ra = x > 0 ? row[xl + 0] : 0, rb = up ? up[x * 4 + 0] : 0;
            int rcv = (up && x > 0) ? up[xl + 0] : 0, rd = up ? up[xr + 0] : 0;
            int ga = x > 0 ? row[xl + 1] : 0, gb = up ? up[x * 4 + 1] : 0;
            int gcv = (up && x > 0) ? up[xl + 1] : 0, gd = up ? up[xr + 1] : 0;
            int ba = x > 0 ? row[xl + 2] : 0, bb = up ? up[x * 4 + 2] : 0;
            int bcv = (up && x > 0) ? up[xl + 2] : 0, bd = up ? up[xr + 2] : 0;
            int pr = msdf_rc_cgrad(ra, rb, rcv);
            int pg = msdf_rc_cgrad(ga, gb, gcv);
            int pb = msdf_rc_cgrad(ba, bb, bcv);
            uint8_t rv, gv, bv;
            if (m == 0) {
                uint8_t er = msdf_rc_dec_res(dc, res_probs, 0, msdf_rc_res_ctx(ra, rb, rcv, rd, pr, pe0));
                rv = gv = bv = (uint8_t)(pr + er);
                pe0 = msdf_rc_err_abs(er);
                pe1 = 0;
            } else if (m == 1) {
                uint8_t er = msdf_rc_dec_res(dc, res_probs, 0, msdf_rc_res_ctx(ra, rb, rcv, rd, pr, pe0));
                uint8_t eb = msdf_rc_dec_res(dc, res_probs, 1, msdf_rc_res_ctx(ba, bb, bcv, bd, pb, pe1));
                rv = gv = (uint8_t)(pr + er);
                bv = (uint8_t)(pb + eb);
                pe0 = msdf_rc_err_abs(er);
                pe1 = msdf_rc_err_abs(eb);
            } else if (m == 2) {
                uint8_t eg = msdf_rc_dec_res(dc, res_probs, 0, msdf_rc_res_ctx(ga, gb, gcv, gd, pg, pe0));
                uint8_t er = msdf_rc_dec_res(dc, res_probs, 1, msdf_rc_res_ctx(ra, rb, rcv, rd, pr, pe1));
                gv = bv = (uint8_t)(pg + eg);
                rv = (uint8_t)(pr + er);
                pe0 = msdf_rc_err_abs(eg);
                pe1 = msdf_rc_err_abs(er);
            } else if (m == 3) {
                uint8_t er = msdf_rc_dec_res(dc, res_probs, 0, msdf_rc_res_ctx(ra, rb, rcv, rd, pr, pe0));
                uint8_t eg = msdf_rc_dec_res(dc, res_probs, 1, msdf_rc_res_ctx(ga, gb, gcv, gd, pg, pe1));
                rv = bv = (uint8_t)(pr + er);
                gv = (uint8_t)(pg + eg);
                pe0 = msdf_rc_err_abs(er);
                pe1 = msdf_rc_err_abs(eg);
            } else {
                uint8_t er = msdf_rc_dec_res(dc, res_probs, 0, msdf_rc_res_ctx(ra, rb, rcv, rd, pr, pe0));
                uint8_t eg = msdf_rc_dec_res(dc, res_probs, 1, msdf_rc_res_ctx(ga, gb, gcv, gd, pg, pe1));
                uint8_t eb = msdf_rc_dec_res(dc, res_probs, 1, msdf_rc_res_ctx(ba, bb, bcv, bd, pb, pe1));
                rv = (uint8_t)(pr + er);
                gv = (uint8_t)(pg + eg);
                bv = (uint8_t)(pb + eb);
                pe0 = msdf_rc_err_abs(er);
                pe1 = msdf_rc_err_abs(eg);
            }
            row[x * 4 + 0] = rv;
            row[x * 4 + 1] = gv;
            row[x * 4 + 2] = bv;
            if (has_alpha) {
                int aa = x > 0 ? row[xl + 3] : 0, ab = up ? up[x * 4 + 3] : 0;
                int acv = (up && x > 0) ? up[xl + 3] : 0, ad = up ? up[xr + 3] : 0;
                int pa = msdf_rc_cgrad(aa, ab, acv);
                uint8_t ea = msdf_rc_dec_res(dc, res_probs, 2, msdf_rc_res_ctx(aa, ab, acv, ad, pa, pea));
                row[x * 4 + 3] = (uint8_t)(pa + ea);
                pea = msdf_rc_err_abs(ea);
            } else {
                row[x * 4 + 3] = 255u;
            }
        }
        uint8_t *tmp = prev_m;
        prev_m = cur_m;
        cur_m = tmp;
    }
}

int32_t compress_msdf_encode(const uint8_t *rgba, int32_t atlas_w, int32_t atlas_h,
                             const int32_t *rects, int32_t rect_count, int32_t flags,
                             uint8_t *dst, int32_t capacity) {
    if (!rgba || !dst || capacity < 6) return NS_COMPRESS_ERROR_ARGUMENT;
    if ((flags & ~MSDF_RC_VALID_FLAGS) != 0) return NS_COMPRESS_ERROR_ARGUMENT;
    int64_t bytes = 0;
    int32_t err = msdf_rc_check_dims(atlas_w, atlas_h, &bytes);
    if (err != 0) return err;
    err = msdf_rc_check_rects(atlas_w, atlas_h, rects, rect_count);
    if (err != 0) return err;

    uint16_t mode_probs[MSDF_RC_MODE_PROBS];
    uint16_t res_probs[MSDF_RC_RES_PROBS];
    msdf_rc_init_probs(mode_probs, res_probs);

    uint8_t *prev_m = (uint8_t *)calloc((size_t)atlas_w, 1);
    uint8_t *cur_m = (uint8_t *)calloc((size_t)atlas_w, 1);
    if (!prev_m || !cur_m) {
        free(prev_m);
        free(cur_m);
        return NS_COMPRESS_ERROR_MEMORY;
    }

    dst[0] = (uint8_t)flags;
    msdf_rc_enc rc;
    memset(&rc, 0, sizeof(rc));
    rc.range = 0xFFFFFFFFu;
    rc.cache_size = 1u;
    rc.out = dst + 1;
    rc.cap = capacity - 1;

    const int has_alpha = (flags & NS_COMPRESS_MSDF_ALPHA) != 0;
    if (rect_count == 0) {
        msdf_rc_encode_rect(&rc, mode_probs, res_probs, rgba, atlas_w, 0, 0, atlas_w, atlas_h,
                            has_alpha, prev_m, cur_m);
    } else {
        for (int32_t i = 0; i < rect_count && !rc.overflow; i++) {
            msdf_rc_encode_rect(&rc, mode_probs, res_probs, rgba, atlas_w,
                                rects[i * 4 + 0], rects[i * 4 + 1],
                                rects[i * 4 + 2], rects[i * 4 + 3],
                                has_alpha, prev_m, cur_m);
        }
    }
    for (int i = 0; i < 5 && !rc.overflow; i++) msdf_rc_shift(&rc);

    free(prev_m);
    free(cur_m);
    if (rc.overflow) return NS_COMPRESS_ERROR_BUFFER;
    return rc.len + 1;
}

int32_t compress_msdf_decode(const uint8_t *src, int32_t size,
                             int32_t atlas_w, int32_t atlas_h,
                             const int32_t *rects, int32_t rect_count,
                             uint8_t *rgba, int32_t capacity) {
    if (!src || !rgba || size < 6) return NS_COMPRESS_ERROR_DATA;
    int64_t bytes = 0;
    int32_t err = msdf_rc_check_dims(atlas_w, atlas_h, &bytes);
    if (err != 0) return err;
    if (capacity < (int32_t)bytes) return NS_COMPRESS_ERROR_BUFFER;
    err = msdf_rc_check_rects(atlas_w, atlas_h, rects, rect_count);
    if (err != 0) return err;

    const int32_t flags = src[0];
    if ((flags & ~MSDF_RC_VALID_FLAGS) != 0) return NS_COMPRESS_ERROR_DATA;

    uint16_t mode_probs[MSDF_RC_MODE_PROBS];
    uint16_t res_probs[MSDF_RC_RES_PROBS];
    msdf_rc_init_probs(mode_probs, res_probs);

    uint8_t *prev_m = (uint8_t *)calloc((size_t)atlas_w, 1);
    uint8_t *cur_m = (uint8_t *)calloc((size_t)atlas_w, 1);
    if (!prev_m || !cur_m) {
        free(prev_m);
        free(cur_m);
        return NS_COMPRESS_ERROR_MEMORY;
    }

    memset(rgba, 0, (size_t)bytes);
    if ((flags & NS_COMPRESS_MSDF_BG_ALPHA_255) != 0) {
        int64_t pixels = (int64_t)atlas_w * (int64_t)atlas_h;
        for (int64_t i = 0; i < pixels; i++) rgba[i * 4 + 3] = 255u;
    }

    msdf_rc_dec dc;
    msdf_rc_dec_init(&dc, src + 1, size - 1);
    const int has_alpha = (flags & NS_COMPRESS_MSDF_ALPHA) != 0;
    if (rect_count == 0) {
        msdf_rc_decode_rect(&dc, mode_probs, res_probs, rgba, atlas_w, 0, 0, atlas_w, atlas_h,
                            has_alpha, prev_m, cur_m);
    } else {
        for (int32_t i = 0; i < rect_count; i++) {
            msdf_rc_decode_rect(&dc, mode_probs, res_probs, rgba, atlas_w,
                                rects[i * 4 + 0], rects[i * 4 + 1],
                                rects[i * 4 + 2], rects[i * 4 + 3],
                                has_alpha, prev_m, cur_m);
        }
    }

    free(prev_m);
    free(cur_m);
    return (int32_t)bytes;
}
