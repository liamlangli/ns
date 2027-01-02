// Pure C99 SPIR-V 1.5 constants, base64 wire-format codec, and resource reflector.
// No external SPIR-V or Vulkan headers required.
#pragma once

#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#define NS_SPIRV_MAGIC   0x07230203u
#define NS_SPIRV_VERSION 0x00010500u
#define NS_SPIRV_PREFIX  "// ns-spirv-1\n"
#define NS_SPIRV_PREFIX_LEN 14u

// Resource usage flags populated by ns_spirv_reflect (kept in sync with gpu.vulkan.c).
enum {
    NS_SPIRV_USE_ROOT            = 1u << 0,
    NS_SPIRV_USE_SCENE           = 1u << 1,
    NS_SPIRV_USE_SHADOW          = 1u << 2,
    NS_SPIRV_USE_TEXTURE_MAP     = 1u << 3,
    NS_SPIRV_USE_MASK_MAP        = 1u << 4,
    NS_SPIRV_USE_READ_TEXTURE    = 1u << 5,
    NS_SPIRV_USE_WRITE_TEXTURE   = 1u << 6,
    NS_SPIRV_USE_SECONDARY_WRITE = 1u << 7,
    NS_SPIRV_USE_TEXTURE_TABLE   = 1u << 8,
    NS_SPIRV_USE_MASK_LINEAR     = 1u << 9,
    NS_SPIRV_USE_SAMPLED_READ    = 1u << 10,
};

// SPIR-V opcodes (subset used by ns_shader and nsc).
enum {
    SPV_OP_NOP                          = 0u,
    SPV_OP_NAME                         = 5u,
    SPV_OP_MEMBER_NAME                  = 6u,
    SPV_OP_EXT_INST_IMPORT              = 11u,
    SPV_OP_EXT_INST                     = 12u,
    SPV_OP_MEMORY_MODEL                 = 14u,
    SPV_OP_ENTRY_POINT                  = 15u,
    SPV_OP_EXECUTION_MODE               = 16u,
    SPV_OP_CAPABILITY                   = 17u,
    SPV_OP_TYPE_VOID                    = 19u,
    SPV_OP_TYPE_BOOL                    = 20u,
    SPV_OP_TYPE_INT                     = 21u,
    SPV_OP_TYPE_FLOAT                   = 22u,
    SPV_OP_TYPE_VECTOR                  = 23u,
    SPV_OP_TYPE_MATRIX                  = 24u,
    SPV_OP_TYPE_IMAGE                   = 25u,
    SPV_OP_TYPE_SAMPLED_IMAGE           = 27u,
    SPV_OP_TYPE_ARRAY                   = 28u,
    SPV_OP_TYPE_RUNTIME_ARRAY           = 29u,
    SPV_OP_TYPE_STRUCT                  = 30u,
    SPV_OP_TYPE_POINTER                 = 32u,
    SPV_OP_TYPE_FUNCTION                = 33u,
    SPV_OP_CONSTANT_TRUE                = 41u,
    SPV_OP_CONSTANT_FALSE               = 42u,
    SPV_OP_CONSTANT                     = 43u,
    SPV_OP_CONSTANT_COMPOSITE           = 44u,
    SPV_OP_CONSTANT_NULL                = 46u,
    SPV_OP_FUNCTION                     = 54u,
    SPV_OP_FUNCTION_PARAMETER           = 55u,
    SPV_OP_FUNCTION_END                 = 56u,
    SPV_OP_FUNCTION_CALL                = 57u,
    SPV_OP_VARIABLE                     = 59u,
    SPV_OP_LOAD                         = 61u,
    SPV_OP_STORE                        = 62u,
    SPV_OP_ACCESS_CHAIN                 = 65u,
    SPV_OP_DECORATE                     = 71u,
    SPV_OP_MEMBER_DECORATE              = 72u,
    SPV_OP_VECTOR_EXTRACT_DYNAMIC       = 77u,
    SPV_OP_VECTOR_INSERT_DYNAMIC        = 78u,
    SPV_OP_VECTOR_SHUFFLE               = 79u,
    SPV_OP_COMPOSITE_CONSTRUCT          = 80u,
    SPV_OP_COMPOSITE_EXTRACT            = 81u,
    SPV_OP_IMAGE_SAMPLE_IMPLICIT_LOD    = 87u,
    SPV_OP_IMAGE_SAMPLE_EXPLICIT_LOD    = 88u,
    SPV_OP_IMAGE_SAMPLE_DREF_IMPLICIT   = 89u,
    SPV_OP_IMAGE_SAMPLE_DREF_EXPLICIT   = 90u,
    SPV_OP_IMAGE_FETCH                  = 95u,
    SPV_OP_IMAGE_WRITE                  = 99u,
    SPV_OP_IMAGE                        = 100u,
    SPV_OP_IMAGE_QUERY_SIZE_LOD         = 103u,
    SPV_OP_IMAGE_QUERY_LEVELS           = 106u,
    SPV_OP_CONVERT_F_TO_U               = 109u,
    SPV_OP_CONVERT_F_TO_S               = 110u,
    SPV_OP_CONVERT_S_TO_F               = 111u,
    SPV_OP_CONVERT_U_TO_F               = 112u,
    SPV_OP_U_CONVERT                    = 113u,
    SPV_OP_S_CONVERT                    = 114u,
    SPV_OP_BITCAST                      = 124u,
    SPV_OP_S_NEGATE                     = 126u,
    SPV_OP_F_NEGATE                     = 127u,
    SPV_OP_I_ADD                        = 128u,
    SPV_OP_F_ADD                        = 129u,
    SPV_OP_I_SUB                        = 130u,
    SPV_OP_F_SUB                        = 131u,
    SPV_OP_I_MUL                        = 132u,
    SPV_OP_F_MUL                        = 133u,
    SPV_OP_U_DIV                        = 134u,
    SPV_OP_S_DIV                        = 135u,
    SPV_OP_F_DIV                        = 136u,
    SPV_OP_U_MOD                        = 137u,
    SPV_OP_S_REM                        = 138u,
    SPV_OP_F_REM                        = 140u,
    SPV_OP_F_MOD                        = 141u,
    SPV_OP_VECTOR_TIMES_SCALAR          = 142u,
    SPV_OP_MATRIX_TIMES_SCALAR          = 143u,
    SPV_OP_VECTOR_TIMES_MATRIX          = 144u,
    SPV_OP_MATRIX_TIMES_VECTOR          = 145u,
    SPV_OP_MATRIX_TIMES_MATRIX          = 146u,
    SPV_OP_DOT                          = 148u,
    SPV_OP_LOGICAL_EQUAL                = 164u,
    SPV_OP_LOGICAL_NOT_EQUAL            = 165u,
    SPV_OP_LOGICAL_OR                   = 166u,
    SPV_OP_LOGICAL_AND                  = 167u,
    SPV_OP_LOGICAL_NOT                  = 168u,
    SPV_OP_SELECT                       = 169u,
    SPV_OP_I_EQUAL                      = 170u,
    SPV_OP_I_NOT_EQUAL                  = 171u,
    SPV_OP_U_GREATER_THAN               = 172u,
    SPV_OP_S_GREATER_THAN               = 173u,
    SPV_OP_U_GREATER_THAN_EQUAL         = 174u,
    SPV_OP_S_GREATER_THAN_EQUAL         = 175u,
    SPV_OP_U_LESS_THAN                  = 176u,
    SPV_OP_S_LESS_THAN                  = 177u,
    SPV_OP_U_LESS_THAN_EQUAL            = 178u,
    SPV_OP_S_LESS_THAN_EQUAL            = 179u,
    SPV_OP_F_ORD_EQUAL                  = 180u,
    SPV_OP_F_ORD_NOT_EQUAL              = 182u,
    SPV_OP_F_ORD_LESS_THAN              = 184u,
    SPV_OP_F_ORD_GREATER_THAN           = 186u,
    SPV_OP_F_ORD_LESS_THAN_EQUAL        = 188u,
    SPV_OP_F_ORD_GREATER_THAN_EQUAL     = 190u,
    SPV_OP_SHIFT_RIGHT_LOGICAL          = 194u,
    SPV_OP_SHIFT_RIGHT_ARITHMETIC       = 195u,
    SPV_OP_SHIFT_LEFT_LOGICAL           = 196u,
    SPV_OP_BITWISE_OR                   = 197u,
    SPV_OP_BITWISE_XOR                  = 198u,
    SPV_OP_BITWISE_AND                  = 199u,
    SPV_OP_NOT                          = 200u,
    SPV_OP_DPDX                         = 207u,
    SPV_OP_DPDY                         = 208u,
    SPV_OP_CONTROL_BARRIER              = 224u,
    SPV_OP_MEMORY_BARRIER               = 225u,
    SPV_OP_ATOMIC_I_ADD                 = 234u,
    SPV_OP_LOOP_MERGE                   = 246u,
    SPV_OP_SELECTION_MERGE              = 247u,
    SPV_OP_LABEL                        = 248u,
    SPV_OP_BRANCH                       = 249u,
    SPV_OP_BRANCH_CONDITIONAL           = 250u,
    SPV_OP_SWITCH                       = 251u,
    SPV_OP_KILL                         = 252u,
    SPV_OP_RETURN                       = 253u,
    SPV_OP_RETURN_VALUE                 = 254u,
    SPV_OP_UNREACHABLE                  = 255u,
};

// SPIR-V enums.
enum {
    SPV_CAP_SHADER                         = 1u,
    SPV_CAP_STORAGE_IMAGE_EXTENDED_FORMATS = 49u,
    SPV_CAP_IMAGE_QUERY                    = 50u,

    SPV_ADDR_LOGICAL                       = 0u,
    SPV_MEM_GLSL450                        = 1u,

    SPV_EXEC_VERTEX                        = 0u,
    SPV_EXEC_FRAGMENT                      = 4u,
    SPV_EXEC_GL_COMPUTE                    = 5u,

    SPV_MODE_ORIGIN_UPPER_LEFT             = 7u,
    SPV_MODE_DEPTH_REPLACING               = 12u,
    SPV_MODE_LOCAL_SIZE                    = 17u,

    SPV_SC_UNIFORM_CONSTANT                = 0u,
    SPV_SC_INPUT                           = 1u,
    SPV_SC_UNIFORM                         = 2u,
    SPV_SC_OUTPUT                          = 3u,
    SPV_SC_WORKGROUP                       = 4u,
    SPV_SC_FUNCTION                        = 7u,
    SPV_SC_STORAGE_BUFFER                  = 12u,

    SPV_DIM_2D                             = 1u,

    SPV_IMG_FMT_UNKNOWN                    = 0u,
    SPV_IMG_FMT_RGBA8                      = 4u,
    SPV_IMG_FMT_R11F_G11F_B10F             = 8u,

    SPV_IMG_OP_LOD                         = 0x2u,
    SPV_IMG_OP_GRAD                        = 0x4u,

    SPV_DEC_BLOCK                          = 2u,
    SPV_DEC_ROW_MAJOR                      = 4u,
    SPV_DEC_COL_MAJOR                      = 5u,
    SPV_DEC_ARRAY_STRIDE                   = 6u,
    SPV_DEC_MATRIX_STRIDE                  = 7u,
    SPV_DEC_BUILTIN                        = 11u,
    SPV_DEC_FLAT                           = 14u,
    SPV_DEC_NON_WRITABLE                   = 24u,
    SPV_DEC_NON_READABLE                   = 25u,
    SPV_DEC_LOCATION                       = 30u,
    SPV_DEC_BINDING                        = 33u,
    SPV_DEC_DESCRIPTOR_SET                 = 34u,
    SPV_DEC_OFFSET                         = 35u,

    SPV_BI_POSITION                        = 0u,
    SPV_BI_FRAG_COORD                      = 15u,
    SPV_BI_FRAG_DEPTH                      = 22u,
    SPV_BI_WORKGROUP_ID                    = 26u,
    SPV_BI_LOCAL_INVOCATION_ID             = 27u,
    SPV_BI_GLOBAL_INVOCATION_ID            = 28u,
    SPV_BI_VERTEX_INDEX                    = 42u,
    SPV_BI_INSTANCE_INDEX                  = 43u,

    SPV_SCOPE_DEVICE                       = 1u,
    SPV_SCOPE_WORKGROUP                    = 2u,

    SPV_SEM_NONE                           = 0u,
    SPV_SEM_ACQUIRE_RELEASE                = 0x8u,
    SPV_SEM_WORKGROUP_MEMORY               = 0x100u,
};

// GLSL.std.450 extended instruction IDs.
enum {
    SPV_GLSL_FABS            = 4u,
    SPV_GLSL_SABS            = 5u,
    SPV_GLSL_FLOOR           = 8u,
    SPV_GLSL_CEIL            = 9u,
    SPV_GLSL_FRACT           = 10u,
    SPV_GLSL_SIN             = 13u,
    SPV_GLSL_COS             = 14u,
    SPV_GLSL_TAN             = 15u,
    SPV_GLSL_ATAN2           = 25u,
    SPV_GLSL_POW             = 26u,
    SPV_GLSL_EXP             = 27u,
    SPV_GLSL_LOG             = 28u,
    SPV_GLSL_EXP2            = 29u,
    SPV_GLSL_LOG2            = 30u,
    SPV_GLSL_SQRT            = 31u,
    SPV_GLSL_FMIN            = 37u,
    SPV_GLSL_UMIN            = 38u,
    SPV_GLSL_SMIN            = 39u,
    SPV_GLSL_FMAX            = 40u,
    SPV_GLSL_UMAX            = 41u,
    SPV_GLSL_SMAX            = 42u,
    SPV_GLSL_FCLAMP          = 43u,
    SPV_GLSL_UCLAMP          = 44u,
    SPV_GLSL_SCLAMP          = 45u,
    SPV_GLSL_FMIX            = 46u,
    SPV_GLSL_PACK_HALF2X16   = 58u,
    SPV_GLSL_UNPACK_HALF2X16 = 62u,
    SPV_GLSL_LENGTH          = 66u,
    SPV_GLSL_DISTANCE        = 67u,
    SPV_GLSL_CROSS           = 68u,
    SPV_GLSL_NORMALIZE       = 69u,
};

typedef struct ns_spirv_info {
    uint32_t usage;
    uint32_t storage_slot_count;
    uint32_t exec_model;
    uint32_t flat_decorations;
} ns_spirv_info;

static inline int ns_spirv_is_encoded(const char *s) {
    return s && strncmp(s, NS_SPIRV_PREFIX, NS_SPIRV_PREFIX_LEN) == 0;
}

static inline int ns_spirv_b64_val(unsigned char c) {
    if (c >= 'A' && c <= 'Z') return (int)(c - 'A');
    if (c >= 'a' && c <= 'z') return (int)(c - 'a') + 26;
    if (c >= '0' && c <= '9') return (int)(c - '0') + 52;
    if (c == '+') return 62;
    if (c == '/') return 63;
    return -1;
}

// Encode little-endian uint32_t SPIR-V words into "// ns-spirv-1\n" + base64.
// Caller owns *out_str (free with free()).
static inline int ns_spirv_encode(const uint32_t *words, size_t word_count,
                                  char **out_str, size_t *out_len) {
    static const char b64[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    if (!words || word_count < 5 || !out_str) return 0;
    size_t nbytes = word_count * 4u;
    size_t b64_len = ((nbytes + 2u) / 3u) * 4u;
    size_t total = NS_SPIRV_PREFIX_LEN + b64_len;
    char *buf = (char *)malloc(total + 1u);
    if (!buf) return 0;
    memcpy(buf, NS_SPIRV_PREFIX, NS_SPIRV_PREFIX_LEN);
    char *dst = buf + NS_SPIRV_PREFIX_LEN;
    for (size_t i = 0; i < nbytes; i += 3u) {
        size_t w0 = i >> 2, s0 = (i & 3u) * 8u;
        uint32_t v0 = (words[w0] >> s0) & 0xffu;
        uint32_t v1 = 0u, v2 = 0u;
        if (i + 1u < nbytes) {
            size_t j = i + 1u;
            v1 = (words[j >> 2] >> ((j & 3u) * 8u)) & 0xffu;
        }
        if (i + 2u < nbytes) {
            size_t j = i + 2u;
            v2 = (words[j >> 2] >> ((j & 3u) * 8u)) & 0xffu;
        }
        uint32_t triple = (v0 << 16) | (v1 << 8) | v2;
        *dst++ = b64[(triple >> 18) & 63u];
        *dst++ = b64[(triple >> 12) & 63u];
        *dst++ = (i + 1u < nbytes) ? b64[(triple >> 6) & 63u] : '=';
        *dst++ = (i + 2u < nbytes) ? b64[triple & 63u] : '=';
    }
    *dst = '\0';
    *out_str = buf;
    if (out_len) *out_len = total;
    return 1;
}

// Decode "// ns-spirv-1\n" + base64 into little-endian uint32_t SPIR-V words.
// Caller owns *out_words (free with free()).
static inline int ns_spirv_decode(const char *s, uint32_t **out_words, size_t *out_word_count) {
    if (!ns_spirv_is_encoded(s) || !out_words || !out_word_count) return 0;
    const char *p = s + NS_SPIRV_PREFIX_LEN;
    size_t slen = strlen(p);
    // Strip trailing whitespace/newlines.
    while (slen > 0 && (p[slen - 1] == '\n' || p[slen - 1] == '\r' || p[slen - 1] == ' ' || p[slen - 1] == '\t')) {
        slen--;
    }
    if (slen == 0) return 0;
    size_t cap = (slen / 4u + 1u) * 3u;
    unsigned char *bytes = (unsigned char *)malloc(cap ? cap : 1u);
    if (!bytes) return 0;
    size_t nbytes = 0;
    uint32_t acc = 0;
    int bits = 0;
    for (size_t i = 0; i < slen; i++) {
        unsigned char c = (unsigned char)p[i];
        if (c == '\n' || c == '\r' || c == ' ' || c == '\t') continue;
        if (c == '=') break;
        int v = ns_spirv_b64_val(c);
        if (v < 0) {
            free(bytes);
            return 0;
        }
        acc = (acc << 6) | (uint32_t)v;
        bits += 6;
        if (bits >= 8) {
            bits -= 8;
            if (nbytes >= cap) {
                free(bytes);
                return 0;
            }
            bytes[nbytes++] = (unsigned char)((acc >> bits) & 0xffu);
        }
    }
    if (nbytes < 20u || (nbytes & 3u) != 0u) {
        free(bytes);
        return 0;
    }
    size_t wc = nbytes / 4u;
    uint32_t *words = (uint32_t *)malloc(wc * sizeof(uint32_t));
    if (!words) {
        free(bytes);
        return 0;
    }
    for (size_t i = 0; i < wc; i++) {
        const unsigned char *b = bytes + i * 4u;
        words[i] = (uint32_t)b[0] | ((uint32_t)b[1] << 8) | ((uint32_t)b[2] << 16) | ((uint32_t)b[3] << 24);
    }
    free(bytes);
    if (words[0] != NS_SPIRV_MAGIC) {
        free(words);
        return 0;
    }
    *out_words = words;
    *out_word_count = wc;
    return 1;
}

static inline int ns_spirv_str_eq_words(const uint32_t *words, size_t max_words, const char *lit) {
    size_t len = strlen(lit);
    size_t needed = len / 4u + 1u;
    if (needed > max_words) return 0;
    for (size_t i = 0; i < len; i++) {
        unsigned char c = (unsigned char)((words[i >> 2] >> ((i & 3u) * 8u)) & 0xffu);
        if (c != (unsigned char)lit[i]) return 0;
    }
    unsigned char term = (unsigned char)((words[len >> 2] >> ((len & 3u) * 8u)) & 0xffu);
    return term == 0u;
}

static inline int ns_spirv_parse_storage_name(const uint32_t *words, size_t max_words, uint32_t *out_slot) {
    static const char prefix[] = "ns_storage_buffer_";
    size_t plen = sizeof(prefix) - 1u;
    size_t pos = 0;
    for (size_t i = 0; i < plen; i++) {
        if ((i >> 2) >= max_words) return 0;
        unsigned char c = (unsigned char)((words[i >> 2] >> ((i & 3u) * 8u)) & 0xffu);
        if (c != (unsigned char)prefix[i]) return 0;
    }
    pos = plen;
    if ((pos >> 2) >= max_words) return 0;
    unsigned char c = (unsigned char)((words[pos >> 2] >> ((pos & 3u) * 8u)) & 0xffu);
    if (c < '0' || c > '9') return 0;
    uint32_t val = 0;
    while ((pos >> 2) < max_words) {
        c = (unsigned char)((words[pos >> 2] >> ((pos & 3u) * 8u)) & 0xffu);
        if (c == 0u) break;
        if (c < '0' || c > '9') return 0;
        if (val > (0xffffffffu - (uint32_t)(c - '0')) / 10u) val = 0xffffffffu;
        else val = val * 10u + (uint32_t)(c - '0');
        pos++;
    }
    *out_slot = val;
    return 1;
}

// Reflect resource usage and storage slot count directly from a SPIR-V module.
static inline int ns_spirv_reflect(const uint32_t *words, size_t word_count, ns_spirv_info *out) {
    if (!words || word_count < 5 || words[0] != NS_SPIRV_MAGIC || !out) return 0;
    memset(out, 0, sizeof(*out));
    uint32_t bound = words[3];
    // Optional compact lookup table for id -> flags when bound is reasonable.
    unsigned char *id_kind = NULL;
    uint32_t *id_binding = NULL;
    uint32_t *id_type = NULL;
    uint32_t *id_sc = NULL;
    if (bound > 0 && bound <= 131072u) {
        id_kind = (unsigned char *)calloc(bound, 1u);
        id_binding = (uint32_t *)calloc(bound, sizeof(uint32_t));
        id_type = (uint32_t *)calloc(bound, sizeof(uint32_t));
        id_sc = (uint32_t *)calloc(bound, sizeof(uint32_t));
    }
    // Pass 1: EntryPoint, OpName, OpDecorate, OpTypeImage/SampledImage/Pointer, OpVariable.
    uint32_t mask_id = 0, read_tex_id = 0;
    size_t i = 5u;
    while (i < word_count) {
        uint32_t hdr = words[i];
        uint32_t wc = hdr >> 16;
        uint32_t op = hdr & 0xffffu;
        if (wc == 0 || i + wc > word_count) break;
        if (op == SPV_OP_ENTRY_POINT && wc >= 4u) {
            out->exec_model = words[i + 1u];
        } else if (op == SPV_OP_NAME && wc >= 3u) {
            uint32_t target = words[i + 1u];
            const uint32_t *nw = &words[i + 2u];
            size_t nmax = wc - 2u;
            uint32_t slot = 0;
            if (ns_spirv_str_eq_words(nw, nmax, "ns_root")) {
                out->usage |= NS_SPIRV_USE_ROOT;
            } else if (ns_spirv_str_eq_words(nw, nmax, "ns_uniforms")) {
                out->usage |= NS_SPIRV_USE_SCENE;
            } else if (ns_spirv_str_eq_words(nw, nmax, "ns_shadow_map")) {
                out->usage |= NS_SPIRV_USE_SHADOW;
            } else if (ns_spirv_str_eq_words(nw, nmax, "ns_texture_map")) {
                out->usage |= NS_SPIRV_USE_TEXTURE_MAP;
            } else if (ns_spirv_str_eq_words(nw, nmax, "ns_mask_map")) {
                out->usage |= NS_SPIRV_USE_MASK_MAP;
                mask_id = target;
            } else if (ns_spirv_str_eq_words(nw, nmax, "ns_read_texture")) {
                out->usage |= NS_SPIRV_USE_READ_TEXTURE;
                read_tex_id = target;
            } else if (ns_spirv_str_eq_words(nw, nmax, "ns_write_texture")) {
                out->usage |= NS_SPIRV_USE_WRITE_TEXTURE;
            } else if (ns_spirv_str_eq_words(nw, nmax, "ns_secondary_write_texture")) {
                out->usage |= NS_SPIRV_USE_SECONDARY_WRITE;
            } else if (ns_spirv_str_eq_words(nw, nmax, "ns_texture_table")) {
                out->usage |= NS_SPIRV_USE_TEXTURE_TABLE;
            } else if (ns_spirv_parse_storage_name(nw, nmax, &slot)) {
                uint32_t required = slot >= 0xffffffffu ? 0xffffffffu : slot + 1u;
                if (required > out->storage_slot_count) out->storage_slot_count = required;
            }
        } else if (op == SPV_OP_DECORATE && wc >= 3u) {
            uint32_t target = words[i + 1u];
            uint32_t dec = words[i + 2u];
            if (dec == SPV_DEC_FLAT) out->flat_decorations++;
            if (dec == SPV_DEC_BINDING && wc >= 4u && id_binding && target < bound) {
                id_binding[target] = words[i + 3u] + 1u; // +1 so 0 means unset
            }
        } else if (op == SPV_OP_TYPE_SAMPLED_IMAGE && wc >= 3u && id_kind && words[i + 1u] < bound) {
            id_kind[words[i + 1u]] = 1u; // sampled image
        } else if (op == SPV_OP_TYPE_POINTER && wc >= 4u && id_type && id_sc && words[i + 1u] < bound) {
            id_sc[words[i + 1u]] = words[i + 2u] + 1u;
            id_type[words[i + 1u]] = words[i + 3u];
        } else if (op == SPV_OP_VARIABLE && wc >= 4u) {
            uint32_t tid = words[i + 1u];
            uint32_t vid = words[i + 2u];
            uint32_t sc = words[i + 3u];
            if (id_type && id_sc && vid < bound) {
                id_type[vid] = tid;
                id_sc[vid] = sc + 1u;
            }
            if (sc == SPV_SC_STORAGE_BUFFER && id_binding && vid < bound && id_binding[vid] > 0u) {
                uint32_t b = id_binding[vid] - 1u;
                if (b >= 8u) {
                    uint32_t req = (b - 8u) + 1u;
                    if (req > out->storage_slot_count) out->storage_slot_count = req;
                }
            }
        }
        i += wc;
    }
    // Check if ns_read_texture is a sampled image (vs storage image).
    if (read_tex_id && id_kind && id_type && read_tex_id < bound) {
        uint32_t ptr_t = id_type[read_tex_id];
        if (ptr_t < bound) {
            uint32_t pointee = id_type[ptr_t];
            if (pointee < bound && id_kind[pointee] == 1u) {
                out->usage |= NS_SPIRV_USE_SAMPLED_READ;
            }
        }
    }
    // Pass 2: detect linear sampling (explicit Lod or Grad) on ns_mask_map.
    if (mask_id && id_type && id_kind) {
        i = 5u;
        while (i < word_count) {
            uint32_t hdr = words[i];
            uint32_t wc = hdr >> 16;
            uint32_t op = hdr & 0xffffu;
            if (wc == 0 || i + wc > word_count) break;
            if (op == SPV_OP_LOAD && wc >= 4u) {
                uint32_t res = words[i + 2u];
                uint32_t ptr = words[i + 3u];
                if (res < bound && ptr == mask_id) {
                    id_kind[res] = 2u; // loaded ns_mask_map
                }
            } else if (op == SPV_OP_IMAGE_SAMPLE_EXPLICIT_LOD && wc >= 5u) {
                uint32_t img = words[i + 3u];
                if (img < bound && id_kind[img] == 2u) {
                    out->usage |= NS_SPIRV_USE_MASK_LINEAR;
                }
            }
            i += wc;
        }
    }
    free(id_kind);
    free(id_binding);
    free(id_type);
    free(id_sc);
    return 1;
}
