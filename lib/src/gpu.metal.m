#include <Foundation/Foundation.h>
#include <TargetConditionals.h>
#include <AvailabilityMacros.h>
#import <Metal/Metal.h>
#import <MetalKit/MetalKit.h>
#import <CoreVideo/CoreVideo.h>
#include <objc/objc.h>
#if TARGET_OS_OSX
#include <arpa/inet.h>
#include <sys/socket.h>
#include <mach-o/dyld.h>
#include <CommonCrypto/CommonDigest.h>
#include <objc/runtime.h>
#endif
#include <assert.h>
#include <dlfcn.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>
#import <dispatch/semaphore.h>
#import <QuartzCore/CoreAnimation.h> // needed for CAMetalDrawable

#include "gpu.h"
#include "ns_workgroup.h"

// Metal exposes 31 buffer argument indices (0...30) per shader stage. Nano
// Script reserves 0...2 for root/uniform plumbing, leaving the rest as
// shader_buffer_* storage slots.
enum {
    GPU_MTL_STORAGE_BINDING_BASE = 3,
    GPU_MTL_BUFFER_BINDING_COUNT = 31,
    GPU_MTL_STORAGE_SLOT_COUNT = GPU_MTL_BUFFER_BINDING_COUNT - GPU_MTL_STORAGE_BINDING_BASE,
};

static MTLTextureType _mtl_texture_type(gpu_texture_type type) {
    switch (type) {
        case TEXTURE_2D: return MTLTextureType2D;
        case TEXTURE_CUBE: return MTLTextureTypeCube;
        case TEXTURE_3D: return MTLTextureType3D;
        case TEXTURE_ARRAY: return MTLTextureType2DArray;
    }
    return MTLTextureType2D;
}

// PVRTC has no mapping: Apple deprecated it (macOS 15, iOS 18) in favour
// of ASTC, ETC2 and BC, so a PVRTC texture is refused and its loader falls
// back to the source picture.
static MTLPixelFormat _mtl_pixel_format(gpu_pixel_format format) {
    switch (format) {
        case PIXELFORMAT_ASTC_4x4_RGBA: return MTLPixelFormatASTC_4x4_LDR;
        case PIXELFORMAT_ASTC_4x4_SRGBA: return MTLPixelFormatASTC_4x4_sRGB;
        case PIXELFORMAT_ASTC_6x6_RGBA: return MTLPixelFormatASTC_6x6_LDR;
        case PIXELFORMAT_ASTC_6x6_SRGBA: return MTLPixelFormatASTC_6x6_sRGB;
        default: break;
    }
    if (@available(macOS 11.0, iOS 8.0, *)) {
        switch (format) {
            case PIXELFORMAT_ETC2_RGB8: return MTLPixelFormatETC2_RGB8;
            case PIXELFORMAT_ETC2_SRGB8: return MTLPixelFormatETC2_RGB8_sRGB;
            case PIXELFORMAT_ETC2_RGB8A1: return MTLPixelFormatETC2_RGB8A1;
            case PIXELFORMAT_ETC2_RGBA8: return MTLPixelFormatEAC_RGBA8;
            case PIXELFORMAT_ETC2_SRGB8A8: return MTLPixelFormatEAC_RGBA8_sRGB;
            case PIXELFORMAT_ETC2_RG11: return MTLPixelFormatEAC_RG11Unorm;
            case PIXELFORMAT_ETC2_RG11SN: return MTLPixelFormatEAC_RG11Snorm;
            default: break;
        }
    }
#if TARGET_OS_IOS
    if (@available(iOS 16.4, *)) {
        switch (format) {
            case PIXELFORMAT_BC1_RGBA: return MTLPixelFormatBC1_RGBA;
            case PIXELFORMAT_BC2_RGBA: return MTLPixelFormatBC2_RGBA;
            case PIXELFORMAT_BC3_RGBA: return MTLPixelFormatBC3_RGBA;
            case PIXELFORMAT_BC3_SRGBA: return MTLPixelFormatBC3_RGBA_sRGB;
            case PIXELFORMAT_BC4_R: return MTLPixelFormatBC4_RUnorm;
            case PIXELFORMAT_BC4_RSN: return MTLPixelFormatBC4_RSnorm;
            case PIXELFORMAT_BC5_RG: return MTLPixelFormatBC5_RGUnorm;
            case PIXELFORMAT_BC5_RGSN: return MTLPixelFormatBC5_RGSnorm;
            case PIXELFORMAT_BC6H_RGBF: return MTLPixelFormatBC6H_RGBFloat;
            case PIXELFORMAT_BC6H_RGBUF: return MTLPixelFormatBC6H_RGBUfloat;
            case PIXELFORMAT_BC7_RGBA: return MTLPixelFormatBC7_RGBAUnorm;
            case PIXELFORMAT_BC7_SRGBA: return MTLPixelFormatBC7_RGBAUnorm_sRGB;
            default: break;
        }
    }
#else
    switch (format) {
        case PIXELFORMAT_BC1_RGBA: return MTLPixelFormatBC1_RGBA;
        case PIXELFORMAT_BC2_RGBA: return MTLPixelFormatBC2_RGBA;
        case PIXELFORMAT_BC3_RGBA: return MTLPixelFormatBC3_RGBA;
        case PIXELFORMAT_BC3_SRGBA: return MTLPixelFormatBC3_RGBA_sRGB;
        case PIXELFORMAT_BC4_R: return MTLPixelFormatBC4_RUnorm;
        case PIXELFORMAT_BC4_RSN: return MTLPixelFormatBC4_RSnorm;
        case PIXELFORMAT_BC5_RG: return MTLPixelFormatBC5_RGUnorm;
        case PIXELFORMAT_BC5_RGSN: return MTLPixelFormatBC5_RGSnorm;
        case PIXELFORMAT_BC6H_RGBF: return MTLPixelFormatBC6H_RGBFloat;
        case PIXELFORMAT_BC6H_RGBUF: return MTLPixelFormatBC6H_RGBUfloat;
        case PIXELFORMAT_BC7_RGBA: return MTLPixelFormatBC7_RGBAUnorm;
        case PIXELFORMAT_BC7_SRGBA: return MTLPixelFormatBC7_RGBAUnorm_sRGB;
        default: break;
    }
#endif
    switch (format) {
        case PIXELFORMAT_R8: return MTLPixelFormatR8Unorm;
        case PIXELFORMAT_R8SN: return MTLPixelFormatR8Snorm;
        case PIXELFORMAT_R8UI: return MTLPixelFormatR8Uint;
        case PIXELFORMAT_R8SI: return MTLPixelFormatR8Sint;
        case PIXELFORMAT_R16: return MTLPixelFormatR16Unorm;
        case PIXELFORMAT_R16SN: return MTLPixelFormatR16Snorm;
        case PIXELFORMAT_R16UI: return MTLPixelFormatR16Uint;
        case PIXELFORMAT_R16SI: return MTLPixelFormatR16Sint;
        case PIXELFORMAT_R16F: return MTLPixelFormatR16Float;
        case PIXELFORMAT_RG8: return MTLPixelFormatRG8Unorm;
        case PIXELFORMAT_RG8SN: return MTLPixelFormatRG8Snorm;
        case PIXELFORMAT_RG8UI: return MTLPixelFormatRG8Uint;
        case PIXELFORMAT_RG8SI: return MTLPixelFormatRG8Sint;
        case PIXELFORMAT_R32UI: return MTLPixelFormatR32Uint;
        case PIXELFORMAT_R32SI: return MTLPixelFormatR32Sint;
        case PIXELFORMAT_R32F: return MTLPixelFormatR32Float;
        case PIXELFORMAT_RG16: return MTLPixelFormatRG16Unorm;
        case PIXELFORMAT_RG16SN: return MTLPixelFormatRG16Snorm;
        case PIXELFORMAT_RG16UI: return MTLPixelFormatRG16Uint;
        case PIXELFORMAT_RG16SI: return MTLPixelFormatRG16Sint;
        case PIXELFORMAT_RG16F: return MTLPixelFormatRG16Float;
        case PIXELFORMAT_RGBA8: return MTLPixelFormatRGBA8Unorm;
        case PIXELFORMAT_SRGB8A8: return MTLPixelFormatRGBA8Unorm_sRGB;
        case PIXELFORMAT_RGBA8SN: return MTLPixelFormatRGBA8Snorm;
        case PIXELFORMAT_RGBA8UI: return MTLPixelFormatRGBA8Uint;
        case PIXELFORMAT_RGBA8SI: return MTLPixelFormatRGBA8Sint;
        case PIXELFORMAT_BGRA8: return MTLPixelFormatBGRA8Unorm;
        case PIXELFORMAT_RGB10A2: return MTLPixelFormatRGB10A2Unorm;
        case PIXELFORMAT_RG11B10F: return MTLPixelFormatRG11B10Float;
        case PIXELFORMAT_RGB9E5: return MTLPixelFormatRGB9E5Float;
        case PIXELFORMAT_RG32UI: return MTLPixelFormatRG32Uint;
        case PIXELFORMAT_RG32SI: return MTLPixelFormatRG32Sint;
        case PIXELFORMAT_RG32F: return MTLPixelFormatRG32Float;
        case PIXELFORMAT_RGBA16: return MTLPixelFormatRGBA16Unorm;
        case PIXELFORMAT_RGBA16SN: return MTLPixelFormatRGBA16Snorm;
        case PIXELFORMAT_RGBA16UI: return MTLPixelFormatRGBA16Uint;
        case PIXELFORMAT_RGBA16SI: return MTLPixelFormatRGBA16Sint;
        case PIXELFORMAT_RGBA16F: return MTLPixelFormatRGBA16Float;
        case PIXELFORMAT_RGBA32UI: return MTLPixelFormatRGBA32Uint;
        case PIXELFORMAT_RGBA32SI: return MTLPixelFormatRGBA32Sint;
        case PIXELFORMAT_RGBA32F: return MTLPixelFormatRGBA32Float;
        case PIXELFORMAT_DEPTH: return MTLPixelFormatDepth32Float;
        case PIXELFORMAT_DEPTH16: return MTLPixelFormatDepth16Unorm;
        case PIXELFORMAT_DEPTH_STENCIL: return MTLPixelFormatDepth32Float_Stencil8;
        case _PIXELFORMAT_DEFAULT:
        case PIXELFORMAT_NONE:
        case PIXELFORMAT_BC1_RGBA:
        case PIXELFORMAT_BC2_RGBA:
        case PIXELFORMAT_BC3_RGBA:
        case PIXELFORMAT_BC3_SRGBA:
        case PIXELFORMAT_BC4_R:
        case PIXELFORMAT_BC4_RSN:
        case PIXELFORMAT_BC5_RG:
        case PIXELFORMAT_BC5_RGSN:
        case PIXELFORMAT_BC6H_RGBF:
        case PIXELFORMAT_BC6H_RGBUF:
        case PIXELFORMAT_BC7_RGBA:
        case PIXELFORMAT_BC7_SRGBA:
        case PIXELFORMAT_PVRTC_RGB_2BPP:
        case PIXELFORMAT_PVRTC_RGB_4BPP:
        case PIXELFORMAT_PVRTC_RGBA_2BPP:
        case PIXELFORMAT_PVRTC_RGBA_4BPP:
        case PIXELFORMAT_ETC2_RGB8:
        case PIXELFORMAT_ETC2_SRGB8:
        case PIXELFORMAT_ETC2_RGB8A1:
        case PIXELFORMAT_ETC2_RGBA8:
        case PIXELFORMAT_ETC2_SRGB8A8:
        case PIXELFORMAT_ETC2_RG11:
        case PIXELFORMAT_ETC2_RG11SN:
        case PIXELFORMAT_ASTC_4x4_RGBA:
        case PIXELFORMAT_ASTC_4x4_SRGBA:
        case PIXELFORMAT_ASTC_6x6_RGBA:
        case PIXELFORMAT_ASTC_6x6_SRGBA:
        case _PIXELFORMAT_NUM:
            return MTLPixelFormatInvalid;
    }
    return MTLPixelFormatInvalid;
}

static MTLLoadAction _mtl_load_action(gpu_load_action action) {
    switch (action) {
        case LOAD_ACTION_CLEAR: return MTLLoadActionClear;
        case LOAD_ACTION_LOAD: return MTLLoadActionLoad;
        case LOAD_ACTION_DONTCARE: return MTLLoadActionDontCare;
    }
    return MTLLoadActionDontCare;
}

static MTLCompareFunction _mtl_compare_function(gpu_compare_func func) {
    switch (func) {
        case COMPARE_NEVER: return MTLCompareFunctionNever;
        case COMPARE_LESS: return MTLCompareFunctionLess;
        case COMPARE_EQUAL: return MTLCompareFunctionEqual;
        case COMPARE_LESS_EQUAL: return MTLCompareFunctionLessEqual;
        case COMPARE_GREATER: return MTLCompareFunctionGreater;
        case COMPARE_NOT_EQUAL: return MTLCompareFunctionNotEqual;
        case COMPARE_GREATER_EQUAL: return MTLCompareFunctionGreaterEqual;
        case COMPARE_ALWAYS:
        case COMPARE_AUTO:
            return MTLCompareFunctionAlways;
    }
    return MTLCompareFunctionAlways;
}

static MTLStencilOperation _mtl_stencil_op(gpu_stencil_op op) {
    switch (op) {
        case STENCIL_OP_ZERO: return MTLStencilOperationZero;
        case STENCIL_OP_REPLACE: return MTLStencilOperationReplace;
        case STENCIL_OP_INCR_CLAMP: return MTLStencilOperationIncrementClamp;
        case STENCIL_OP_DECR_CLAMP: return MTLStencilOperationDecrementClamp;
        case STENCIL_OP_INVERT: return MTLStencilOperationInvert;
        case STENCIL_OP_INCR_WRAP: return MTLStencilOperationIncrementWrap;
        case STENCIL_OP_DECR_WRAP: return MTLStencilOperationDecrementWrap;
        case STENCIL_OP_KEEP: return MTLStencilOperationKeep;
    }
    return MTLStencilOperationKeep;
}

static MTLCullMode _mtl_cull_mode(gpu_cull_mode mode) {
    switch (mode) {
        case CULL_NONE: return MTLCullModeNone;
        case CULL_FRONT: return MTLCullModeFront;
        case CULL_BACK: return MTLCullModeBack;
    }
    return MTLCullModeNone;
}

static MTLWinding _mtl_winding(gpu_face_winding winding) {
    switch (winding) {
        case FACE_WINDING_CCW: return MTLWindingCounterClockwise;
        case FACE_WINDING_CW: return MTLWindingClockwise;
    }
    return MTLWindingCounterClockwise;
}

static MTLPrimitiveType _mtl_primitive_type(gpu_primitive_type type) {
    switch (type) {
        case PRIMITIVE_POINTS: return MTLPrimitiveTypePoint;
        case PRIMITIVE_LINES: return MTLPrimitiveTypeLine;
        case PRIMITIVE_LINE_STRIP:
        case PRIMITIVE_LINE_LOOP:
            return MTLPrimitiveTypeLineStrip;
        case PRIMITIVE_TRIANGLES: return MTLPrimitiveTypeTriangle;
        case PRIMITIVE_TRIANGLE_STRIP:
        case PRIMITIVE_TRIANGLE_FAN:
            return MTLPrimitiveTypeTriangleStrip;
    }
    return MTLPrimitiveTypeTriangle;
}

static MTLIndexType _mtl_index_type(gpu_index_type type) {
    switch (type) {
        case INDEX_UINT16: return MTLIndexTypeUInt16;
        case INDEX_UINT32: return MTLIndexTypeUInt32;
        case INDEX_NONE: return MTLIndexTypeUInt16;
    }
    return MTLIndexTypeUInt16;
}

// ---- compiled-pipeline cache ------------------------------------------------
//
// Metal cannot serialize a library it compiled from source, so the source is
// still compiled every launch; what a launch can skip is turning those
// functions into pipeline states, which is the expensive half. A per-shader
// MTLBinaryArchive holds the pipelines the shader was drawn with, and storage
// keeps the archive on disk under the shader name and a hash of its source.
// Every tier Metal runs on supports this - macOS, iOS and visionOS alike - and
// none of them can run the offline metal compiler, which is why the archive is
// what gets cached rather than a metallib.
//
// storage is reached through dlsym rather than a link dependency: gpu must keep
// building where there is no storage module, and a program that never called
// storage_init simply compiles its pipelines every launch.

#define GPU_MTL_CACHE_NAME_CAPACITY 128

// A shader keeps a pipeline per render state and pass formats it is drawn
// with, so a shader drawn in two passes a frame - a shadow pass and the main
// pass - builds each pipeline once. Past GPU_MTL_PSO_SLOTS states the oldest
// pipeline is replaced and rebuilt on its next use.
#define GPU_MTL_PSO_SLOTS 8
// A pipeline rebuilt after eviction comes from Metal's in-process cache faster
// than from a binary archive lookup, so the archive is consulted once per
// render state and the repeats take the plain path. These are the states
// already looked up this run; a shader with more of them than fit leaves the
// rest uncached rather than growing the record.
#define GPU_MTL_ARCHIVE_KEY_SLOTS 16

// Everything a render pipeline is built from besides the shader functions:
// the render state without its depth-stencil half, and the pass formats.
typedef struct gpu_mtl_pipeline_key {
    gpu_v2_state_desc state;
    MTLPixelFormat colors[4];
    MTLPixelFormat depth;
    MTLPixelFormat stencil;
    u32 sample_count;
} gpu_mtl_pipeline_key;

typedef struct gpu_mtl_pso_entry {
    gpu_mtl_pipeline_key key;
    id<MTLRenderPipelineState> pso;
} gpu_mtl_pso_entry;

typedef const char *(*gpu_mtl_cache_path_fn)(const char *name, u64 hash);
typedef int (*gpu_mtl_cache_adopt_fn)(const char *name, u64 hash, const char *path);

static struct {
    gpu_mtl_cache_path_fn path;
    gpu_mtl_cache_adopt_fn adopt;
    char dir[1024];
    char last_path[1280];
    bool has_builtin;
    bool resolved;
} _mtl_cache;

static const char *mtl_builtin_cache_path(const char *name, u64 hash) {
    if (!_mtl_cache.has_builtin || !name || !name[0]) return NULL;
    char clean[GPU_MTL_CACHE_NAME_CAPACITY];
    size_t j = 0;
    for (size_t i = 0; name[i] && j + 1 < sizeof(clean); i++) {
        char c = name[i];
        bool ok = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                  (c >= '0' && c <= '9') || c == '_' || c == '-';
        clean[j++] = ok ? c : '_';
    }
    clean[j] = '\0';
    int n = snprintf(_mtl_cache.last_path, sizeof(_mtl_cache.last_path),
                     "%s/%s_%016llx.metallib", _mtl_cache.dir, clean, (unsigned long long)hash);
    if (n <= 0 || (size_t)n >= sizeof(_mtl_cache.last_path)) return NULL;
    return _mtl_cache.last_path;
}

static int mtl_builtin_cache_adopt(const char *name, u64 hash, const char *path) {
    const char *target = mtl_builtin_cache_path(name, hash);
    if (!target || !path || !path[0]) return 0;
    if (rename(path, target) != 0) {
        unlink(path);
        return 0;
    }
    return 1;
}

static bool mtl_cache_available(void) {
#if TARGET_OS_SIMULATOR
    // Simulator's Metal device has no target architecture for binary archive
    // serialization. The loader can assert instead of returning an NSError.
    return false;
#endif
    if (!_mtl_cache.resolved) {
        _mtl_cache.resolved = true;
        const char *disabled = getenv("NS_SHADER_CACHE");
        if (disabled && disabled[0] == '0' && disabled[1] == '\0') {
            return false;
        }
        _mtl_cache.path = (gpu_mtl_cache_path_fn)dlsym(RTLD_DEFAULT, "storage_cache_path");
        _mtl_cache.adopt = (gpu_mtl_cache_adopt_fn)dlsym(RTLD_DEFAULT, "storage_cache_adopt");
        if (!_mtl_cache.path || !_mtl_cache.adopt) {
            const char *override = getenv("NS_SHADER_CACHE_DIR");
            const char *home = getenv("HOME");
            int n = 0;
            if (override && override[0]) {
                n = snprintf(_mtl_cache.dir, sizeof(_mtl_cache.dir), "%s", override);
            } else if (home && home[0]) {
                n = snprintf(_mtl_cache.dir, sizeof(_mtl_cache.dir), "%s/Library/Caches/ns/metal", home);
            }
            if (n > 0 && (size_t)n < sizeof(_mtl_cache.dir)) {
                NSString *dir_str = [NSString stringWithUTF8String:_mtl_cache.dir];
                if (dir_str && [[NSFileManager defaultManager] createDirectoryAtPath:dir_str
                                                         withIntermediateDirectories:YES
                                                                          attributes:nil
                                                                               error:nil]) {
                    _mtl_cache.has_builtin = true;
                    _mtl_cache.path = mtl_builtin_cache_path;
                    _mtl_cache.adopt = mtl_builtin_cache_adopt;
                }
            }
        }
    }
    return _mtl_cache.path && _mtl_cache.adopt;
}

static pthread_mutex_t _mtl_pso_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_mutex_t _mtl_cache_path_lock = PTHREAD_MUTEX_INITIALIZER;
static dispatch_queue_t _mtl_cache_queue = nil;

static dispatch_queue_t mtl_cache_queue(void) {
    static dispatch_once_t once;
    dispatch_once(&once, ^{
        dispatch_queue_attr_t attr = dispatch_queue_attr_make_with_qos_class(DISPATCH_QUEUE_SERIAL, QOS_CLASS_UTILITY, 0);
        _mtl_cache_queue = dispatch_queue_create("ns.gpu.metal.archive", attr);
    });
    return _mtl_cache_queue;
}

static NSString *mtl_cache_copy_path(const char *name, u64 hash) {
    if (!name || !name[0] || !mtl_cache_available()) return nil;
    pthread_mutex_lock(&_mtl_cache_path_lock);
    const char *path = _mtl_cache.path(name, hash);
    NSString *copy = (path && path[0]) ? [NSString stringWithUTF8String:path] : nil;
    pthread_mutex_unlock(&_mtl_cache_path_lock);
    return copy;
}

static void mtl_cache_write_archive(id<MTLBinaryArchive> archive, NSString *target_path,
                                    NSString *cache_name, u64 cache_hash, bool has_builtin) {
    if (!archive || !target_path) return;
    // The archive queue is serial within one process. Other processes can
    // compile the same shader concurrently and must never unlink our writer.
    NSString *scratch = [target_path stringByAppendingFormat:@".%d.part", getpid()];
    if (!scratch) return;
    [[NSFileManager defaultManager] removeItemAtPath:scratch error:nil];
    NSError *error = nil;
    if (![archive serializeToURL:[NSURL fileURLWithPath:scratch] error:&error]) {
        [[NSFileManager defaultManager] removeItemAtPath:scratch error:nil];
        return;
    }
    if (has_builtin) {
        if (rename([scratch UTF8String], [target_path UTF8String]) != 0) {
            unlink([scratch UTF8String]);
        }
    } else if (cache_name) {
        pthread_mutex_lock(&_mtl_cache_path_lock);
        _mtl_cache.adopt([cache_name UTF8String], cache_hash, [scratch UTF8String]);
        pthread_mutex_unlock(&_mtl_cache_path_lock);
    }
}

static void mtl_shader_cache_store_render_async(id<MTLBinaryArchive> archive,
                                                  const char *cache_name, u64 cache_hash,
                                                  MTLRenderPipelineDescriptor *desc) {
    if (!archive || !cache_name || !cache_name[0] || !desc) return;
    NSString *target_path = mtl_cache_copy_path(cache_name, cache_hash);
    if (!target_path) return;
    bool has_builtin = _mtl_cache.has_builtin;
    NSString *name_copy = [NSString stringWithUTF8String:cache_name];
    MTLRenderPipelineDescriptor *desc_copy = [desc copy];
#ifndef ENABLE_ARC
    [archive retain];
    [target_path retain];
    [name_copy retain];
#endif
    dispatch_async(mtl_cache_queue(), ^{
        if ([archive addRenderPipelineFunctionsWithDescriptor:desc_copy error:nil]) {
            mtl_cache_write_archive(archive, target_path, name_copy, cache_hash, has_builtin);
        }
#ifndef ENABLE_ARC
        [desc_copy release];
        [name_copy release];
        [target_path release];
        [archive release];
#endif
    });
}

static void mtl_shader_cache_store_compute_async(id<MTLBinaryArchive> archive,
                                                   const char *cache_name, u64 cache_hash,
                                                   MTLComputePipelineDescriptor *desc) {
    if (!archive || !cache_name || !cache_name[0] || !desc) return;
    NSString *target_path = mtl_cache_copy_path(cache_name, cache_hash);
    if (!target_path) return;
    bool has_builtin = _mtl_cache.has_builtin;
    NSString *name_copy = [NSString stringWithUTF8String:cache_name];
    MTLComputePipelineDescriptor *desc_copy = [desc copy];
#ifndef ENABLE_ARC
    [archive retain];
    [target_path retain];
    [name_copy retain];
#endif
    dispatch_async(mtl_cache_queue(), ^{
        if ([archive addComputePipelineFunctionsWithDescriptor:desc_copy error:nil]) {
            mtl_cache_write_archive(archive, target_path, name_copy, cache_hash, has_builtin);
        }
#ifndef ENABLE_ARC
        [desc_copy release];
        [name_copy release];
        [target_path release];
        [archive release];
#endif
    });
}

typedef struct gpu_frame_debug {
    u32 stride, length;
    u8 *map;
} gpu_frame_debug;

typedef struct gpu_shader_mtl {
    id<MTLLibrary> vertex_lib;
    id<MTLLibrary> fragment_lib;
    id<MTLFunction> vertex_func;
    id<MTLFunction> fragment_func;
    id<MTLLibrary> compute_lib;
    id<MTLFunction> compute_func;
    id<MTLComputePipelineState> compute_pso;
    gpu_mtl_pso_entry v2_psos[GPU_MTL_PSO_SLOTS];
    u32 v2_pso_count;
    u32 v2_pso_next; // the slot replaced once all are taken
    u32 generation;  // incremented on destroy so async PSO callbacks detect slot reuse
    // Compiled-pipeline cache: `archive` holds every pipeline this shader has
    // been drawn with, `cache_name`/`cache_hash` address its storage entry.
    id<MTLBinaryArchive> archive;
    char cache_name[GPU_MTL_CACHE_NAME_CAPACITY];
    u64 cache_hash;
    gpu_mtl_pipeline_key archive_keys[GPU_MTL_ARCHIVE_KEY_SLOTS];
    u32 archive_key_count;
    bool fixed_workgroup;
    bool uses_root;
    bool records_vertices;
    bool frame_discard, frame_depth_output;
    gpu_frame_debug debug_vs, debug_fs, debug_cs;
    bool uses_read_texture;
    bool uses_write_texture;
    bool uses_write_texture_secondary;
    bool uses_texture_map;
    bool uses_mask_map;
    bool uses_texture_table;
    bool uses_shadow_map;
} gpu_shader_mtl;

typedef struct gpu_texture_mtl {
    id<MTLTexture> texture;
    NSUInteger width, height, depth;
    gpu_pixel_format format;
    gpu_texture_type type;
    MTLResourceOptions resource_options;
    bool transient_render_target;
    u32 sample_count;
} gpu_texture_mtl;

typedef struct gpu_sampler_mtl {
    id<MTLSamplerState> sampler;
    gpu_filter min_filter, mag_filter, mip_filter;
    gpu_wrap wrap_u, wrap_v, wrap_w;
} gpu_sampler_mtl;

typedef struct gpu_swapchain_mtl {
    int width, height, sample_count;
    gpu_pixel_format color_format;
    gpu_pixel_format depth_stencil_format;
    id<MTLTexture> color_texture;
    id<MTLTexture> depth_stencil_texture;
} gpu_swapchain_mtl;

#define GPU_MTL_DSO_CACHE_SIZE 64

typedef struct gpu_mtl_dso_entry {
    i32 depth_compare;
    i32 depth_write;
    i32 stencil_compare;
    i32 stencil_pass_op;
    id<MTLDepthStencilState> dso;
} gpu_mtl_dso_entry;

typedef struct gpu_device_mtl {
    id<MTLDevice> device;
} gpu_device_mtl;

typedef struct gpu_state_mtl {
    bool valid;
    int frame_index;
    id<MTLBuffer> mesh_sink;
    u64 mesh_bytes;
    u64 debug_bytes;
    u32 frame_draw;
    u32 frame_dispatch;
    u64 compute_debug_bytes;
    bool frame_instrumented;
    // NS Frame v1 raster state, appended after the bounded vertex records.
    u32 frame_raster[28];
    gpu_device_mtl device;
    view *owner_view;
    MTKView *view;
    dispatch_semaphore_t semaphore;

    gpu_swapchain_mtl swapchain;

    id<MTLCommandQueue> cmd_queue;
    id<MTLCommandBuffer> cmd_buffer;
    id<MTLRenderCommandEncoder> cmd_encoder;
    id<MTLBlitCommandEncoder> blit_encoder;
    id<CAMetalDrawable> cur_drawable;
    // A CAMetalLayer drawable may be read and presented once. The host frame
    // owns that single acquire/present pair, so a mid-frame gpu_commit() cannot
    // hand the drawable back a second time.
    bool drawable_presented;
    bool separate_outputs;
    id<MTLCaptureScope> capture_scope;
    CVMetalTextureCacheRef pixel_buffer_cache;
    
    gpu_shader_mtl shaders[GPU_RESOURCE_POOL_SIZE];
    gpu_texture_mtl textures[GPU_RESOURCE_POOL_SIZE];
    gpu_sampler_mtl samplers[GPU_RESOURCE_POOL_SIZE];
    
    u32 shader_count;
    u32 texture_count;
    u32 sampler_count;
    u32 screen_pass_count;
    id<MTLBuffer> v2_memory[GPU_RESOURCE_POOL_SIZE];
    u64 v2_memory_size[GPU_RESOURCE_POOL_SIZE];
    u32 v2_shader;
    gpu_v2_state_desc v2_render_state;
    id<MTLBuffer> v2_root_buffer;
    u64 v2_root_offset;
    id<MTLBuffer> *v2_storage_buffers;
    u64 *v2_storage_offsets;
    u32 v2_storage_slot_count;
    // gpu_set_texture_table, bound at GPU_MTL_TEXTURE_TABLE_BASE: exactly
    // v2_texture_table_count entries, as many as the shader declares.
    u32 v2_texture_table[GPU_TEXTURE_TABLE_SIZE];
    u32 v2_texture_table_count;
    MTLPixelFormat v2_pass_colors[4];
    MTLPixelFormat v2_pass_depth;
    MTLPixelFormat v2_pass_stencil;
    u32 v2_pass_sample_count;
    // A screen pass always carries the screen depth plane (one pipeline
    // format for every screen pass); only a depth screen pass tests it.
    bool v2_pass_depth_test;
    u32 v2_stencil_ref;
    // The screen pass's depth-stencil buffer, sized to the drawable on demand,
    // and whether this frame's depth has been cleared yet.
    id<MTLTexture> screen_depth_stencil;
    bool screen_depth_cleared;
    // Depth-stencil states are independent of the pipeline, so they are
    // shared across shaders and switching stencil modes never rebuilds a PSO.
    gpu_mtl_dso_entry dso_cache[GPU_MTL_DSO_CACHE_SIZE];
    u32 dso_count;

} gpu_state_mtl;

static gpu_state_mtl _state = {0};
static id<MTLTexture> immersive_color;
static id<MTLTexture> immersive_depth;
static bool immersive_frame;
static u32 immersive_slice;
static const gpu_v2_ops _mtl_v2_ops;
static i32 _hud_mode = 0;
static void mtl_v2_fx_destroy_all(void);
#if TARGET_OS_OSX && __has_include(<MetalFX/MetalFX.h>)
static void mtl_temporal_prewarm(id<MTLDevice> device);
#endif
static void mtl_v2_ensure_frame(void);
static void mtl_v2_label_encoder(id<MTLCommandEncoder> encoder, const char *label);

static bool gpu_mtl_hud_env_disabled(void) {
    const char *env = getenv("MTL_HUD_ENABLED");
    return env != NULL && strcmp(env, "0") == 0;
}

static bool gpu_mtl_hud_env_enabled(void) {
    const char *env = getenv("MTL_HUD_ENABLED");
    return env != NULL && env[0] != '\0' && strcmp(env, "0") != 0;
}

#if TARGET_OS_OSX
// Apple's libMTLHud on recent macOS builds has two startup bugs:
// 1. HUDMTLLayerTracking._initCommon calls _bridgeMetrics, and
//    HUDInitLayerTracking immediately calls setIsMainLayer:YES which calls
//    _bridgeMetrics a second time on the same tracker, logging three
//    "[libMTLHud] Metric ... already exist" messages via NSLog.
// 2. libMTLHud builds AppKit menu-bar items with NSEventModifierFlagFunction,
//    which AppKit warns is only supported for system-provided menu items.
//    MTL_HUD_DISABLE_MENU_BAR=1 skips that menu (the Cocoa backend has no
//    menu bar).
static void (*_hud_orig_bridge_metrics)(id, SEL) = NULL;
static char _hud_bridged_assoc_key = 0;

static void gpu_mtl_hud_bridge_metrics(id self, SEL _cmd) {
    if (objc_getAssociatedObject(self, &_hud_bridged_assoc_key) != nil) {
        return;
    }
    objc_setAssociatedObject(self, &_hud_bridged_assoc_key, self, OBJC_ASSOCIATION_ASSIGN);
    void (*orig)(id, SEL) = __atomic_load_n(&_hud_orig_bridge_metrics, __ATOMIC_ACQUIRE);
    if (orig != NULL) {
        orig(self, _cmd);
    }
}

static void gpu_mtl_hud_patch_if_loaded(void) {
    if (__atomic_load_n(&_hud_orig_bridge_metrics, __ATOMIC_ACQUIRE) != NULL) return;
    Class cls = objc_getClass("HUDMTLLayerTracking");
    if (cls == Nil) return;
    static dispatch_once_t once;
    dispatch_once(&once, ^{
        SEL sel = sel_registerName("_bridgeMetrics");
        Method method = class_getInstanceMethod(cls, sel);
        if (method != NULL) {
            const char *enc = method_getTypeEncoding(method);
            if (enc != NULL && enc[0] == 'v') {
                IMP orig = method_getImplementation(method);
                if (orig != NULL && orig != (IMP)gpu_mtl_hud_bridge_metrics) {
                    __atomic_store_n(&_hud_orig_bridge_metrics, (void (*)(id, SEL))orig, __ATOMIC_RELEASE);
                    method_setImplementation(method, (IMP)gpu_mtl_hud_bridge_metrics);
                }
            }
        }
    });
}

static void gpu_mtl_hud_on_add_image(const struct mach_header *mh, intptr_t vmaddr_slide) {
    (void)mh;
    (void)vmaddr_slide;
    gpu_mtl_hud_patch_if_loaded();
}

static void gpu_mtl_install_hud_fixes(void) {
    static dispatch_once_t once;
    dispatch_once(&once, ^{
        _dyld_register_func_for_add_image(gpu_mtl_hud_on_add_image);
    });
}
#endif

static void gpu_mtl_apply_hud(MTKView *view) {
#if TARGET_OS_OSX
    if ((_hud_mode > 0 && !gpu_mtl_hud_env_disabled()) || gpu_mtl_hud_env_enabled()) {
        setenv("MTL_HUD_DISABLE_MENU_BAR", "1", 0);
        gpu_mtl_install_hud_fixes();
    }
#endif
    if (view == nil || _hud_mode == 0) return;
    CAMetalLayer *layer = (CAMetalLayer *)[view layer];
    if (layer == nil) return;
    if (@available(macOS 13.0, iOS 16.0, tvOS 16.0, *)) {
        if (_hud_mode > 0 && !gpu_mtl_hud_env_disabled()) {
            layer.developerHUDProperties = @{ @"mode": @"default", @"alignment": @"topright" };
        } else {
            layer.developerHUDProperties = @{ @"mode": @"disabled" };
        }
    }
}

static void gpu_mtl_configure_view(MTKView *view, id<MTLDevice> device) {
    if (view == nil) return;
    [view setDevice:device];
    // Screen depth/stencil belongs to the explicit GPU passes, not MTKView.
    [view setDepthStencilPixelFormat:MTLPixelFormatInvalid];

    CAMetalLayer *layer = (CAMetalLayer *)[view layer];
    [layer setMaximumDrawableCount:GPU_SWAP_BUFFER_COUNT];
#if TARGET_OS_OSX
    [layer setDisplaySyncEnabled:GPU_PRESENT_SYNC_INTERVAL != 0];
#endif
    gpu_mtl_apply_hud(view);
}

static NSURL *gpu_mtl_capture_output_url(void) {
    NSString *cwd = [[NSFileManager defaultManager] currentDirectoryPath];
#if TARGET_OS_OSX
    // NS Frame supplies a writable directory outside the target's app bundle.
    // Keep standalone F12 captures in the existing working directory.
    const char *capture_dir = getenv("NS_FRAME_CAPTURE_DIR");
    if (capture_dir && capture_dir[0] == '/') {
        NSString *path = [NSString stringWithUTF8String:capture_dir];
        if (path) cwd = path;
    }
#elif TARGET_OS_IOS && !TARGET_OS_MACCATALYST
    // A generated iOS app runs inside its read-only bundle. Keep four-finger
    // captures in the app container so the developer can retrieve the package.
    NSURL *documents = [NSFileManager.defaultManager URLsForDirectory:NSDocumentDirectory
                                                            inDomains:NSUserDomainMask].firstObject;
    NSURL *directory = [documents URLByAppendingPathComponent:@"NSFrame" isDirectory:YES];
    NSError *failure = nil;
    if (!directory || ![NSFileManager.defaultManager createDirectoryAtURL:directory
                                    withIntermediateDirectories:YES attributes:nil error:&failure]) {
        NSLog(@"Metal capture directory unavailable: %@", failure);
        return nil;
    }
    cwd = directory.path;
#endif
    NSDateFormatter *formatter = [[NSDateFormatter alloc] init];
    [formatter setDateFormat: @"yyyyMMdd-HHmmss"];
    NSString *stamp = [formatter stringFromDate: [NSDate date]];
    NSString *name = [NSString stringWithFormat: @"metal-frame-%@-%04d.gputrace", stamp, _state.frame_index];
#if TARGET_OS_IOS && !TARGET_OS_MACCATALYST
#if TARGET_OS_SIMULATOR
    name = [@"simulator-" stringByAppendingString:name];
#else
    name = [@"ios-" stringByAppendingString:name];
#endif
#endif
    NSString *path = [cwd stringByAppendingPathComponent: name];
#ifndef ENABLE_ARC
    [formatter release];
#endif
    return [NSURL fileURLWithPath: path];
}

static BOOL gpu_mtl_capture_start(MTLCaptureDestination destination, NSURL *output_url, NSError **error) {
    MTLCaptureManager *mgr = [MTLCaptureManager sharedCaptureManager];
    MTLCaptureDescriptor *desc = [MTLCaptureDescriptor new];
    desc.captureObject = _state.capture_scope != nil ? (id)_state.capture_scope : (id)_state.cmd_queue;
    desc.destination = destination;
    if (destination == MTLCaptureDestinationGPUTraceDocument) {
        desc.outputURL = output_url;
    }

    BOOL ok = [mgr startCaptureWithDescriptor: desc error: error];
#ifndef ENABLE_ARC
    [desc release];
#endif
    return ok;
}

// A capture may span several commits. Keep samples private to that capture
// and resolve them only after the last submission, never between passes.
enum { MTL_FRAME_SAMPLES = 4096 };
static MTLCounterSampleBufferDescriptor *frame_sample_desc API_AVAILABLE(macos(11.0), ios(14.0));
static NSMutableArray<id<MTLCounterSampleBuffer>> *frame_pages API_AVAILABLE(macos(11.0), ios(14.0));
static NSMutableArray<id<MTLCommandBuffer>> *frame_buffers;
static NSMutableArray<NSString *> *frame_paths;
static NSString *frame_timing_path;
static MTLTimestamp frame_cpu_start, frame_gpu_start;
static NSMutableArray<NSNumber *> *frame_encoder_counts;
static NSMutableIndexSet *frame_fx_buffers;
static NSMutableArray<NSString *> *frame_labels;
#if TARGET_OS_OSX
static int live_fd = -1;
static double live_next;
static dispatch_group_t live_gpu, live_work;
static id<MTLCounterSampleBuffer> live_page API_AVAILABLE(macos(11.0));
#endif

// Apple GPUs can limit each counter buffer to 32 KiB. Use additional
// buffers as needed without changing encoder ordinals or submitting work.
static BOOL mtl_timing_page(void) API_AVAILABLE(macos(11.0), ios(14.0)) {
    NSError *error = nil;
    id<MTLCounterSampleBuffer> page = [_state.device.device newCounterSampleBufferWithDescriptor:frame_sample_desc error:&error];
    if (!page) {
        NSLog(@"NS Frame timestamps unavailable: %@", error);
        return NO;
    }
    if (!frame_pages) frame_pages = [NSMutableArray new];
    [frame_pages addObject:page];
#ifndef ENABLE_ARC
    [page release];
#endif
    return YES;
}

static MTLCounterSampleBufferDescriptor *mtl_timing_descriptor(id<MTLDevice> device)
        API_AVAILABLE(macos(11.0), ios(14.0)) {
    if (![device supportsCounterSampling:MTLCounterSamplingPointAtStageBoundary]) return nil;
    for (id<MTLCounterSet> set in device.counterSets) {
        if (![set.name isEqualToString:MTLCommonCounterSetTimestamp]) continue;
        MTLCounterSampleBufferDescriptor *desc = [MTLCounterSampleBufferDescriptor new];
        desc.counterSet = set;
        desc.sampleCount = MTL_FRAME_SAMPLES;
        desc.storageMode = MTLStorageModeShared;
        desc.label = @"NS Frame pass timestamps";
        return desc;
    }
    return nil;
}

static void mtl_timing_start(NSURL *url) {
    if (@available(macOS 11.0, iOS 14.0, *)) {
        id<MTLDevice> device = _state.device.device;
#if TARGET_OS_OSX
        if (!url && live_page) {
            frame_pages = [[NSMutableArray alloc] initWithObjects:live_page, nil];
        }
#endif
        if (!frame_pages) {
            frame_sample_desc = mtl_timing_descriptor(device);
            if (!frame_sample_desc) return;
            if (!mtl_timing_page()) {
#ifndef ENABLE_ARC
                [frame_sample_desc release];
#endif
                frame_sample_desc = nil;
                return;
            }
        }
        if (url) {
            frame_timing_path = [[url.path stringByAppendingPathExtension:@"nstiming"] copy];
            frame_fx_buffers = [NSMutableIndexSet new];
        } else {
            frame_labels = [NSMutableArray new];
        }
        frame_buffers = [NSMutableArray new];
        frame_paths = [NSMutableArray new];
        frame_encoder_counts = [NSMutableArray new];
        [device sampleTimestamps:&frame_cpu_start gpuTimestamp:&frame_gpu_start];
    }
}

static id<MTLCommandBuffer> mtl_frame_buffer(void) {
    id<MTLCommandBuffer> buffer = [_state.cmd_queue commandBuffer];
    if (frame_buffers && buffer) {
        [frame_buffers addObject:buffer];
        [frame_encoder_counts addObject:@0];
#if TARGET_OS_OSX
        if (frame_labels) {
            dispatch_group_enter(live_gpu);
            [buffer addCompletedHandler:^(id<MTLCommandBuffer> _) { dispatch_group_leave(live_gpu); }];
        }
#endif
    }
    return buffer;
}

// Paths use the same command buffer and encoder ordinals as gpudebug.
// Reserve four samples per encoder, including two unused slots for non-render passes.
static NSUInteger mtl_timing_slot(id<MTLCommandBuffer> buffer, NSString *kind) API_AVAILABLE(macos(11.0), ios(14.0)) {
    NSUInteger cb = [frame_buffers indexOfObjectIdenticalTo:buffer];
    if (cb == NSNotFound) return NSNotFound;
    NSUInteger ordinal = frame_encoder_counts[cb].unsignedIntegerValue;
    frame_encoder_counts[cb] = @(ordinal + 1);
    NSUInteger base = frame_paths.count * 4;
    if (base == frame_pages.count * MTL_FRAME_SAMPLES) {
        if (!frame_sample_desc) frame_sample_desc = mtl_timing_descriptor(_state.device.device);
        if (!frame_sample_desc || !mtl_timing_page()) return NSNotFound;
    }
    [frame_paths addObject:[NSString stringWithFormat:@"/commands/cb%lu/%@%lu",
        (unsigned long)cb, kind, (unsigned long)ordinal]];
    if (frame_labels) [frame_labels addObject:kind];
    return base % MTL_FRAME_SAMPLES;
}

static void mtl_time_render(MTLRenderPassDescriptor *desc) {
    if (@available(macOS 11.0, iOS 14.0, *)) {
        NSUInteger base = mtl_timing_slot(_state.cmd_buffer, @"re");
        if (base == NSNotFound) return;
        MTLRenderPassSampleBufferAttachmentDescriptor *a = desc.sampleBufferAttachments[0];
        a.sampleBuffer = frame_pages.lastObject;
        a.startOfVertexSampleIndex = base;
        a.endOfVertexSampleIndex = base + 1;
        a.startOfFragmentSampleIndex = base + 2;
        a.endOfFragmentSampleIndex = base + 3;
    }
}

static id<MTLComputeCommandEncoder> mtl_compute_encoder(void) {
    if (@available(macOS 11.0, iOS 14.0, *)) {
        if (frame_pages) {
            NSUInteger base = mtl_timing_slot(_state.cmd_buffer, @"ce");
            if (base != NSNotFound) {
                MTLComputePassDescriptor *desc = [MTLComputePassDescriptor computePassDescriptor];
                MTLComputePassSampleBufferAttachmentDescriptor *a = desc.sampleBufferAttachments[0];
                a.sampleBuffer = frame_pages.lastObject;
                a.startOfEncoderSampleIndex = base;
                a.endOfEncoderSampleIndex = base + 1;
                return [_state.cmd_buffer computeCommandEncoderWithDescriptor:desc];
            }
        }
    }
    return [_state.cmd_buffer computeCommandEncoder];
}

static id<MTLBlitCommandEncoder> mtl_blit_encoder(id<MTLCommandBuffer> buffer) {
    if (@available(macOS 11.0, iOS 14.0, *)) {
        if (frame_pages) {
            NSUInteger base = mtl_timing_slot(buffer, @"be");
            if (base != NSNotFound) {
                MTLBlitPassDescriptor *desc = [MTLBlitPassDescriptor blitPassDescriptor];
                MTLBlitPassSampleBufferAttachmentDescriptor *a = desc.sampleBufferAttachments[0];
                a.sampleBuffer = frame_pages.lastObject;
                a.startOfEncoderSampleIndex = base;
                a.endOfEncoderSampleIndex = base + 1;
                return [buffer blitCommandEncoderWithDescriptor:desc];
            }
        }
    }
    return [buffer blitCommandEncoder];
}

static NSMutableDictionary *mtl_resolve_times(NSArray<NSString *> *paths,
        NSArray<id<MTLCounterSampleBuffer>> *pages, MTLTimestamp origin,
        MTLTimestamp gpu, double ns_per_tick) API_AVAILABLE(macos(11.0), ios(14.0)) {
    NSData *data = nil;
    NSMutableDictionary *times = [NSMutableDictionary dictionary];
    for (NSUInteger i = 0; i < paths.count; ++i) {
        NSUInteger offset = i * 4 % MTL_FRAME_SAMPLES;
        if (!offset) {
            NSUInteger count = MIN((paths.count - i) * 4, MTL_FRAME_SAMPLES);
            id<MTLCounterSampleBuffer> page = pages[i * 4 / MTL_FRAME_SAMPLES];
            data = [page resolveCounterRange:NSMakeRange(0, count)];
            if (data.length != count * sizeof(MTLCounterResultTimestamp)) data = nil;
        }
        if (!data) continue;
        const MTLCounterResultTimestamp *samples = data.bytes;
        NSString *path = paths[i];
        if ([path.lastPathComponent hasPrefix:@"fx"]) continue;
        NSUInteger stages = [path.lastPathComponent hasPrefix:@"re"] ? 2 : 1;
        NSMutableArray *values = [NSMutableArray array];
        for (NSUInteger j = 0; j < stages; ++j) {
            NSUInteger base = offset + j * 2;
            uint64_t a = samples[base].timestamp, b = samples[base + 1].timestamp;
            if (a == 0 || a == MTLCounterErrorValue || b == MTLCounterErrorValue ||
                a < origin || b <= a || b > gpu) {
                [values addObjectsFromArray:@[@0, @0]];
            } else {
                [values addObject:@(llround((a - origin) * ns_per_tick))];
                [values addObject:@(llround((b - origin) * ns_per_tick))];
            }
        }
        times[path] = values;
    }
    return times;
}

static void mtl_timing_save(void) {
    if (@available(macOS 11.0, iOS 14.0, *)) {
        if (!frame_paths.count && !frame_fx_buffers.count) return;
        for (id<MTLCommandBuffer> buffer in frame_buffers) {
            [buffer waitUntilCompleted];
            if (buffer.status != MTLCommandBufferStatusCompleted) return;
        }
        MTLTimestamp cpu, gpu;
        [_state.device.device sampleTimestamps:&cpu gpuTimestamp:&gpu];
        if (cpu <= frame_cpu_start || gpu <= frame_gpu_start) return;
        double ns_per_tick = (double)(cpu - frame_cpu_start) / (double)(gpu - frame_gpu_start);
        NSMutableDictionary *times = mtl_resolve_times(frame_paths, frame_pages, frame_gpu_start, gpu, ns_per_tick);
        [frame_fx_buffers enumerateIndexesUsingBlock:^(NSUInteger i, BOOL *stop) {
            (void)stop;
            id<MTLCommandBuffer> buffer = frame_buffers[i];
            double a = buffer.GPUStartTime * 1e9 - frame_cpu_start;
            double b = buffer.GPUEndTime * 1e9 - frame_cpu_start;
            if (a < 0 || b <= a || b > cpu - frame_cpu_start) return;
            NSString *path = [NSString stringWithFormat:@"/commands/cb%lu/grp0", (unsigned long)i];
            times[path] = @[@(llround(a)), @(llround(b))];
        }];
        NSData *json = [NSJSONSerialization dataWithJSONObject:@{@"version":@1, @"ns":times} options:0 error:nil];
        if (![json writeToFile:frame_timing_path atomically:YES]) NSLog(@"NS Frame could not save pass timings");
    }
}

static void mtl_timing_clear(void) API_AVAILABLE(macos(11.0), ios(14.0)) {
    if (!frame_pages) return;
#ifndef ENABLE_ARC
    [frame_labels release];
    [frame_pages release];
    [frame_sample_desc release];
    [frame_encoder_counts release];
    [frame_buffers release];
    [frame_paths release];
    [frame_timing_path release];
    [frame_fx_buffers release];
#endif
    frame_labels = nil;
    frame_sample_desc = nil;
    frame_pages = nil;
    frame_encoder_counts = nil;
    frame_buffers = nil;
    frame_paths = nil;
    frame_timing_path = nil;
    frame_fx_buffers = nil;
}

#if TARGET_OS_OSX
// The viewer supplies an ephemeral loopback port only to its live child.
// A single outstanding sample bounds memory even if the GPU or reader stalls.
static void mtl_live_connect(void) {
    const char *value = getenv("NS_GPU_LIVE_PORT");
    if (!value || !*value) return;
    char *end = NULL;
    long port = strtol(value, &end, 10);
    if (*end || port <= 0 || port > 65535) return;
    struct sockaddr_in address = {
        .sin_len = sizeof(address), .sin_family = AF_INET,
        .sin_addr.s_addr = htonl(INADDR_LOOPBACK), .sin_port = htons((uint16_t)port)
    };
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) return;
    int yes = 1;
    if (setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &yes, sizeof(yes)) ||
        connect(fd, (struct sockaddr *)&address, sizeof(address))) {
        close(fd);
        return;
    }
    fcntl(fd, F_SETFD, FD_CLOEXEC);
    live_fd = fd;
    live_next = 0;
    live_gpu = dispatch_group_create();
    live_work = dispatch_group_create();
}

static void mtl_live_disconnect(void) {
    if (live_fd >= 0) close(live_fd);
    live_fd = -1;
}

static void mtl_live_stop(void) {
    if (!live_work) return;
    dispatch_group_wait(live_work, DISPATCH_TIME_FOREVER);
    mtl_live_disconnect();
    if (@available(macOS 11.0, *)) {
#ifndef ENABLE_ARC
        [live_page release];
#endif
        live_page = nil;
    }
#ifndef ENABLE_ARC
    dispatch_release(live_gpu);
    dispatch_release(live_work);
#endif
    live_gpu = live_work = nil;
}

static void mtl_live_begin(void) API_AVAILABLE(macos(11.0)) {
    if (_state.cmd_buffer || (_state.owner_view && (_state.owner_view->capture_required ||
        _state.owner_view->capture_started))) return;
    double now = CACurrentMediaTime();
    if (now < live_next || dispatch_group_wait(live_work, DISPATCH_TIME_NOW)) return;
    if (live_fd < 0) {
        mtl_live_stop();
        return;
    }
    live_next = now + 0.1;
    mtl_timing_start(nil);
    if (!frame_pages) {
        NSLog(@"NS Frame live: stage timestamps are not supported");
        mtl_live_disconnect();
        return;
    }
    if (!live_page) {
        live_page = frame_pages.firstObject;
#ifndef ENABLE_ARC
        [live_page retain];
#endif
    }
}

static void mtl_live_submit(void) API_AVAILABLE(macos(11.0)) {
    // Retain only this sample's objects in the block. The render thread can
    // immediately encode the next frame or start a separate file capture.
    NSArray *buffers = frame_buffers, *pages = frame_pages;
    NSArray *paths = frame_paths, *labels = frame_labels;
    MTLTimestamp cpu0 = frame_cpu_start, gpu0 = frame_gpu_start;
    NSUInteger number = _state.frame_index;
    id<MTLDevice> device = _state.device.device;
    dispatch_group_enter(live_work);
    dispatch_group_notify(live_gpu, dispatch_get_global_queue(QOS_CLASS_UTILITY, 0), ^{
        @autoreleasepool {
            MTLTimestamp cpu, gpu;
            [device sampleTimestamps:&cpu gpuTimestamp:&gpu];
            BOOL valid = paths.count && cpu > cpu0 && gpu > gpu0;
            for (id<MTLCommandBuffer> buffer in buffers) {
                if (buffer.status != MTLCommandBufferStatusCompleted) valid = NO;
            }
            if (valid) {
                double scale = (double)(cpu - cpu0) / (double)(gpu - gpu0);
                NSDictionary *times = mtl_resolve_times(paths, pages, gpu0, gpu, scale);
                NSDictionary *packet = @{@"version":@1, @"frame":@(number), @"paths":paths,
                                         @"labels":labels, @"ns":times};
                NSData *json = [NSJSONSerialization dataWithJSONObject:packet options:0 error:nil];
                if (json && (send(live_fd, json.bytes, json.length, MSG_DONTWAIT) != (ssize_t)json.length ||
                    send(live_fd, "\n", 1, MSG_DONTWAIT) != 1)) mtl_live_disconnect();
            }
        }
        dispatch_group_leave(live_work);
    });
    mtl_timing_clear();
}
#endif

static void gpu_mtl_capture_begin_if_requested(void) {
    view *owner = _state.owner_view;
    if (!owner || !owner->capture_required || owner->capture_started || frame_labels) {
        return;
    }

    owner->capture_required = false;

    MTLCaptureManager *mgr = [MTLCaptureManager sharedCaptureManager];
    if ([mgr isCapturing]) {
        NSLog(@"Metal GPU capture skipped: another capture is already running");
        return;
    }

    if (_state.capture_scope == nil && _state.cmd_queue != nil) {
        _state.capture_scope = [mgr newCaptureScopeWithCommandQueue: _state.cmd_queue];
        [_state.capture_scope setLabel: @"ns frame"];
    }

    NSURL *output_url = gpu_mtl_capture_output_url();
    BOOL file_supported = [mgr supportsDestination: MTLCaptureDestinationGPUTraceDocument];
    if (!file_supported) {
        NSLog(@"Metal GPU capture file destination reports unsupported; trying anyway: %@", [output_url path]);
    }

    NSError *error = nil;
    BOOL ok = output_url && gpu_mtl_capture_start(MTLCaptureDestinationGPUTraceDocument, output_url, &error);
    if (ok && !error) {
        if (_state.capture_scope != nil) [_state.capture_scope beginScope];
        owner->capture_started = true;
        mtl_timing_start(output_url);
        NSLog(@"Metal GPU capture started: %@", [output_url path]);
        return;
    }

    NSLog(@"Metal GPU trace document capture failed: %@", error);
    if (![mgr supportsDestination: MTLCaptureDestinationDeveloperTools]) {
        NSLog(@"Metal GPU capture failed: no supported fallback destination");
        return;
    }

    error = nil;
    ok = gpu_mtl_capture_start(MTLCaptureDestinationDeveloperTools, nil, &error);
    if (!ok || error) {
        NSLog(@"Metal GPU Developer Tools capture failed: %@", error);
        return;
    }

    if (_state.capture_scope != nil) [_state.capture_scope beginScope];
    owner->capture_started = true;
    NSLog(@"Metal GPU capture started in Developer Tools; this runtime cannot save a .gputrace file directly");
}

static void gpu_mtl_capture_end_if_started(void) {
    view *owner = _state.owner_view;
    if (!owner || !owner->capture_started) {
        return;
    }

    MTLCaptureManager *mgr = [MTLCaptureManager sharedCaptureManager];
    if (_state.capture_scope != nil) {
        [_state.capture_scope endScope];
    }
    if ([mgr isCapturing]) {
        [mgr stopCapture];
    }
    owner->capture_started = false;
    if (@available(macOS 11.0, iOS 14.0, *)) {
        mtl_timing_save();
        mtl_timing_clear();
    }
    NSLog(@"Metal GPU capture saved");
}

ns_bool gpu_request_device(view* v) {
    if (_state.valid && _state.device.device != nil &&
        (_state.owner_view == v ||
         (v && _state.owner_view && v->native_window &&
          v->native_window == _state.owner_view->native_window))) return true;
    _state.owner_view = v;
    _state.semaphore = dispatch_semaphore_create(GPU_SWAP_BUFFER_COUNT);
    if (v != NULL && v->gpu_device != NULL) {
        _state.device.device = (__bridge id<MTLDevice>)v->gpu_device;
    } else {
        _state.device.device = MTLCreateSystemDefaultDevice();
    }

    if (nil == _state.device.device) {
        _state.valid = false;
        return false;
    }

    if (v != NULL && v->native_window != NULL) {
#if TARGET_OS_OSX
        // Hosted apps run the Nanoscript VM on a worker so view_run() can
        // wait without blocking SwiftUI's main actor. Keep AppKit access on
        // the main thread even when GPU setup originates from that worker.
        void (^attach_view)(void) = ^{
            NSWindow *window = (__bridge NSWindow *)v->native_window;
            NSView *content_view = [window contentView];
            if ([content_view isKindOfClass: [MTKView class]]) {
                _state.view = (MTKView *)content_view;
                gpu_mtl_configure_view(_state.view, _state.device.device);
            }
        };
        if ([NSThread isMainThread]) attach_view();
        else dispatch_sync(dispatch_get_main_queue(), attach_view);
#else
        void (^attach_view)(void) = ^{
            _state.view = (__bridge MTKView *)v->native_window;
            gpu_mtl_configure_view(_state.view, _state.device.device);
        };
        if ([NSThread isMainThread]) attach_view();
        else dispatch_sync(dispatch_get_main_queue(), attach_view);
#endif
    }

    _state.valid = true;
    _state.cmd_queue = [_state.device.device newCommandQueue];
    _state.cmd_buffer = nil;
    _state.cmd_encoder = nil;
    _state.blit_encoder = nil;
    _state.cur_drawable = nil;
    _state.drawable_presented = false;
    _state.capture_scope = nil;
    _state.frame_index = 0;
#if TARGET_OS_OSX
    if (@available(macOS 11.0, *)) {
        if (v) mtl_live_connect();
    }
#endif
    
    _state.shader_count = 1;
    _state.texture_count = 1;
    _state.sampler_count = 1;
    _state.screen_pass_count = 0;
    _state.screen_depth_cleared = false;
    free(_state.v2_storage_buffers);
    free(_state.v2_storage_offsets);
    _state.v2_storage_slot_count = GPU_MTL_STORAGE_SLOT_COUNT;
    _state.v2_storage_buffers = calloc(_state.v2_storage_slot_count, sizeof(*_state.v2_storage_buffers));
    _state.v2_storage_offsets = calloc(_state.v2_storage_slot_count, sizeof(*_state.v2_storage_offsets));
    if (!_state.v2_storage_buffers || !_state.v2_storage_offsets) {
        free(_state.v2_storage_buffers);
        free(_state.v2_storage_offsets);
        _state.v2_storage_buffers = nil;
        _state.v2_storage_offsets = NULL;
        _state.v2_storage_slot_count = 0;
        _state.valid = false;
        return false;
    }
    gpu_v2_set_backend(&_mtl_v2_ops,
                       GPU_CAP_BINDLESS_TEXTURES | GPU_CAP_INDIRECT_DRAW | GPU_CAP_READBACK | GPU_CAP_NATIVE_F16,
                       _state.v2_storage_slot_count);
#if TARGET_OS_OSX && __has_include(<MetalFX/MetalFX.h>)
    if (v && v->native_window) mtl_temporal_prewarm(_state.device.device);
#endif
    return true;
}

void gpu_destroy_device() {
    if (!_state.valid) return;
#if TARGET_OS_OSX
    mtl_live_stop();
    gpu_metal_set_mirrors(NULL);
#endif
    // Stop new frames before draining the command buffer submitted by the
    // last draw. Its completion handler owns the outstanding semaphore
    // signal, so releasing the semaphore while that frame is still running
    // makes libdispatch trap during application shutdown.
    _state.valid = false;
    if (_state.semaphore != nil) {
        for (i32 i = 0; i < GPU_SWAP_BUFFER_COUNT; ++i) {
            dispatch_semaphore_wait(_state.semaphore, DISPATCH_TIME_FOREVER);
        }
        for (i32 i = 0; i < GPU_SWAP_BUFFER_COUNT; ++i) {
            dispatch_semaphore_signal(_state.semaphore);
        }
    }
    if (_mtl_cache_queue != nil) {
        dispatch_sync(_mtl_cache_queue, ^{});
    }
    mtl_v2_fx_destroy_all();
    if (_state.pixel_buffer_cache) CFRelease(_state.pixel_buffer_cache);
    gpu_v2_set_backend(NULL, 0, 0);
    for (u32 i = 0; i < _state.shader_count; ++i) {
        free(_state.shaders[i].debug_vs.map);
        free(_state.shaders[i].debug_fs.map);
        free(_state.shaders[i].debug_cs.map);
    }
    for (i32 i = 0; i < GPU_RESOURCE_POOL_SIZE; ++i) {
#ifndef ENABLE_ARC
        [_state.v2_memory[i] release];
#endif
        _state.v2_memory[i] = nil;
        _state.v2_memory_size[i] = 0;
    }
#ifndef ENABLE_ARC
    for (u32 i = 0; i < _state.dso_count; ++i) [_state.dso_cache[i].dso release];
    [_state.screen_depth_stencil release];
#endif
    free(_state.v2_storage_buffers);
    free(_state.v2_storage_offsets);
    _state.v2_storage_buffers = nil;
    _state.v2_storage_offsets = NULL;
    _state.v2_storage_slot_count = 0;
#ifndef ENABLE_ARC
    [_state.cmd_encoder release];
    [_state.blit_encoder release];
    [_state.cmd_buffer release];
    [_state.capture_scope release];
    [_state.mesh_sink release];
    [_state.cmd_queue release];
    [_state.device.device release];
    dispatch_release(_state.semaphore);
#endif
    memset(&_state, 0, sizeof(_state));
}

// Open a command buffer when the frame does not have one. A frame that flushes
// mid-way - the icon atlas bake commits before it drops its scratch targets -
// keeps drawing into a fresh buffer, so this is separate from the per-frame
// swapchain state that gpu_mtl_begin_frame() resets.
static void gpu_mtl_begin_cmd_buffer(void) {
    if (!_state.valid || _state.device.device == nil || _state.semaphore == nil) return;
    if (nil != _state.cmd_buffer) return;
    dispatch_semaphore_wait(_state.semaphore, DISPATCH_TIME_FOREVER);
    gpu_mtl_capture_begin_if_requested();
    _state.cmd_buffer = mtl_frame_buffer();
    [_state.cmd_buffer addCompletedHandler:^(id<MTLCommandBuffer> _) { dispatch_semaphore_signal(_state.semaphore); }];
}

// The drawable is acquired by the first screen pass rather than by the frame
// start: frames that only render offscreen never take one, and a frame that
// already presented never asks the layer for its drawable again.
// The compositor owns this command buffer and commits both eyes together.
void gpu_mtl_immersive_begin(id<MTLCommandBuffer> buffer, id<MTLTexture> color, id<MTLTexture> depth, u32 slice) {
    assert(_state.cmd_buffer == nil && _state.cmd_encoder == nil);
    immersive_frame = true;
    immersive_color = color;
    immersive_depth = depth;
    immersive_slice = slice;
    _state.cmd_buffer = buffer;
    _state.screen_pass_count = 0;
    _state.screen_depth_cleared = false;
}
void gpu_mtl_immersive_end(void) {
    assert(_state.cmd_encoder == nil);
    _state.cmd_buffer = nil;
    immersive_color = nil;
    immersive_depth = nil;
    immersive_frame = false;
}
void gpu_mtl_immersive_complete(void) {
    gpu_v2_flush_uploads();
    gpu_v2_frame_end();
}

#if TARGET_OS_OSX
static NSArray<NSView *> *mtl_mirrors;
static i32 mtl_output_slot;
static NSMutableDictionary<NSNumber *, id<CAMetalDrawable>> *mtl_outputs;
static NSMutableDictionary<NSNumber *, id<MTLTexture>> *mtl_output_depths;

// A paused secondary MTKView has no draw callback to recycle currentDrawable.
// Own the layer drawable for this host frame, including any mid-frame flushes.
static id<CAMetalDrawable> gpu_mtl_output_drawable(void) {
    NSNumber *key = @(mtl_output_slot);
    id<CAMetalDrawable> drawable = mtl_outputs[key];
    if (drawable) return drawable;
    NSView *target = mtl_mirrors[mtl_output_slot - 1];
    NSWindow *window = target.window;
    if (!window.isVisible || !(window.occlusionState & NSWindowOcclusionStateVisible)) return nil;
    drawable = [(CAMetalLayer *)target.layer nextDrawable];
    if (drawable) mtl_outputs[key] = drawable;
    return drawable;
}
#endif

static id<CAMetalDrawable> gpu_mtl_current_drawable(void) {
#if TARGET_OS_OSX
    if (mtl_output_slot) return gpu_mtl_output_drawable();
#endif
    if (nil != _state.cur_drawable || _state.drawable_presented) return _state.cur_drawable;
    if (nil == _state.view) return nil;
    _state.cur_drawable = [_state.view currentDrawable];
    return _state.cur_drawable;
}

void gpu_mtl_begin_frame(MTKView *view) {
    _state.mesh_bytes = 0;
    _state.debug_bytes = 0;
    _state.frame_draw = 0;
    _state.frame_dispatch = 0;
    _state.compute_debug_bytes = 0;
    if (!_state.valid || _state.device.device == nil || _state.semaphore == nil) {
        return;
    }

    _state.swapchain = (gpu_swapchain_mtl) {
        .width = (int) [view drawableSize].width,
        .height = (int) [view drawableSize].height,
        .sample_count = (int) [view sampleCount],
        .color_format = PIXELFORMAT_BGRA8,
        .depth_stencil_format = PIXELFORMAT_NONE,
        .color_texture = [view multisampleColorTexture],
        .depth_stencil_texture = nil, // v2 owns screen depth/stencil; never ask MTKView to allocate one.
    };

    _state.cur_drawable = nil;
    _state.separate_outputs = false;
    _state.drawable_presented = false;
    _state.screen_pass_count = 0;
    _state.screen_depth_cleared = false;
#if TARGET_OS_OSX
    if (@available(macOS 11.0, *)) {
        if (live_work) mtl_live_begin();
    }
#endif
    gpu_mtl_begin_cmd_buffer();
}

#if TARGET_OS_OSX
void gpu_metal_set_mirrors(void *views) {
    NSArray *next = [(__bridge NSArray *)views copy];
#ifndef ENABLE_ARC
    [mtl_mirrors release];
    [mtl_outputs release];
    [mtl_output_depths release];
#endif
    mtl_mirrors = next;
    mtl_outputs = next.count ? [NSMutableDictionary new] : nil;
    mtl_output_depths = next.count ? [NSMutableDictionary new] : nil;
    mtl_output_slot = 0;
}

void gpu_metal_begin_display(i32 slot) {
    if (slot < 0 || (NSUInteger)slot > mtl_mirrors.count || _state.cmd_encoder) return;
    mtl_output_slot = slot;
    _state.separate_outputs = true;
    _state.screen_pass_count = 0;
    _state.screen_depth_cleared = false;
}

// Mirror layers have the same pixel extent as the source. Core Animation
// scales them to the destination display.
static BOOL gpu_mtl_copy_output(id<MTLCommandBuffer> buffer, id<MTLTexture> source, NSView *target) {
    NSWindow *window = target.window;
    if (!window.isVisible || !(window.occlusionState & NSWindowOcclusionStateVisible)) return NO;
    CAMetalLayer *layer = (CAMetalLayer *)target.layer;
    CGSize size = CGSizeMake(source.width, source.height);
    if (!CGSizeEqualToSize(layer.drawableSize, size)) layer.drawableSize = size;
    id<CAMetalDrawable> output = [layer nextDrawable];
    if (!output || output.texture.width != source.width || output.texture.height != source.height) return NO;
    id<MTLBlitCommandEncoder> blit = mtl_blit_encoder(buffer);
    [blit copyFromTexture:source toTexture:output.texture];
    [blit endEncoding];
    [buffer presentDrawable:output];
    return YES;
}

static NSUInteger gpu_mtl_present_mirrors(id<MTLCommandBuffer> buffer, id<MTLTexture> source) {
    if (_state.separate_outputs || source.framebufferOnly) return 0;
    NSUInteger presented = 0;
    for (NSView *target in mtl_mirrors) {
        if (gpu_mtl_copy_output(buffer, source, target)) ++presented;
    }
    return presented;
}

void gpu_metal_present_mirror(i32 index) {
    if (index < 0 || (NSUInteger)index >= mtl_mirrors.count || _state.cmd_encoder || _state.blit_encoder) return;
    _state.separate_outputs = true;
    id<MTLTexture> source = _state.cur_drawable.texture;
    if (_state.cmd_buffer && source && !source.framebufferOnly)
        gpu_mtl_copy_output(_state.cmd_buffer, source, mtl_mirrors[index]);
    // Reuse the source for the next camera without loading colour or depth.
    _state.screen_pass_count = 0;
    _state.screen_depth_cleared = false;
}
#endif

// Present and end the host frame started by gpu_mtl_begin_frame(). The present
// belongs here rather than in gpu_commit() so a mid-frame flush submits its work
// without publishing a half-drawn drawable, and so the drawable is presented
// exactly once however many command buffers the frame took.
#if TARGET_OS_OSX
static unsigned mtl_library_disk_hits, mtl_library_disk_misses;
static bool mtl_temporal_matched;
static double mtl_temporal_worker_us, mtl_temporal_wait_us;
static void mtl_library_report(void) {
    const char *report = getenv("NS_METAL_LIBRARY_STATS");
    if (!report || !*report) return;
    NSString *line = [NSString stringWithFormat:@"hits=%u misses=%u\n", mtl_library_disk_hits, mtl_library_disk_misses];
    if (mtl_temporal_worker_us > 0) {
        line = [line stringByAppendingFormat:@"MetalFX prewarm matched=%d worker_us=%.0f wait_us=%.0f\n",
                mtl_temporal_matched, mtl_temporal_worker_us, mtl_temporal_wait_us];
    }
    [line writeToFile:[NSString stringWithUTF8String:report] atomically:YES encoding:NSUTF8StringEncoding error:NULL];
}
#endif

void gpu_mtl_end_frame(MTKView *view) {
    ns_unused(view);
    if (!_state.valid || _state.cmd_queue == nil) return;
    gpu_v2_flush_uploads();
    assert(nil == _state.cmd_encoder);
    assert(nil == _state.blit_encoder);

    // The frame's own buffer, when it has not committed yet: the drawable rides
    // along on it and the in-flight semaphore stays with the drawing work.
    id<MTLCommandBuffer> buffer = _state.cmd_buffer;
    ns_bool owns_frame_buffer = nil != buffer;
    bool has_drawable = nil != _state.cur_drawable;
#if TARGET_OS_OSX
    has_drawable |= mtl_outputs.count != 0;
#endif
    if (nil == buffer && has_drawable) {
        // The frame flushed its drawing already, so present from a bare buffer.
        // Command buffers execute in commit order, so this still follows the
        // drawing, and it must not take the semaphore the committed work holds -
        // waiting on it here would stall the CPU on the GPU every frame.
        buffer = mtl_frame_buffer();
    }

#if TARGET_OS_OSX
    for (NSNumber *key in mtl_outputs) [buffer presentDrawable:mtl_outputs[key]];
    [mtl_outputs removeAllObjects];
    mtl_output_slot = 0;
#endif
    if (nil != buffer && nil != _state.cur_drawable) {
#if TARGET_OS_OSX
        if (mtl_mirrors) gpu_mtl_present_mirrors(buffer, _state.cur_drawable.texture);
#endif
        [buffer presentDrawable: _state.cur_drawable];
        _state.drawable_presented = true;
    }
    _state.cur_drawable = nil;

    if (nil != buffer) {
        [buffer commit];
    }
    if (owns_frame_buffer) {
        _state.cmd_buffer = nil;
        // A frame that returned before gpu_commit() still recycles its ring.
        gpu_v2_frame_end();
    }
    // The capture closes here rather than at commit: a frame that flushed
    // mid-way commits more than once, and only this last one carries the
    // present. Outside the buffer check so a frame that drew nothing to the
    // screen still closes the scope it opened.
    gpu_mtl_capture_end_if_started();
#if TARGET_OS_OSX
    if (@available(macOS 11.0, *)) {
        if (frame_labels) mtl_live_submit();
    }
    static bool reported;
    if (!reported) { reported = true; mtl_library_report(); }
#endif
    _state.frame_index += 1;
}

void gpu_commit() {
    if (immersive_frame) return; // Compositor Services owns submission.
    gpu_v2_flush_uploads();
    if (!_state.valid || nil == _state.cmd_buffer) {
        gpu_v2_frame_end();
        return;
    }
    assert(nil == _state.cmd_encoder);
    assert(nil == _state.blit_encoder);

    [_state.cmd_buffer commit];
    _state.cmd_buffer = nil;
    gpu_v2_frame_end();
}

void gpu_wait_idle() {
    if (immersive_frame) return;
    gpu_v2_flush_uploads();
    if (!_state.valid) {
        gpu_v2_frame_end();
        return;
    }
    id<MTLCommandBuffer> buf = _state.cmd_buffer;
    if (nil != buf) {
        assert(nil == _state.cmd_encoder);
        assert(nil == _state.blit_encoder);
        [buf commit];
        _state.cmd_buffer = nil;
    }
    gpu_v2_frame_end();
    if (nil != buf) {
        [buf waitUntilCompleted];
    }
    if (_state.semaphore != nil) {
        for (i32 i = 0; i < GPU_SWAP_BUFFER_COUNT; ++i) {
            dispatch_semaphore_wait(_state.semaphore, DISPATCH_TIME_FOREVER);
        }
        for (i32 i = 0; i < GPU_SWAP_BUFFER_COUNT; ++i) {
            dispatch_semaphore_signal(_state.semaphore);
        }
    }
}

void gpu_set_hud(ns_bool enabled) {
    _hud_mode = enabled ? 1 : -1;
    if (enabled) {
        setenv("MTL_HUD_ENABLED", "1", 0);
        setenv("MTL_HUD_ALIGNMENT", "topright", 0);
#if TARGET_OS_OSX
        if (!gpu_mtl_hud_env_disabled()) {
            setenv("MTL_HUD_DISABLE_MENU_BAR", "1", 0);
            gpu_mtl_install_hud_fixes();
        }
#endif
    } else {
        setenv("MTL_HUD_ENABLED", "0", 1);
    }
    if (_state.view != nil) {
        MTKView *view = _state.view;
        void (^apply)(void) = ^{ gpu_mtl_apply_hud(view); };
        if ([NSThread isMainThread]) apply();
        else dispatch_sync(dispatch_get_main_queue(), apply);
    }
}

id<MTLLibrary> _mtl_library_from_bytecode(ns_data src) {
    NSError *err = nil;
    dispatch_data_t data = dispatch_data_create(src.data, src.len, nil, DISPATCH_DATA_DESTRUCTOR_DEFAULT);
    id<MTLLibrary> lib = [_state.device.device newLibraryWithData: data error: &err];
    if (nil == lib) {
        NSLog(@"Error: %@", err);
        NSLog(@"Source: %s", [err.localizedDescription UTF8String]);
    }
#ifndef ENABLE_ARC
    dispatch_release(data);
#endif
    return lib;
}

// Compiling Metal source is by far the most expensive thing a launch does, and
// a program repeats it: the transpiler emits one self-contained source per
// entry, so every shader that shares a stage fn - four bloom passes over one
// vertex fn, the ui renderer's four fragment entries over one source - asks for
// the same text again. Identical source compiles once and the library is
// handed out with a reference of its own, since callers release what they get.
typedef struct gpu_mtl_library_entry {
    u64 hash;
    i32 len;
    char *source;
    id<MTLLibrary> library;
} gpu_mtl_library_entry;

static gpu_mtl_library_entry *_mtl_libraries;
static u32 _mtl_library_count;
static u32 _mtl_library_capacity;

static u64 _mtl_source_hash(ns_str src) {
    u64 hash = 14695981039346656037ull;
    for (i32 i = 0; i < src.len; ++i) {
        hash ^= (u64)(u8)src.data[i];
        hash *= 1099511628211ull;
    }
    return hash;
}

// The hash narrows the search; the bytes decide, so a collision cannot hand
// back the wrong library.
static id<MTLLibrary> _mtl_library_lookup(ns_str src, u64 hash) {
    for (u32 i = 0; i < _mtl_library_count; ++i) {
        gpu_mtl_library_entry *entry = &_mtl_libraries[i];
        if (entry->hash != hash || entry->len != src.len) continue;
        if (memcmp(entry->source, src.data, (size_t)src.len) == 0) return entry->library;
    }
    return nil;
}

static void _mtl_library_remember(ns_str src, u64 hash, id<MTLLibrary> library) {
    if (_mtl_library_count == _mtl_library_capacity) {
        u32 capacity = _mtl_library_capacity ? _mtl_library_capacity * 2 : 32;
        gpu_mtl_library_entry *grown = (gpu_mtl_library_entry *)realloc(_mtl_libraries, capacity * sizeof(*grown));
        if (!grown) return;
        _mtl_libraries = grown;
        _mtl_library_capacity = capacity;
    }
    char *copy = (char *)malloc((size_t)src.len);
    if (!copy) return;
    memcpy(copy, src.data, (size_t)src.len);
#ifndef ENABLE_ARC
    [library retain];
#endif
    _mtl_libraries[_mtl_library_count++] = (gpu_mtl_library_entry){
        .hash = hash, .len = src.len, .source = copy, .library = library,
    };
}

#if TARGET_OS_OSX
// Optional development cache. Binary archives cache PSOs, not the separate
// source -> MTLLibrary step. Populate offline libraries on a bounded background
// queue. Missing tools, stale binaries and validation all keep the source path.
static bool mtl_shader_validation(void);
static NSOperationQueue *mtl_library_jobs;

// An app can quit immediately after submitting frame one. Let in-flight
// writes finish before exit so the atomic rename and cleanup still run.
// Interactive shutdown need not compile any jobs that haven't started.
static void mtl_library_finish(void) {
    @autoreleasepool {
        if (!getenv("NS_METAL_LIBRARY_STATS")) [mtl_library_jobs cancelAllOperations];
        [mtl_library_jobs waitUntilAllOperationsAreFinished];
    }
}
static NSString *mtl_library_path(ns_str src) {
    static NSString *directory;
    static dispatch_once_t once;
    dispatch_once(&once, ^{
        const char *base = getenv("NS_METAL_LIBRARY_DIR");
        const char *cache = getenv("NS_SHADER_CACHE");
        if (!base || base[0] != '/' || (cache && !strcmp(cache, "0")) || mtl_shader_validation()) return;
        NSOperatingSystemVersion v = NSProcessInfo.processInfo.operatingSystemVersion;
        NSString *path = [NSString stringWithFormat:@"%s/v1-%ld.%ld.%ld", base,
                          (long)v.majorVersion, (long)v.minorVersion, (long)v.patchVersion];
        if (![[NSFileManager defaultManager] createDirectoryAtPath:path withIntermediateDirectories:YES
                                                      attributes:nil error:NULL]) return;
        directory = [path copy];
        mtl_library_jobs = [NSOperationQueue new];
        mtl_library_jobs.qualityOfService = NSQualityOfServiceUtility;
        mtl_library_jobs.maxConcurrentOperationCount = 2;
        atexit(mtl_library_finish);
    });
    if (!directory) return nil;
    unsigned char digest[CC_SHA256_DIGEST_LENGTH];
    CC_SHA256(src.data, (CC_LONG)src.len, digest);
    char key[2 * CC_SHA256_DIGEST_LENGTH + 1];
    for (size_t i = 0; i < sizeof(digest); ++i) snprintf(key + 2 * i, 3, "%02x", digest[i]);
    return [directory stringByAppendingFormat:@"/%s.metallib", key];
}

static void mtl_library_store(NSString *source, NSString *path) {
    if (!path || !source) return;
    [mtl_library_jobs addOperationWithBlock:^{
        @autoreleasepool {
            NSString *temp = [path stringByAppendingFormat:@".%@", NSUUID.UUID.UUIDString];
            NSString *input = [temp stringByAppendingString:@".metal"];
            NSString *output = [temp stringByAppendingString:@".metallib"];
            if (![source writeToFile:input atomically:YES encoding:NSUTF8StringEncoding error:NULL]) return;
            NSTask *task = [NSTask new];
            task.executableURL = [NSURL fileURLWithPath:@"/usr/bin/xcrun"];
            task.arguments = @[@"-sdk", @"macosx", @"metal", input, @"-o", output];
            task.standardError = [NSFileHandle fileHandleWithNullDevice];
            if ([task launchAndReturnError:NULL]) {
                [task waitUntilExit];
                if (task.terminationStatus == 0) rename(output.fileSystemRepresentation, path.fileSystemRepresentation);
            }
            unlink(input.fileSystemRepresentation);
            unlink(output.fileSystemRepresentation);
#ifndef ENABLE_ARC
            [task release];
#endif
        }
    }];
}
#endif

id<MTLLibrary> _mtl_library_from_code(ns_str src) {
    u64 hash = _mtl_source_hash(src);
    id<MTLLibrary> cached = _mtl_library_lookup(src, hash);
    if (cached) {
#ifndef ENABLE_ARC
        [cached retain];
#endif
        return cached;
    }

#if TARGET_OS_OSX
    NSString *path = mtl_library_path(src);
    if (path) {
        if (access(path.fileSystemRepresentation, R_OK) == 0) {
            id<MTLLibrary> disk = [_state.device.device newLibraryWithURL:[NSURL fileURLWithPath:path] error:NULL];
            if (disk) {
                mtl_library_disk_hits++;
                _mtl_library_remember(src, hash, disk);
                return disk;
            }
        }
        mtl_library_disk_misses++;
    }
#endif
    NSError *err = nil;
    NSString *source = [[NSString alloc] initWithBytes: src.data length: src.len encoding: NSUTF8StringEncoding];
    id<MTLLibrary> lib = nil;
    // Parallel processes can knock MTLCompilerService over. A real shader
    // error stays a failure; a dropped compiler connection is retried.
    for (i32 attempt = 0; source && attempt < 12; attempt++) {
        err = nil;
        lib = [_state.device.device newLibraryWithSource: source options: nil error: &err];
        if (lib) break;
        NSString *detail = err.localizedDescription;
        ns_bool transient = detail &&
            ([detail containsString: @"MTLCompilerService"] ||
             [detail containsString: @"compiler is no longer active"] ||
             [detail containsString: @"Connection init failed"]);
        if (!transient || attempt == 11) break;
        i32 wait_ms = 80 * (attempt + 1);
        if (wait_ms > 400) wait_ms = 400;
        usleep((useconds_t)(wait_ms * 1000));
    }
    if (nil == lib) {
        NSLog(@"Error: %@", err);
        NSLog(@"Source: %s", err.localizedDescription ? [err.localizedDescription UTF8String] : "cannot compile Metal library");
    }
#if TARGET_OS_OSX
    if (lib && path) mtl_library_store(source, path);
#endif
#ifndef ENABLE_ARC
    [source release];
#endif
    if (lib) _mtl_library_remember(src, hash, lib);
    return lib;
}

void gpu_set_viewport(int x, int y, int width, int height) {
    // A screen pass may legitimately fail to open while the MTKView has no
    // drawable (for example while occluded, resizing, or after a long loading
    // frame). The submission surface is void, so callers cannot branch on
    // pass creation; match the other backends and make subsequent state calls
    // harmless until a later frame acquires a drawable.
    if (nil == _state.cmd_encoder) return;
    MTLViewport viewport = {
        .originX = (double)x,
        .originY = (double)y,
        .width = (double)width,
        .height = (double)height,
        .znear = 0.0,
        .zfar = 1.0,
    };
    [_state.cmd_encoder setViewport: viewport];
    u32 *v = _state.frame_raster;
    v[0] = x; v[1] = y; v[2] = width; v[3] = height;
}

void gpu_set_scissor(int x, int y, int width, int height) {
    if (nil == _state.cmd_encoder) return;
    MTLScissorRect scissor = {
        .x = x,
        .y = y,
        .width = width,
        .height = height,
    };
    [_state.cmd_encoder setScissorRect: scissor];
    u32 *s = _state.frame_raster + 4;
    s[0] = x; s[1] = y; s[2] = width; s[3] = height;
}

// Nanoscript GPU v2 backend.

static ns_bool mtl_v2_mem_create(u32 slot, u64 size, u32 flags, const char *name, u64 *base_va) {
    ns_unused(flags);
    if (slot >= GPU_RESOURCE_POOL_SIZE || size == 0 || size > (u64)NSUIntegerMax || !name || !name[0]) return false;
    id<MTLBuffer> buffer = [_state.device.device newBufferWithLength:(NSUInteger)size
                                                             options:MTLResourceStorageModeShared];
    if (!buffer) return false;
    buffer.label = [NSString stringWithUTF8String:name];
    _state.v2_memory[slot] = buffer;
    _state.v2_memory_size[slot] = size;
    if (base_va) *base_va = 0;
    return true;
}

static ns_bool mtl_v2_mem_map_file(u32 slot, const char *path, const char *name, u64 *out_size, u64 *base_va) {
    if (slot >= GPU_RESOURCE_POOL_SIZE || !_state.device.device || !path || !path[0] || !name || !name[0]) return false;
    int fd = open(path, O_RDONLY);
    if (fd < 0) return false;
    struct stat st;
    if (fstat(fd, &st) != 0 || !S_ISREG(st.st_mode) || st.st_size <= 0 || (u64)st.st_size > (u64)NSUIntegerMax) {
        close(fd);
        return false;
    }
    u64 file_size = (u64)st.st_size;
    long page_raw = sysconf(_SC_PAGESIZE);
    size_t page = page_raw > 0 ? (size_t)page_raw : 4096u;
    size_t mapped_len = ((size_t)file_size + page - 1u) & ~(page - 1u);
    void *ptr = mmap(NULL, mapped_len, PROT_READ, MAP_PRIVATE, fd, 0);
    close(fd);
    if (ptr == MAP_FAILED) return false;
    id<MTLBuffer> buffer = [_state.device.device newBufferWithBytesNoCopy:ptr
                                                                   length:(NSUInteger)mapped_len
                                                                  options:MTLResourceStorageModeShared
                                                              deallocator:^(void *pointer, NSUInteger length) {
        munmap(pointer, (size_t)length);
    }];
    if (!buffer) {
        munmap(ptr, mapped_len);
        return false;
    }
    buffer.label = [NSString stringWithUTF8String:name];
    _state.v2_memory[slot] = buffer;
    _state.v2_memory_size[slot] = file_size;
    if (out_size) *out_size = file_size;
    if (base_va) *base_va = 0;
    return true;
}

static void mtl_v2_mem_destroy(u32 slot) {
    if (slot >= GPU_RESOURCE_POOL_SIZE) return;
    // A freed buffer may still be the bound root or a storage binding, held
    // by plain pointer: the next draw or dispatch would hand Metal the
    // released object. Unbind it first.
    id<MTLBuffer> buffer = _state.v2_memory[slot];
    if (buffer != nil) {
        if (_state.v2_root_buffer == buffer) _state.v2_root_buffer = nil;
        for (u32 i = 0; i < _state.v2_storage_slot_count; ++i) {
            if (_state.v2_storage_buffers[i] != buffer) continue;
            _state.v2_storage_buffers[i] = nil;
            _state.v2_storage_offsets[i] = 0;
        }
    }
#ifndef ENABLE_ARC
    [_state.v2_memory[slot] release];
#endif
    _state.v2_memory[slot] = nil;
    _state.v2_memory_size[slot] = 0;
}

static void mtl_v2_mem_write(u32 slot, u64 offset, const void *src, u64 size) {
    if (slot >= GPU_RESOURCE_POOL_SIZE || !_state.v2_memory[slot] || !src ||
        offset > _state.v2_memory_size[slot] || size > _state.v2_memory_size[slot] - offset) return;
    memcpy((u8 *)[_state.v2_memory[slot] contents] + offset, src, (size_t)size);
}

static ns_bool mtl_v2_mem_read(u32 slot, u64 offset, void *dst, u64 size) {
    if (slot >= GPU_RESOURCE_POOL_SIZE || !_state.v2_memory[slot] || !dst ||
        offset > _state.v2_memory_size[slot] || size > _state.v2_memory_size[slot] - offset) return false;
    memcpy(dst, (u8 *)[_state.v2_memory[slot] contents] + offset, (size_t)size);
    return true;
}

static void *mtl_v2_mem_host_ptr(u32 slot) {
    if (slot >= GPU_RESOURCE_POOL_SIZE || !_state.v2_memory[slot]) return NULL;
    return [_state.v2_memory[slot] contents];
}

static ns_bool mtl_v2_mem_copy(u32 dst_slot, u64 dst_offset, u32 src_slot, u64 src_offset, u64 size) {
    if (dst_slot >= GPU_RESOURCE_POOL_SIZE || src_slot >= GPU_RESOURCE_POOL_SIZE) return false;
    if (!_state.v2_memory[dst_slot] || !_state.v2_memory[src_slot] || size == 0) return false;
    if (dst_offset > _state.v2_memory_size[dst_slot] || size > _state.v2_memory_size[dst_slot] - dst_offset) return false;
    if (src_offset > _state.v2_memory_size[src_slot] || size > _state.v2_memory_size[src_slot] - src_offset) return false;
    if (_state.cmd_encoder) return false;
    mtl_v2_ensure_frame();
    if (_state.cmd_buffer == nil) return false;
    if (_state.blit_encoder == nil) {
        _state.blit_encoder = mtl_blit_encoder(_state.cmd_buffer);
        mtl_v2_label_encoder(_state.blit_encoder, "gpu write");
    }
    [_state.blit_encoder copyFromBuffer:_state.v2_memory[src_slot]
                           sourceOffset:(NSUInteger)src_offset
                               toBuffer:_state.v2_memory[dst_slot]
                      destinationOffset:(NSUInteger)dst_offset
                                   size:(NSUInteger)size];
    return true;
}

static void mtl_v2_mem_copy_end(void) {
    if (_state.blit_encoder == nil) return;
    [_state.blit_encoder endEncoding];
    _state.blit_encoder = nil;
}

static bool mtl_block_compressed(gpu_pixel_format format) {
    return format >= PIXELFORMAT_BC1_RGBA && format <= PIXELFORMAT_ASTC_6x6_SRGBA;
}

// Whether this GPU samples block-compressed `format`: ASTC from the Apple2
// family on, ETC2 and EAC on every Apple GPU, BC where the device says so
// (every Mac; an iPad from iOS 16.4 when its GPU has it).
static bool mtl_block_format_supported(gpu_pixel_format format) {
    id<MTLDevice> device = _state.device.device;
    if (format >= PIXELFORMAT_ASTC_4x4_RGBA && format <= PIXELFORMAT_ASTC_6x6_SRGBA) {
        return [device supportsFamily:MTLGPUFamilyApple2];
    }
    if (format >= PIXELFORMAT_ETC2_RGB8 && format <= PIXELFORMAT_ETC2_RG11SN) {
        return [device supportsFamily:MTLGPUFamilyApple1];
    }
    if (format >= PIXELFORMAT_BC1_RGBA && format <= PIXELFORMAT_BC7_SRGBA) {
        if (@available(macOS 11.0, iOS 16.4, *)) return device.supportsBCTextureCompression;
        return TARGET_OS_OSX;
    }
    return false;
}

static MTLResourceOptions mtl_transient_resource_options(void) {
    MTLResourceOptions resource_options = MTLResourceStorageModePrivate;
#if TARGET_OS_SIMULATOR
    // Simulator does not provide tile memory, even on an Apple GPU host.
#elif TARGET_OS_IOS || TARGET_OS_TV || (defined(TARGET_OS_VISION) && TARGET_OS_VISION)
    resource_options = MTLResourceStorageModeMemoryless;
#elif TARGET_OS_OSX
    if (@available(macOS 11.0, *)) {
        if ([_state.device.device supportsFamily:MTLGPUFamilyApple1]) {
            resource_options = MTLResourceStorageModeMemoryless;
        }
    }
#endif
    return resource_options;
}

static u32 mtl_alloc_texture_slot(void) {
    u32 slot = 1;
    while (slot < _state.texture_count && _state.textures[slot].texture) ++slot;
    return slot < GPU_RESOURCE_POOL_SIZE ? slot : 0;
}

static u32 mtl_v2_texture_create(i32 width, i32 height, i32 depth_or_layers,
                                 i32 format, u32 usage, i32 mip_count, i32 kind, const char *name) {
    if (width <= 0 || height <= 0 || depth_or_layers <= 0) return 0;
    u32 slot = mtl_alloc_texture_slot();
    if (!slot) return 0;
    MTLPixelFormat pixel_format = _mtl_pixel_format((gpu_pixel_format)format);
    if (pixel_format == MTLPixelFormatInvalid) return 0;
    // Apple2 and Mac2 can sample this format but lack compute texture writes.
    if (format == PIXELFORMAT_RG11B10F && (usage & TEXTURE_USAGE_WRITE) &&
        ![_state.device.device supportsFamily:MTLGPUFamilyApple3]) return 0;
    bool block_compressed = mtl_block_compressed((gpu_pixel_format)format);
    if (block_compressed && !mtl_block_format_supported((gpu_pixel_format)format)) return 0;
    MTLTextureDescriptor *desc = [MTLTextureDescriptor new];
    desc.textureType = _mtl_texture_type((gpu_texture_type)kind);
    desc.pixelFormat = pixel_format;
    desc.width = (NSUInteger)width;
    desc.height = (NSUInteger)height;
    desc.mipmapLevelCount = (NSUInteger)(mip_count > 0 ? mip_count : 1);
    if (kind == TEXTURE_3D) desc.depth = (NSUInteger)depth_or_layers;
    else if (kind == TEXTURE_ARRAY) desc.arrayLength = (NSUInteger)depth_or_layers;
    else desc.arrayLength = 1;
    // A render-target-only texture has no contents to preserve after its pass.
    // Tile GPUs can therefore keep it entirely on-chip, avoiding the resolve
    // to system memory that a Store action would otherwise force.
    bool transient_render_target = (usage & TEXTURE_USAGE_RENDER_TARGET) &&
                                   !(usage & (TEXTURE_USAGE_READ | TEXTURE_USAGE_WRITE));
    // Simulator requires private storage for depth/stencil textures, including
    // attachments sampled by a later pass. Uncompressed color uploads stay
    // shared so replaceRegion can write them. Transient attachments can fall
    // back to private storage.
    bool depth_stencil = format == PIXELFORMAT_DEPTH || format == PIXELFORMAT_DEPTH16 || format == PIXELFORMAT_DEPTH_STENCIL;
    MTLResourceOptions resource_options = (depth_stencil || transient_render_target)
                                             ? MTLResourceStorageModePrivate
                                             : MTLResourceStorageModeShared;
    if (transient_render_target) {
        resource_options = mtl_transient_resource_options();
    }
    // Block-compressed pictures live in private storage on every Apple GPU,
    // filled by a blit (mtl_v2_texture_upload_private). The GPU lays the
    // blocks out its own way there, which a CPU replaceRegion into a shared
    // texture does not reliably reproduce on iOS devices; using one path on
    // macOS too keeps it the path that is tested.
    if (block_compressed && !transient_render_target) resource_options = MTLResourceStorageModePrivate;
    // A texture the GPU renders or writes is its own to fill: shared storage
    // only costs bandwidth there, and the Metal validation layer flags it. A
    // CPU upload into one still lands through the blit.
    if ((usage & TEXTURE_USAGE_WRITE) || ((usage & TEXTURE_USAGE_RENDER_TARGET) && !transient_render_target)) {
        resource_options = MTLResourceStorageModePrivate;
    }
    desc.resourceOptions = resource_options;
    desc.usage = 0;
    if (usage == TEXTURE_USAGE_DEFAULT || (usage & TEXTURE_USAGE_READ)) desc.usage |= MTLTextureUsageShaderRead;
    if (usage & TEXTURE_USAGE_WRITE) desc.usage |= MTLTextureUsageShaderWrite;
    if (usage & TEXTURE_USAGE_RENDER_TARGET) desc.usage |= MTLTextureUsageRenderTarget;
    id<MTLTexture> texture = [_state.device.device newTextureWithDescriptor:desc];
#ifndef ENABLE_ARC
    [desc release];
#endif
    if (!texture) return 0;
    texture.label = [NSString stringWithUTF8String:name];
    if (slot == _state.texture_count) ++_state.texture_count;
    _state.textures[slot] = (gpu_texture_mtl){
        .texture = texture,
        .width = (NSUInteger)width,
        .height = (NSUInteger)height,
        .depth = (NSUInteger)depth_or_layers,
        .format = (gpu_pixel_format)format,
        .type = (gpu_texture_type)kind,
        .resource_options = resource_options,
        .transient_render_target = transient_render_target,
        .sample_count = 1,
    };
    return slot;
}

static u32 mtl_v2_texture_create_msaa(i32 width, i32 height, i32 format,
                                      i32 sample_count, const char *name) {
    if (width <= 0 || height <= 0 || !name || !name[0]) return 0;
    if (sample_count != 1 && sample_count != 2 && sample_count != 4) return 0;
    if (sample_count == 1) {
        return mtl_v2_texture_create(width, height, 1, format, TEXTURE_USAGE_RENDER_TARGET, 1, TEXTURE_2D, name);
    }
    if (mtl_block_compressed((gpu_pixel_format)format)) return 0;
    MTLPixelFormat pixel_format = _mtl_pixel_format((gpu_pixel_format)format);
    if (pixel_format == MTLPixelFormatInvalid) return 0;
    if (![_state.device.device supportsTextureSampleCount:(NSUInteger)sample_count]) return 0;
    u32 slot = mtl_alloc_texture_slot();
    if (!slot) return 0;
    MTLTextureDescriptor *desc = [MTLTextureDescriptor new];
    desc.textureType = MTLTextureType2DMultisample;
    desc.pixelFormat = pixel_format;
    desc.width = (NSUInteger)width;
    desc.height = (NSUInteger)height;
    desc.mipmapLevelCount = 1;
    desc.arrayLength = 1;
    desc.sampleCount = (NSUInteger)sample_count;
    MTLResourceOptions resource_options = mtl_transient_resource_options();
    desc.resourceOptions = resource_options;
    desc.usage = MTLTextureUsageRenderTarget;
    id<MTLTexture> texture = [_state.device.device newTextureWithDescriptor:desc];
#ifndef ENABLE_ARC
    [desc release];
#endif
    if (!texture) return 0;
    texture.label = [NSString stringWithUTF8String:name];
    if (slot == _state.texture_count) ++_state.texture_count;
    _state.textures[slot] = (gpu_texture_mtl){
        .texture = texture,
        .width = (NSUInteger)width,
        .height = (NSUInteger)height,
        .depth = 1,
        .format = (gpu_pixel_format)format,
        .type = TEXTURE_2D,
        .resource_options = resource_options,
        .transient_render_target = true,
        .sample_count = (u32)sample_count,
    };
    return slot;
}

// Private storage is not CPU-visible. One shot command buffer copies the
// tightly packed blocks; the frame encoder stays untouched because
// gpu_mtl_end_frame requires it to be idle.
static void mtl_v2_texture_upload_private(gpu_texture_mtl *texture, i32 mip, i32 layer,
                                          const void *data, u64 size,
                                          NSUInteger width, NSUInteger height, NSUInteger depth,
                                          NSUInteger row, NSUInteger image) {
    u64 need = image == 0 ? size : (u64)image * (u64)depth;
    if (_state.cmd_queue == nil || _state.device.device == nil || size > (u64)NSUIntegerMax || size < need) {
        NSLog(@"ns: compressed texture upload skipped");
        return;
    }
    @autoreleasepool {
        id<MTLBuffer> staging = [_state.device.device newBufferWithBytes:data
                                                                   length:(NSUInteger)size
                                                                  options:MTLResourceStorageModeShared];
        if (!staging) {
            NSLog(@"ns: compressed texture upload failed to allocate %llu bytes", (unsigned long long)size);
            return;
        }
        id<MTLCommandBuffer> command = mtl_frame_buffer();
        id<MTLBlitCommandEncoder> blit = mtl_blit_encoder(command);
        mtl_v2_label_encoder(blit, "compressed texture upload");
        [blit copyFromBuffer:staging
                sourceOffset:0
           sourceBytesPerRow:row
         sourceBytesPerImage:image
                  sourceSize:MTLSizeMake(width, height, depth)
                   toTexture:texture->texture
            destinationSlice:(NSUInteger)layer
            destinationLevel:(NSUInteger)mip
           destinationOrigin:MTLOriginMake(0, 0, 0)];
        [blit endEncoding];
        [command commit];
        [command waitUntilCompleted];
        if (command.error) NSLog(@"ns: compressed texture upload failed: %@", command.error);
#ifndef ENABLE_ARC
        [staging release];
#endif
    }
}

static void mtl_v2_texture_upload(u32 tex, i32 mip, i32 layer, const void *data, u64 size) {
    if (!tex || tex >= _state.texture_count || !data || size == 0 || mip < 0 || layer < 0) return;
    gpu_texture_mtl *texture = &_state.textures[tex];
    NSUInteger width = MAX((NSUInteger)1, texture->width >> mip);
    NSUInteger height = MAX((NSUInteger)1, texture->height >> mip);
    NSUInteger depth = texture->type == TEXTURE_3D
                           ? MAX((NSUInteger)1, texture->depth >> mip)
                           : 1;
    NSUInteger row = (NSUInteger)gpu_pixel_format_row_pitch(texture->format, (i32)width, 1);
    NSUInteger image = (NSUInteger)gpu_pixel_format_surface_pitch(texture->format, (i32)width, (i32)height, 1);
    // A block-compressed format's row is a row of blocks and its image the
    // rows of blocks of one slice (gpu_pixel_format_row_pitch). A private
    // texture (every block-compressed one) is filled by a blit.
    if (texture->texture.storageMode == MTLStorageModePrivate) {
        mtl_v2_texture_upload_private(texture, mip, layer, data, size, width, height, depth, row, image);
        return;
    }
    MTLRegion region = texture->type == TEXTURE_3D
                           ? MTLRegionMake3D(0, 0, 0, width, height, depth)
                           : MTLRegionMake2D(0, 0, width, height);
    // bytesPerImage is the distance between slices of a 3D texture. Metal
    // requires 0 for every other type; `slice` already selects that image.
    // An iOS device applies a nonzero value to block-compressed formats as a
    // pixel-row stride, so a tightly packed ASTC or BC surface is stored torn
    // or blank.
    if (texture->type != TEXTURE_3D) image = 0;
    [texture->texture replaceRegion:region
                       mipmapLevel:(NSUInteger)mip
                             slice:(NSUInteger)layer
                         withBytes:data
                       bytesPerRow:row
                     bytesPerImage:image];
}

static ns_bool mtl_v2_texture_format_supported(i32 format) {
    if (!_state.valid || !_state.device.device) return false;
    if (mtl_block_compressed((gpu_pixel_format)format)) {
        return mtl_block_format_supported((gpu_pixel_format)format);
    }
    return _mtl_pixel_format((gpu_pixel_format)format) != MTLPixelFormatInvalid;
}

static ns_bool mtl_v2_texture_generate_mipmaps(u32 tex) {
    if (!_state.valid || !tex || tex >= _state.texture_count || _state.cmd_encoder != nil) return false;
    gpu_texture_mtl *t = &_state.textures[tex];
    if (!t->texture || t->texture.mipmapLevelCount <= 1 || t->sample_count != 1 ||
        t->transient_render_target || mtl_block_compressed(t->format)) return false;
    if (t->format == PIXELFORMAT_DEPTH || t->format == PIXELFORMAT_DEPTH16 ||
        t->format == PIXELFORMAT_DEPTH_STENCIL) return false;
    mtl_v2_ensure_frame();
    if (_state.blit_encoder) mtl_v2_mem_copy_end();
    if (_state.cmd_buffer == nil) return false;
    id<MTLBlitCommandEncoder> blit = mtl_blit_encoder(_state.cmd_buffer);
    mtl_v2_label_encoder(blit, "generate mipmaps");
    [blit generateMipmapsForTexture:t->texture];
    [blit endEncoding];
    return true;
}

static ns_bool mtl_v2_texture_copy_from_buffer(u32 tex, i32 mip, i32 layer,
                                               u32 src_slot, u64 src_offset,
                                               u32 row_pitch, u32 image_pitch) {
    if (!_state.valid || !tex || tex >= _state.texture_count || _state.cmd_encoder != nil) return false;
    if (src_slot >= GPU_RESOURCE_POOL_SIZE || !_state.v2_memory[src_slot]) return false;
    gpu_texture_mtl *t = &_state.textures[tex];
    if (!t->texture || mip < 0 || (NSUInteger)mip >= t->texture.mipmapLevelCount || layer < 0) return false;
    if (t->type != TEXTURE_3D && (NSUInteger)layer >= t->texture.arrayLength) return false;
    NSUInteger width = MAX((NSUInteger)1, t->width >> mip);
    NSUInteger height = MAX((NSUInteger)1, t->height >> mip);
    NSUInteger depth = t->type == TEXTURE_3D ? MAX((NSUInteger)1, t->depth >> mip) : 1;
    NSUInteger row = row_pitch ? (NSUInteger)row_pitch
                               : (NSUInteger)gpu_pixel_format_row_pitch(t->format, (i32)width, 1);
    NSUInteger image = image_pitch ? (NSUInteger)image_pitch
                                   : row * (NSUInteger)gpu_pixel_format_row_count(t->format, (i32)height);
    u64 buf_size = _state.v2_memory_size[src_slot];
    if (src_offset > buf_size || (u64)image * (u64)depth > buf_size - src_offset) return false;
    mtl_v2_ensure_frame();
    if (_state.blit_encoder) mtl_v2_mem_copy_end();
    if (_state.cmd_buffer == nil) return false;
    id<MTLBlitCommandEncoder> blit = mtl_blit_encoder(_state.cmd_buffer);
    mtl_v2_label_encoder(blit, "copy buffer to texture");
    [blit copyFromBuffer:_state.v2_memory[src_slot]
            sourceOffset:(NSUInteger)src_offset
       sourceBytesPerRow:row
     sourceBytesPerImage:image
              sourceSize:MTLSizeMake(width, height, depth)
               toTexture:t->texture
        destinationSlice:(NSUInteger)layer
        destinationLevel:(NSUInteger)mip
       destinationOrigin:MTLOriginMake(0, 0, 0)];
    [blit endEncoding];
    return true;
}

static void mtl_v2_texture_destroy(u32 tex) {
    if (!tex || tex >= GPU_RESOURCE_POOL_SIZE) return;
#ifndef ENABLE_ARC
    [_state.textures[tex].texture release];
#endif
    memset(&_state.textures[tex], 0, sizeof(_state.textures[tex]));
}

// Desktop/video/AR service bridge. The ns API still sees an ordinary bindless
// texture. Pin the producer's pixel buffer until the current command buffer
// completes, so its IOSurface cannot be recycled beneath an in-flight draw.
// `plane` is -1 for a packed buffer, otherwise the plane of a planar one.
static ns_bool mtl_import_pixel(u32 slot, CVPixelBufferRef pixel, i32 plane, const char *name) {
    if (!slot || slot >= _state.texture_count || !pixel || !_state.cmd_buffer || !_state.device.device) return false;
    OSType type = CVPixelBufferGetPixelFormatType(pixel);
    MTLPixelFormat metal = MTLPixelFormatInvalid;
    gpu_pixel_format format = PIXELFORMAT_NONE;
    size_t width = CVPixelBufferGetWidth(pixel);
    size_t height = CVPixelBufferGetHeight(pixel);
    if (plane >= 0) {
        if (!CVPixelBufferIsPlanar(pixel) || (size_t)plane >= CVPixelBufferGetPlaneCount(pixel)) return false;
        width = CVPixelBufferGetWidthOfPlane(pixel, (size_t)plane);
        height = CVPixelBufferGetHeightOfPlane(pixel, (size_t)plane);
    }
    switch (type) {
    case kCVPixelFormatType_32BGRA:
        if (plane < 0) { metal = MTLPixelFormatBGRA8Unorm; format = PIXELFORMAT_BGRA8; }
        break;
    case kCVPixelFormatType_420YpCbCr8BiPlanarFullRange:
    case kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange:
        if (plane == 0) { metal = MTLPixelFormatR8Unorm; format = PIXELFORMAT_R8; }
        if (plane == 1) { metal = MTLPixelFormatRG8Unorm; format = PIXELFORMAT_RG8; }
        break;
    case kCVPixelFormatType_DepthFloat32:
    case kCVPixelFormatType_OneComponent32Float:
        if (plane < 0) { metal = MTLPixelFormatR32Float; format = PIXELFORMAT_R32F; }
        break;
    case kCVPixelFormatType_DepthFloat16:
    case kCVPixelFormatType_OneComponent16Half:
        if (plane < 0) { metal = MTLPixelFormatR16Float; format = PIXELFORMAT_R16F; }
        break;
    case kCVPixelFormatType_OneComponent8:
        if (plane < 0) { metal = MTLPixelFormatR8Unorm; format = PIXELFORMAT_R8; }
        break;
    default:
        break;
    }
    if (metal == MTLPixelFormatInvalid) return false;
    CVMetalTextureRef view = NULL;
    if (!_state.pixel_buffer_cache && CVMetalTextureCacheCreate(NULL, NULL, _state.device.device, NULL, &_state.pixel_buffer_cache) != kCVReturnSuccess) return false;
    CVReturn result = CVMetalTextureCacheCreateTextureFromImage(NULL, _state.pixel_buffer_cache, pixel, NULL,
        metal, width, height, plane < 0 ? 0 : (size_t)plane, &view);
    if (result != kCVReturnSuccess || !view) return false;
    id<MTLTexture> texture = CVMetalTextureGetTexture(view);
    texture.label = [NSString stringWithUTF8String:name ?: "imported pixel buffer"];
#ifndef ENABLE_ARC
    [texture retain];
    [_state.textures[slot].texture release];
#endif
    _state.textures[slot] = (gpu_texture_mtl){
        .texture = texture, .width = texture.width, .height = texture.height, .depth = 1,
        .format = format, .type = TEXTURE_2D,
        .resource_options = MTLResourceStorageModeShared,
    };
    CVPixelBufferRetain(pixel);
    [_state.cmd_buffer addCompletedHandler:^(id<MTLCommandBuffer> completed) {
        (void)completed; CFRelease(view); CVPixelBufferRelease(pixel);
    }];
    return true;
}

ns_bool gpu_metal_import_pixel_buffer(u32 slot, void *value, const char *name) {
    if (!value || CVPixelBufferGetPixelFormatType((CVPixelBufferRef)value) != kCVPixelFormatType_32BGRA) return false;
    return mtl_import_pixel(slot, (CVPixelBufferRef)value, -1, name ? name : "desktop captured window");
}

ns_bool gpu_metal_import_pixel_plane(u32 slot, void *value, i32 plane, const char *name) {
    return mtl_import_pixel(slot, (CVPixelBufferRef)value, plane, name);
}

static u32 mtl_v2_sampler_create(i32 min_filter, i32 mag_filter, i32 mip_filter,
                                 i32 wrap_u, i32 wrap_v, i32 wrap_w,
                                 i32 compare_func, i32 max_anisotropy) {
    if (_state.sampler_count >= GPU_RESOURCE_POOL_SIZE) return 0;
    MTLSamplerDescriptor *desc = [MTLSamplerDescriptor new];
    desc.minFilter = min_filter == FILTER_NEAREST ? MTLSamplerMinMagFilterNearest : MTLSamplerMinMagFilterLinear;
    desc.magFilter = mag_filter == FILTER_NEAREST ? MTLSamplerMinMagFilterNearest : MTLSamplerMinMagFilterLinear;
    desc.mipFilter = mip_filter == FILTER_NEAREST ? MTLSamplerMipFilterNearest
                                                  : (mip_filter == FILTER_LINEAR ? MTLSamplerMipFilterLinear : MTLSamplerMipFilterNotMipmapped);
    desc.sAddressMode = wrap_u == WRAP_REPEAT ? MTLSamplerAddressModeRepeat
                                              : (wrap_u == WRAP_MIRRORED_REPEAT ? MTLSamplerAddressModeMirrorRepeat : MTLSamplerAddressModeClampToEdge);
    desc.tAddressMode = wrap_v == WRAP_REPEAT ? MTLSamplerAddressModeRepeat
                                              : (wrap_v == WRAP_MIRRORED_REPEAT ? MTLSamplerAddressModeMirrorRepeat : MTLSamplerAddressModeClampToEdge);
    desc.rAddressMode = wrap_w == WRAP_REPEAT ? MTLSamplerAddressModeRepeat
                                              : (wrap_w == WRAP_MIRRORED_REPEAT ? MTLSamplerAddressModeMirrorRepeat : MTLSamplerAddressModeClampToEdge);
    desc.compareFunction = _mtl_compare_function((gpu_compare_func)compare_func);
    desc.maxAnisotropy = (NSUInteger)(max_anisotropy > 0 ? max_anisotropy : 1);
    id<MTLSamplerState> sampler = [_state.device.device newSamplerStateWithDescriptor:desc];
#ifndef ENABLE_ARC
    [desc release];
#endif
    if (!sampler) return 0;
    u32 id = _state.sampler_count++;
    _state.samplers[id] = (gpu_sampler_mtl){
        .sampler = sampler,
        .min_filter = (gpu_filter)min_filter,
        .mag_filter = (gpu_filter)mag_filter,
        .mip_filter = (gpu_filter)mip_filter,
        .wrap_u = (gpu_wrap)wrap_u,
        .wrap_v = (gpu_wrap)wrap_v,
        .wrap_w = (gpu_wrap)wrap_w,
    };
    return id;
}

static void mtl_v2_sampler_destroy(u32 smp) {
    if (!smp || smp >= GPU_RESOURCE_POOL_SIZE) return;
#ifndef ENABLE_ARC
    [_state.samplers[smp].sampler release];
#endif
    memset(&_state.samplers[smp], 0, sizeof(_state.samplers[smp]));
}

static bool mtl_source_uses(const char *source, const char *symbol) {
    return source && strstr(source, symbol) != NULL;
}

// Metal's shader-validation device (MTL_SHADER_VALIDATION=1, or Xcode's
// Shader Validation option) crashes inside newBinaryArchiveWithDescriptor
// when it loads an archive that already holds pipelines. The archives are only
// a compile cache, so a validated run compiles every pipeline instead.
static bool mtl_shader_validation(void) {
    static int validation = -1;
    if (validation < 0) {
        const char *env = getenv("MTL_SHADER_VALIDATION");
        NSString *device = _state.device.device ? NSStringFromClass([_state.device.device class]) : nil;
        validation = (env && env[0] && strcmp(env, "0") != 0) ||
                     (device && [device rangeOfString:@"GPUDebug"].location != NSNotFound);
    }
    return validation == 1;
}

// Open the shader's archive, loading the entry storage already holds. A cache
// that cannot be read is not an error: the archive starts empty and the
// pipelines it gains are serialized over the unusable entry.
static void mtl_shader_cache_open(gpu_shader_mtl *record, const char *name, u64 hash) {
    record->cache_name[0] = '\0';
    record->cache_hash = hash;
    record->archive = nil;
    if (!name || !name[0] || !mtl_cache_available() || mtl_shader_validation()) return;
    snprintf(record->cache_name, sizeof(record->cache_name), "%s", name);

    NSString *entry = mtl_cache_copy_path(record->cache_name, hash);
    if (!entry) {
        // No app data directory: storage_init was never called.
        record->cache_name[0] = '\0';
        return;
    }
    MTLBinaryArchiveDescriptor *desc = [MTLBinaryArchiveDescriptor new];
    if ([[NSFileManager defaultManager] fileExistsAtPath:entry]) {
        desc.url = [NSURL fileURLWithPath:entry];
    }
    NSError *error = nil;
    record->archive = [_state.device.device newBinaryArchiveWithDescriptor:desc error:&error];
    if (!record->archive && desc.url) {
        // An archive written by another OS or GPU is rejected on load; start over.
        desc.url = nil;
        error = nil;
        record->archive = [_state.device.device newBinaryArchiveWithDescriptor:desc error:&error];
    }
#ifndef ENABLE_ARC
    [desc release];
#endif
    if (!record->archive) record->cache_name[0] = '\0';
}

// True the first time this run asks for the current render state, which is the
// only time the archive is worth consulting.
static bool mtl_archive_first_use(gpu_shader_mtl *shader, const gpu_mtl_pipeline_key *key_ref) {
    gpu_mtl_pipeline_key key = *key_ref;
    for (u32 i = 0; i < shader->archive_key_count; ++i) {
        if (memcmp(&shader->archive_keys[i], &key, sizeof(key)) == 0) return false;
    }
    if (shader->archive_key_count >= GPU_MTL_ARCHIVE_KEY_SLOTS) return false;
    shader->archive_keys[shader->archive_key_count++] = key;
    return true;
}

// Serialize the archive over its storage entry. MTLBinaryArchive refuses to
// write onto an existing file, so it writes beside the entry and storage moves
// the result into place (performed asynchronously on mtl_cache_queue).

// The NS compiler packs a source snapshot and a static site table into a
// comment. Only the binary buffer is needed to inspect a saved invocation.
static gpu_frame_debug mtl_frame_debug_map(const char *source, const char *marker) {
    gpu_frame_debug result = {0};
    const char *p = strstr(source, marker);
    if (!p) return result;
    char *end = NULL;
    unsigned long stride = strtoul(p + strlen(marker), &end, 10);
    if (stride < 3 || stride > 256 || *end != ' ') return result;
    p = end + 1;
    size_t length = strspn(p, "0123456789abcdef");
    if (!length || length % 2 || length > 2 * 1024 * 1024) return result;
    result.stride = (u32)stride;
    result.map = malloc(length / 2);
    if (!result.map) return result;
    result.length = (u32)(length / 2);
    for (u32 i = 0; i < result.length; ++i) {
        int a = p[2 * i], b = p[2 * i + 1];
        result.map[i] = (u8)(((a >= 'a' ? a - 'a' + 10 : a - '0') << 4) |
                              (b >= 'a' ? b - 'a' + 10 : b - '0'));
    }
    return result;
}

static u32 mtl_v2_shader_graphics_create(const char *vs_src, const char *fs_src,
                                         const char *vs_entry, const char *fs_entry,
                                         const char *name, u64 hash) {
    if (!vs_src || !fs_src || !vs_entry || !fs_entry ||
        _state.shader_count >= GPU_RESOURCE_POOL_SIZE) return 0;
    id<MTLLibrary> vertex_lib = _mtl_library_from_code(ns_str_cstr(vs_src));
    id<MTLLibrary> fragment_lib = _mtl_library_from_code(ns_str_cstr(fs_src));
    id<MTLFunction> vertex_func = vertex_lib
                                      ? [vertex_lib newFunctionWithName:[NSString stringWithUTF8String:vs_entry]]
                                      : nil;
    id<MTLFunction> fragment_func = fragment_lib
                                        ? [fragment_lib newFunctionWithName:[NSString stringWithUTF8String:fs_entry]]
                                        : nil;
    if (!vertex_lib || !fragment_lib || !vertex_func || !fragment_func) {
#ifndef ENABLE_ARC
        [vertex_func release];
        [fragment_func release];
        [vertex_lib release];
        [fragment_lib release];
#endif
        return 0;
    }
    u32 id = _state.shader_count++;
    gpu_shader_mtl *record = &_state.shaders[id];
    u32 gen = record->generation;
    *record = (gpu_shader_mtl){
        .vertex_lib = vertex_lib,
        .fragment_lib = fragment_lib,
        .vertex_func = vertex_func,
        .fragment_func = fragment_func,
        .generation = gen,
    };
    mtl_shader_cache_open(record, name, hash);
    record->uses_root = mtl_source_uses(vs_src, "ns_root") || mtl_source_uses(fs_src, "ns_root");
    record->records_vertices = mtl_source_uses(vs_src, "ns_frame_mesh [[buffer(2)]]");
    record->debug_vs = mtl_frame_debug_map(vs_src, "// NSDBG1V ");
    record->debug_fs = mtl_frame_debug_map(fs_src, "// NSDBG1F ");
    if (record->records_vertices || record->debug_fs.stride) _state.frame_instrumented = true;
    record->frame_discard = record->records_vertices && mtl_source_uses(fs_src, "discard_fragment(");
    record->frame_depth_output = record->records_vertices && mtl_source_uses(fs_src, "[[depth(");
    record->uses_read_texture = mtl_source_uses(vs_src, "ns_read_texture") || mtl_source_uses(fs_src, "ns_read_texture");
    record->uses_write_texture = mtl_source_uses(vs_src, "ns_write_texture") || mtl_source_uses(fs_src, "ns_write_texture");
    record->uses_write_texture_secondary = mtl_source_uses(vs_src, "ns_secondary_write_texture") || mtl_source_uses(fs_src, "ns_secondary_write_texture");
    record->uses_texture_map = mtl_source_uses(vs_src, "ns_texture_map") || mtl_source_uses(fs_src, "ns_texture_map");
    record->uses_mask_map = mtl_source_uses(vs_src, "ns_mask_map") || mtl_source_uses(fs_src, "ns_mask_map");
    record->uses_texture_table = mtl_source_uses(fs_src, "ns_texture_table");
    record->uses_shadow_map = mtl_source_uses(vs_src, "ns_shadow_map") || mtl_source_uses(fs_src, "ns_shadow_map");
    return id;
}

static u32 mtl_v2_shader_compute_create(const char *src, const char *entry,
                                        const char *name, u64 hash) {
    if (_state.shader_count >= GPU_RESOURCE_POOL_SIZE) return 0;
    id<MTLLibrary> library = _mtl_library_from_code(ns_str_cstr(src));
    if (!library) return 0;
    id<MTLFunction> function = [library newFunctionWithName:[NSString stringWithUTF8String:entry]];
    gpu_shader_mtl record = {0};
    mtl_shader_cache_open(&record, name, hash);

    id<MTLComputePipelineState> pipeline = nil;
    NSError *error = nil;
    if (function) {
        MTLComputePipelineDescriptor *desc = [MTLComputePipelineDescriptor new];
        desc.computeFunction = function;
        if (record.archive) {
            // Ask the archive alone first: a hit is the whole point of the
            // cache, and a miss has to be told apart from it so the compiled
            // pipeline can be recorded.
            desc.binaryArchives = @[record.archive];
            pipeline = [_state.device.device newComputePipelineStateWithDescriptor:desc
                                                                           options:MTLPipelineOptionFailOnBinaryArchiveMiss
                                                                        reflection:NULL
                                                                             error:&error];
        }
        if (!pipeline) {
            error = nil;
            pipeline = [_state.device.device newComputePipelineStateWithDescriptor:desc
                                                                           options:MTLPipelineOptionNone
                                                                        reflection:NULL
                                                                             error:&error];
            if (pipeline && record.archive) {
                mtl_shader_cache_store_compute_async(record.archive, record.cache_name, record.cache_hash, desc);
            }
        }
#ifndef ENABLE_ARC
        [desc release];
#endif
    }
    if (!pipeline) {
        NSLog(@"Failed to create v2 compute shader: %@", error);
#ifndef ENABLE_ARC
        [record.archive release];
        [function release];
        [library release];
#endif
        return 0;
    }
    u32 id = _state.shader_count++;
    record.generation = _state.shaders[id].generation;
    record.compute_lib = library;
    record.compute_func = function;
    record.compute_pso = pipeline;
    record.debug_cs = mtl_frame_debug_map(src, "// NSDBG1C ");
    record.fixed_workgroup = strstr(src, NS_WORKGROUP_METAL_MARKER) != NULL;
    record.uses_root = mtl_source_uses(src, "ns_root");
    record.uses_read_texture = mtl_source_uses(src, "ns_read_texture");
    record.uses_texture_map = mtl_source_uses(src, "ns_texture_map");
    record.uses_write_texture = mtl_source_uses(src, "ns_write_texture");
    record.uses_write_texture_secondary = mtl_source_uses(src, "ns_secondary_write_texture");
    _state.shaders[id] = record;
    return id;
}

static void mtl_v2_shader_destroy(u32 shader) {
    if (!shader || shader >= GPU_RESOURCE_POOL_SIZE) return;
    gpu_shader_mtl *record = &_state.shaders[shader];
    pthread_mutex_lock(&_mtl_pso_lock);
    u32 next_gen = record->generation + 1;
    free(record->debug_vs.map);
    free(record->debug_fs.map);
    free(record->debug_cs.map);
#ifndef ENABLE_ARC
    [record->vertex_func release];
    [record->fragment_func release];
    [record->vertex_lib release];
    [record->fragment_lib release];
    [record->compute_pso release];
    [record->compute_func release];
    [record->compute_lib release];
    for (u32 i = 0; i < record->v2_pso_count; ++i) [record->v2_psos[i].pso release];
    [record->archive release];
#endif
    memset(record, 0, sizeof(*record));
    record->generation = next_gen;
    pthread_mutex_unlock(&_mtl_pso_lock);
}

static void mtl_v2_ensure_frame(void) {
    if (_state.cmd_buffer == nil) gpu_mtl_begin_cmd_buffer();
}

// A pass label reaches the capture through the encoder name: Metal's frame
// debugger lists encoders by label, so naming them turns the capture navigator
// into the render graph.
static void mtl_v2_label_encoder(id<MTLCommandEncoder> encoder, const char *label) {
    if (encoder && label && label[0]) {
        NSString *name = [NSString stringWithUTF8String:label];
        encoder.label = name;
        if (frame_labels && frame_labels.count && name) frame_labels[frame_labels.count - 1] = name;
    }
}

static NSUInteger mtl_v2_attachment_slice(gpu_texture_mtl *texture, i32 layer) {
    if (!texture || texture->type != TEXTURE_ARRAY || texture->depth == 0) return 0;
    if (layer <= 0) return 0;
    NSUInteger idx = (NSUInteger)layer;
    return idx < texture->depth ? idx : texture->depth - 1;
}

static void mtl_frame_pass(MTLRenderPassDescriptor *desc) {
    if (!_state.frame_instrumented) return;
    u32 *r = _state.frame_raster;
    r[27] = 0;
    if (![MTLCaptureManager sharedCaptureManager].isCapturing) return;
    memset(r, 0, sizeof(_state.frame_raster));
    MTLRenderPassColorAttachmentDescriptor *color = desc.colorAttachments[0];
    id<MTLTexture> target = color.texture ?: desc.depthAttachment.texture;
    r[2] = r[6] = (u32)target.width;
    r[3] = r[7] = (u32)target.height;
    r[8] = (u32)color.loadAction;
    r[9] = (u32)desc.depthAttachment.loadAction;
    r[10] = (u32)desc.stencilAttachment.loadAction;
    MTLClearColor clear = color.clearColor;
    float values[] = {clear.red, clear.green, clear.blue, clear.alpha, desc.depthAttachment.clearDepth};
    memcpy(r + 11, values, sizeof(values));
    r[16] = desc.stencilAttachment.clearStencil;
    r[17] = _state.v2_pass_sample_count;
    r[26] = (u32)color.slice;
    r[27] = 0x50485831; // PHX1
}

static void mtl_v2_pass_begin(const char *label,
                              u32 color0, u32 color1, u32 color2, u32 color3,
                              u32 depth, i32 layer, u32 load_flags, gpu_color clear, f32 depth_clear) {
    mtl_v2_ensure_frame();
    if (_state.blit_encoder) mtl_v2_mem_copy_end();
    if (_state.cmd_buffer == nil || _state.cmd_encoder != nil) return;
    u32 colors[4] = {color0, color1, color2, color3};
    MTLRenderPassDescriptor *desc = [MTLRenderPassDescriptor renderPassDescriptor];
    memset(_state.v2_pass_colors, 0, sizeof(_state.v2_pass_colors));
    _state.v2_pass_depth = MTLPixelFormatInvalid;
    _state.v2_pass_stencil = MTLPixelFormatInvalid;
    _state.v2_pass_sample_count = 1;
    _state.v2_pass_depth_test = true;
    for (u32 i = 0; i < 4; ++i) {
        if (!colors[i] || colors[i] >= _state.texture_count) continue;
        gpu_texture_mtl *texture = &_state.textures[colors[i]];
        desc.colorAttachments[i].texture = texture->texture;
        desc.colorAttachments[i].slice = mtl_v2_attachment_slice(texture, layer);
        desc.colorAttachments[i].storeAction = texture->transient_render_target
                                                   ? MTLStoreActionDontCare
                                                   : MTLStoreActionStore;
        desc.colorAttachments[i].loadAction = _mtl_load_action((gpu_load_action)((load_flags >> (i * 2)) & 3));
        desc.colorAttachments[i].clearColor = MTLClearColorMake(clear.r, clear.g, clear.b, clear.a);
        _state.v2_pass_colors[i] = _mtl_pixel_format(texture->format);
    }
    if (depth && depth < _state.texture_count) {
        gpu_texture_mtl *texture = &_state.textures[depth];
        desc.depthAttachment.texture = texture->texture;
        desc.depthAttachment.slice = mtl_v2_attachment_slice(texture, layer);
        desc.depthAttachment.storeAction = texture->transient_render_target
                                               ? MTLStoreActionDontCare
                                               : MTLStoreActionStore;
        desc.depthAttachment.loadAction = _mtl_load_action((gpu_load_action)((load_flags >> 8) & 3));
        desc.depthAttachment.clearDepth = depth_clear;
        _state.v2_pass_depth = _mtl_pixel_format(texture->format);
    }
    if (frame_buffers) mtl_time_render(desc);
    _state.cmd_encoder = [_state.cmd_buffer renderCommandEncoderWithDescriptor:desc];
    mtl_frame_pass(desc);
    mtl_v2_label_encoder(_state.cmd_encoder, label);
}

static void mtl_v2_pass_begin_msaa(const char *label,
                                   u32 color_msaa, u32 color_resolve, u32 depth_msaa,
                                   u32 load_flags, gpu_color clear, f32 depth_clear) {
    mtl_v2_ensure_frame();
    if (_state.blit_encoder) mtl_v2_mem_copy_end();
    if (_state.cmd_buffer == nil || _state.cmd_encoder != nil) return;
    if (!color_msaa || color_msaa >= _state.texture_count ||
        !color_resolve || color_resolve >= _state.texture_count) return;
    gpu_texture_mtl *msaa = &_state.textures[color_msaa];
    gpu_texture_mtl *resolve = &_state.textures[color_resolve];
    if (!msaa->texture || !resolve->texture) return;
    if (msaa->sample_count <= 1 || resolve->sample_count != 1) return;
    if (msaa->width != resolve->width || msaa->height != resolve->height ||
        msaa->format != resolve->format) return;
    gpu_texture_mtl *depth = NULL;
    if (depth_msaa) {
        if (depth_msaa >= _state.texture_count) return;
        depth = &_state.textures[depth_msaa];
        if (!depth->texture || depth->sample_count != msaa->sample_count ||
            depth->width != msaa->width || depth->height != msaa->height) return;
    }

    MTLRenderPassDescriptor *desc = [MTLRenderPassDescriptor renderPassDescriptor];
    memset(_state.v2_pass_colors, 0, sizeof(_state.v2_pass_colors));
    _state.v2_pass_colors[0] = _mtl_pixel_format(msaa->format);
    _state.v2_pass_depth = MTLPixelFormatInvalid;
    _state.v2_pass_stencil = MTLPixelFormatInvalid;
    _state.v2_pass_sample_count = msaa->sample_count;
    _state.v2_pass_depth_test = true;

    desc.colorAttachments[0].texture = msaa->texture;
    desc.colorAttachments[0].resolveTexture = resolve->texture;
    desc.colorAttachments[0].storeAction = MTLStoreActionMultisampleResolve;
    desc.colorAttachments[0].loadAction = (((load_flags >> GPU_PASS_COLOR0_SHIFT) & GPU_PASS_LOAD_MASK) == LOAD_ACTION_DONTCARE)
                                             ? MTLLoadActionDontCare
                                             : MTLLoadActionClear;
    desc.colorAttachments[0].clearColor = MTLClearColorMake(clear.r, clear.g, clear.b, clear.a);

    if (depth) {
        desc.depthAttachment.texture = depth->texture;
        desc.depthAttachment.storeAction = MTLStoreActionDontCare;
        desc.depthAttachment.loadAction = (((load_flags >> GPU_PASS_DEPTH_SHIFT) & GPU_PASS_LOAD_MASK) == LOAD_ACTION_DONTCARE)
                                              ? MTLLoadActionDontCare
                                              : MTLLoadActionClear;
        desc.depthAttachment.clearDepth = depth_clear;
        _state.v2_pass_depth = _mtl_pixel_format(depth->format);
    }

    if (frame_buffers) mtl_time_render(desc);
    _state.cmd_encoder = [_state.cmd_buffer renderCommandEncoderWithDescriptor:desc];
    mtl_frame_pass(desc);
    mtl_v2_label_encoder(_state.cmd_encoder, label);
}

static id<MTLTexture> mtl_v2_screen_depth_stencil(NSUInteger width, NSUInteger height) {
    id<MTLTexture> target = _state.screen_depth_stencil;
#if TARGET_OS_OSX
    if (mtl_output_slot) target = mtl_output_depths[@(mtl_output_slot)];
#endif
    if (target && target.width == width && target.height == height) return target;
    if (width == 0 || height == 0) return nil;
    MTLTextureDescriptor *desc = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatDepth32Float_Stencil8
                                                                                     width:width
                                                                                    height:height
                                                                                 mipmapped:NO];
    desc.usage = MTLTextureUsageRenderTarget;
    desc.storageMode = MTLStorageModePrivate;
    target = [_state.device.device newTextureWithDescriptor:desc];
    target.label = @"screen depth stencil";
#if TARGET_OS_OSX
    if (mtl_output_slot) {
        mtl_output_depths[@(mtl_output_slot)] = target;
#ifndef ENABLE_ARC
        [target release];
#endif
        return mtl_output_depths[@(mtl_output_slot)];
    }
#endif
#ifndef ENABLE_ARC
    [_state.screen_depth_stencil release];
#endif
    _state.screen_depth_stencil = target;
    return _state.screen_depth_stencil;
}

static void mtl_v2_screen_pass_begin(const char *label, gpu_color clear, ns_bool depth, f32 depth_clear) {
    mtl_v2_ensure_frame();
    if (_state.blit_encoder) mtl_v2_mem_copy_end();
    if (_state.cmd_buffer == nil || _state.cmd_encoder != nil) return;
    id<CAMetalDrawable> drawable = immersive_frame ? nil : gpu_mtl_current_drawable();
    id<MTLTexture> screen = immersive_frame ? immersive_color : drawable.texture;
    if (screen == nil) return;
    MTLRenderPassDescriptor *desc = [MTLRenderPassDescriptor renderPassDescriptor];
    desc.colorAttachments[0].texture = screen;
    desc.colorAttachments[0].slice = immersive_frame ? immersive_slice : 0;
    desc.colorAttachments[0].storeAction = MTLStoreActionStore;
    desc.colorAttachments[0].loadAction = _state.screen_pass_count++ == 0 ? MTLLoadActionClear : MTLLoadActionLoad;
    desc.colorAttachments[0].clearColor = MTLClearColorMake(clear.r, clear.g, clear.b, clear.a);
    memset(_state.v2_pass_colors, 0, sizeof(_state.v2_pass_colors));
    _state.v2_pass_colors[0] = screen.pixelFormat;
    _state.v2_pass_depth = MTLPixelFormatInvalid;
    _state.v2_pass_stencil = MTLPixelFormatInvalid;
    _state.v2_pass_sample_count = screen.sampleCount > 1 ? (u32)screen.sampleCount : 1;
    _state.v2_pass_depth_test = depth;
    // The immersive eye targets come from the compositor with their own depth
    // and no stencil plane, so stencil states draw unmasked there.
    id<MTLTexture> target = immersive_frame ? nil : mtl_v2_screen_depth_stencil(screen.width, screen.height);
    if (target) {
        bool first = _state.screen_pass_count == 1;
        desc.stencilAttachment.texture = target;
        desc.stencilAttachment.loadAction = first ? MTLLoadActionClear : MTLLoadActionLoad;
        desc.stencilAttachment.storeAction = MTLStoreActionStore;
        desc.stencilAttachment.clearStencil = 0;
        desc.depthAttachment.texture = target;
        desc.depthAttachment.storeAction = MTLStoreActionStore;
        desc.depthAttachment.clearDepth = depth_clear;
        if (depth && !_state.screen_depth_cleared) {
            desc.depthAttachment.loadAction = MTLLoadActionClear;
            _state.screen_depth_cleared = true;
        } else {
            desc.depthAttachment.loadAction = first ? MTLLoadActionDontCare : MTLLoadActionLoad;
        }
        _state.v2_pass_stencil = target.pixelFormat;
        _state.v2_pass_depth = target.pixelFormat;
    }
    if (immersive_depth) {
        _state.v2_pass_depth_test = true;
        desc.depthAttachment.texture = immersive_depth;
        desc.depthAttachment.slice = immersive_slice;
        desc.depthAttachment.loadAction = _state.screen_pass_count == 1 ? MTLLoadActionClear : MTLLoadActionLoad;
        desc.depthAttachment.storeAction = MTLStoreActionStore;
        desc.depthAttachment.clearDepth = 0.0;
        _state.v2_pass_depth = immersive_depth.pixelFormat;
    }
    if (frame_buffers) mtl_time_render(desc);
    _state.cmd_encoder = [_state.cmd_buffer renderCommandEncoderWithDescriptor:desc];
    mtl_frame_pass(desc);
    mtl_v2_label_encoder(_state.cmd_encoder, label);
}

static void mtl_v2_pass_end(void) {
    if (_state.cmd_encoder) {
        [_state.cmd_encoder endEncoding];
        _state.cmd_encoder = nil;
    }
}

static void mtl_v2_set_shader(u32 shader) {
    _state.v2_shader = shader;
}

static void mtl_v2_set_state(const gpu_v2_state_desc *desc) {
    if (desc) _state.v2_render_state = *desc;
}

static void mtl_v2_set_stencil_ref(u32 ref) {
    _state.v2_stencil_ref = ref;
}

static void mtl_v2_set_root(u32 slot, u64 offset, gpu_addr addr) {
    ns_unused(addr);
    if (slot >= GPU_RESOURCE_POOL_SIZE || !_state.v2_memory[slot]) return;
    _state.v2_root_buffer = _state.v2_memory[slot];
    _state.v2_root_offset = offset;
}

static void mtl_v2_set_storage(u32 binding, u32 slot, u64 offset, gpu_addr addr) {
    ns_unused(addr);
    if (binding < GPU_MTL_STORAGE_BINDING_BASE ||
        binding - GPU_MTL_STORAGE_BINDING_BASE >= _state.v2_storage_slot_count ||
        slot >= GPU_RESOURCE_POOL_SIZE || !_state.v2_memory[slot]) return;
    u32 index = binding - GPU_MTL_STORAGE_BINDING_BASE;
    _state.v2_storage_buffers[index] = _state.v2_memory[slot];
    _state.v2_storage_offsets[index] = offset;
}

static void mtl_v2_set_texture_table(const u32 *textures, u32 count) {
    memcpy(_state.v2_texture_table, textures, sizeof(_state.v2_texture_table));
    _state.v2_texture_table_count = count < GPU_TEXTURE_TABLE_SIZE ? count : GPU_TEXTURE_TABLE_SIZE;
}

// The table follows the three fixed fragment textures (shadow, map, mask).
#define GPU_MTL_TEXTURE_TABLE_BASE 3

static void mtl_v2_bind_texture_table(id<MTLRenderCommandEncoder> encoder) {
    id<MTLTexture> fallback = nil;
    for (u32 i = 0; i < GPU_TEXTURE_TABLE_SIZE && !fallback; ++i) {
        u32 index = _state.v2_texture_table[i];
        if (index && index < _state.texture_count) fallback = _state.textures[index].texture;
    }
    if (!fallback) return;
    // Only the entries the caller passed: a slot past them is one the shader
    // does not declare, and a texture bound there is one the GPU never reads.
    const u32 count = _state.v2_texture_table_count;
    if (count == 0) return;
    id<MTLTexture> table[GPU_TEXTURE_TABLE_SIZE];
    for (u32 i = 0; i < count; ++i) {
        u32 index = _state.v2_texture_table[i];
        id<MTLTexture> texture = index && index < _state.texture_count ? _state.textures[index].texture : nil;
        table[i] = texture ? texture : fallback;
    }
    [encoder setFragmentTextures:table withRange:NSMakeRange(GPU_MTL_TEXTURE_TABLE_BASE, count)];
}

static void mtl_v2_bind_root(gpu_shader_mtl *shader, id<MTLCommandEncoder> encoder, bool compute) {
    if (!shader) return;
    if (compute) {
        id<MTLComputeCommandEncoder> compute_encoder = (id<MTLComputeCommandEncoder>)encoder;
        if (shader->uses_root && _state.v2_root_buffer) [compute_encoder setBuffer:_state.v2_root_buffer offset:(NSUInteger)_state.v2_root_offset atIndex:0];
        for (u32 i = 0; i < _state.v2_storage_slot_count; ++i) {
            if (_state.v2_storage_buffers[i]) [compute_encoder setBuffer:_state.v2_storage_buffers[i] offset:(NSUInteger)_state.v2_storage_offsets[i] atIndex:GPU_MTL_STORAGE_BINDING_BASE + i];
        }
    } else {
        id<MTLRenderCommandEncoder> render_encoder = (id<MTLRenderCommandEncoder>)encoder;
        if (shader->uses_root && _state.v2_root_buffer) {
            [render_encoder setVertexBuffer:_state.v2_root_buffer offset:(NSUInteger)_state.v2_root_offset atIndex:0];
            [render_encoder setFragmentBuffer:_state.v2_root_buffer offset:(NSUInteger)_state.v2_root_offset atIndex:0];
        }
        for (u32 i = 0; i < _state.v2_storage_slot_count; ++i) {
            if (_state.v2_storage_buffers[i]) {
                [render_encoder setVertexBuffer:_state.v2_storage_buffers[i] offset:(NSUInteger)_state.v2_storage_offsets[i] atIndex:GPU_MTL_STORAGE_BINDING_BASE + i];
                [render_encoder setFragmentBuffer:_state.v2_storage_buffers[i] offset:(NSUInteger)_state.v2_storage_offsets[i] atIndex:GPU_MTL_STORAGE_BINDING_BASE + i];
            }
        }
        if (shader->uses_texture_table) mtl_v2_bind_texture_table(render_encoder);
    }
    if (!_state.v2_root_buffer) return;
    const f32 *words = (const f32 *)((const u8 *)[_state.v2_root_buffer contents] + _state.v2_root_offset);
    u32 texture0 = words[0] > 0.0f ? (u32)(words[0] + 0.5f) : 0;
    u32 texture1 = words[1] > 0.0f ? (u32)(words[1] + 0.5f) : 0;
    u32 texture2 = words[2] > 0.0f ? (u32)(words[2] + 0.5f) : 0;
    if (compute) {
        id<MTLComputeCommandEncoder> compute_encoder = (id<MTLComputeCommandEncoder>)encoder;
        if (shader->uses_read_texture && texture0 < _state.texture_count)
            [compute_encoder setTexture:_state.textures[texture0].texture atIndex:0];
        if (shader->uses_texture_map && texture0 < _state.texture_count)
            [compute_encoder setTexture:_state.textures[texture0].texture atIndex:2];
        if (shader->uses_write_texture && texture1 < _state.texture_count)
            [compute_encoder setTexture:_state.textures[texture1].texture atIndex:1];
        if (shader->uses_write_texture_secondary && texture2 < _state.texture_count)
            [compute_encoder setTexture:_state.textures[texture2].texture atIndex:15];
    } else {
        id<MTLRenderCommandEncoder> render_encoder = (id<MTLRenderCommandEncoder>)encoder;
        u32 shadow_tex = (shader->uses_texture_map || texture2 > 0) ? texture2 : texture0;
        if (shader->uses_shadow_map && shadow_tex < _state.texture_count)
            [render_encoder setFragmentTexture:_state.textures[shadow_tex].texture atIndex:0];
        if (shader->uses_texture_map && texture0 < _state.texture_count)
            [render_encoder setFragmentTexture:_state.textures[texture0].texture atIndex:1];
        if (shader->uses_mask_map && texture1 < _state.texture_count)
            [render_encoder setFragmentTexture:_state.textures[texture1].texture atIndex:2];
    }
}

// Build a Metal render pipeline descriptor from shader functions and a
// normalized pipeline key (depth/stencil fields ignored).
static MTLRenderPipelineDescriptor *mtl_v2_make_render_pipeline_desc(
    id<MTLFunction> vertex_func, id<MTLFunction> fragment_func,
    const gpu_mtl_pipeline_key *key) {
    MTLRenderPipelineDescriptor *desc = [MTLRenderPipelineDescriptor new];
    desc.vertexFunction = vertex_func;
    desc.fragmentFunction = fragment_func;
    desc.rasterSampleCount = (NSUInteger)(key->sample_count > 1 ? key->sample_count : 1);
    for (u32 i = 0; i < 4; ++i) {
        desc.colorAttachments[i].pixelFormat = key->colors[i];
        desc.colorAttachments[i].writeMask = (MTLColorWriteMask)key->state.color_mask;
        if (key->state.blend_preset != GPU_BLEND_OFF) {
            desc.colorAttachments[i].blendingEnabled = YES;
            desc.colorAttachments[i].rgbBlendOperation = MTLBlendOperationAdd;
            desc.colorAttachments[i].alphaBlendOperation = MTLBlendOperationAdd;
            if (key->state.blend_preset == GPU_BLEND_ADDITIVE) {
                desc.colorAttachments[i].sourceRGBBlendFactor = MTLBlendFactorSourceAlpha;
                desc.colorAttachments[i].destinationRGBBlendFactor = MTLBlendFactorOne;
            } else if (key->state.blend_preset == GPU_BLEND_PREMULTIPLIED) {
                desc.colorAttachments[i].sourceRGBBlendFactor = MTLBlendFactorOne;
                desc.colorAttachments[i].destinationRGBBlendFactor = MTLBlendFactorOneMinusSourceAlpha;
            } else {
                desc.colorAttachments[i].sourceRGBBlendFactor = MTLBlendFactorSourceAlpha;
                desc.colorAttachments[i].destinationRGBBlendFactor = MTLBlendFactorOneMinusSourceAlpha;
            }
            desc.colorAttachments[i].sourceAlphaBlendFactor = MTLBlendFactorOne;
            desc.colorAttachments[i].destinationAlphaBlendFactor = MTLBlendFactorOneMinusSourceAlpha;
        }
    }
    desc.depthAttachmentPixelFormat = key->depth;
    desc.stencilAttachmentPixelFormat = key->stencil;
    return desc;
}

static void mtl_v2_insert_pso_locked(gpu_shader_mtl *shader, const gpu_mtl_pipeline_key *key,
                                     id<MTLRenderPipelineState> pso) {
    for (u32 i = 0; i < shader->v2_pso_count; ++i) {
        if (memcmp(&shader->v2_psos[i].key, key, sizeof(*key)) == 0) return;
    }
    u32 slot = shader->v2_pso_count;
    if (slot < GPU_MTL_PSO_SLOTS) {
        shader->v2_pso_count++;
    } else {
        slot = shader->v2_pso_next;
        shader->v2_pso_next = (slot + 1) % GPU_MTL_PSO_SLOTS;
#ifndef ENABLE_ARC
        [shader->v2_psos[slot].pso release];
#endif
    }
#ifndef ENABLE_ARC
    [pso retain];
#endif
    shader->v2_psos[slot].key = *key;
    shader->v2_psos[slot].pso = pso;
}

// The pipeline for the current render state and pass formats, built on the
// shader's first draw under them and kept for later ones; nil on failure.
static id<MTLRenderPipelineState> mtl_v2_ensure_pipeline(gpu_shader_mtl *shader) {
    if (!shader || !shader->vertex_func || !shader->fragment_func) return nil;
    // Depth and stencil test, depth write and stencil op live in the
    // depth-stencil state, not the pipeline: states that differ only there
    // share one PSO.
    gpu_mtl_pipeline_key key;
    memset(&key, 0, sizeof(key));
    key.state = _state.v2_render_state;
    key.state.depth_compare = 0;
    key.state.depth_write = false;
    key.state.stencil_compare = 0;
    key.state.stencil_pass_op = 0;
    memcpy(key.colors, _state.v2_pass_colors, sizeof(key.colors));
    key.depth = _state.v2_pass_depth;
    key.stencil = _state.v2_pass_stencil;
    key.sample_count = _state.v2_pass_sample_count > 1 ? _state.v2_pass_sample_count : 1;

    pthread_mutex_lock(&_mtl_pso_lock);
    for (u32 i = 0; i < shader->v2_pso_count; ++i) {
        if (memcmp(&shader->v2_psos[i].key, &key, sizeof(key)) == 0) {
            id<MTLRenderPipelineState> hit = shader->v2_psos[i].pso;
            pthread_mutex_unlock(&_mtl_pso_lock);
            return hit;
        }
    }
    bool try_archive = shader->archive != nil && mtl_archive_first_use(shader, &key);
    pthread_mutex_unlock(&_mtl_pso_lock);

    MTLRenderPipelineDescriptor *desc = mtl_v2_make_render_pipeline_desc(shader->vertex_func, shader->fragment_func, &key);
    NSError *error = nil;
    id<MTLRenderPipelineState> pso = nil;
    if (try_archive) {
        // Ask the archive alone first: a hit skips the compile, and a miss has
        // to be told apart from it so the compiled pipeline can be recorded.
        desc.binaryArchives = @[shader->archive];
        pso = [_state.device.device newRenderPipelineStateWithDescriptor:desc
                                                                 options:MTLPipelineOptionFailOnBinaryArchiveMiss
                                                              reflection:NULL
                                                                   error:&error];
        if (!pso) {
            error = nil;
            desc.binaryArchives = nil;
            pso = [_state.device.device newRenderPipelineStateWithDescriptor:desc error:&error];
            if (pso && shader->archive) {
                mtl_shader_cache_store_render_async(shader->archive, shader->cache_name, shader->cache_hash, desc);
            }
        }
    }
    if (!pso) {
        error = nil;
        desc.binaryArchives = nil;
        pso = [_state.device.device newRenderPipelineStateWithDescriptor:desc error:&error];
    }
    if (!pso) {
#ifndef ENABLE_ARC
        [desc release];
#endif
        NSLog(@"Failed to create v2 render pipeline: %@", error);
        return nil;
    }
    pthread_mutex_lock(&_mtl_pso_lock);
    mtl_v2_insert_pso_locked(shader, &key, pso);
    pthread_mutex_unlock(&_mtl_pso_lock);
#ifndef ENABLE_ARC
    [pso release];
    [desc release];
#endif
    return pso;
}

static gpu_mtl_pipeline_key mtl_v2_normalize_key(const gpu_v2_state_desc *state,
                                                 const MTLPixelFormat colors[4],
                                                 MTLPixelFormat depth, MTLPixelFormat stencil,
                                                 u32 sample_count) {
    gpu_mtl_pipeline_key key;
    memset(&key, 0, sizeof(key));
    key.state = *state;
    key.state.depth_compare = 0;
    key.state.depth_write = false;
    key.state.stencil_compare = 0;
    key.state.stencil_pass_op = 0;
    memcpy(key.colors, colors, sizeof(key.colors));
    key.depth = depth;
    key.stencil = stencil;
    key.sample_count = sample_count > 1 ? sample_count : 1;
    return key;
}

static ns_bool mtl_v2_pipeline_prewarm_key(u32 shader_id, const gpu_mtl_pipeline_key *key,
                                           i32 priority, u32 handle) {
    if (!_state.valid || !_state.device.device || !shader_id || shader_id >= _state.shader_count) {
        return false;
    }
    gpu_shader_mtl *shader = &_state.shaders[shader_id];
    pthread_mutex_lock(&_mtl_pso_lock);
    if (!shader->vertex_func || !shader->fragment_func) {
        pthread_mutex_unlock(&_mtl_pso_lock);
        return false;
    }
    for (u32 i = 0; i < shader->v2_pso_count; ++i) {
        if (memcmp(&shader->v2_psos[i].key, key, sizeof(*key)) == 0) {
            pthread_mutex_unlock(&_mtl_pso_lock);
            return false;
        }
    }
    u32 gen = shader->generation;
    id<MTLDevice> device = _state.device.device;
    id<MTLFunction> vf = shader->vertex_func;
    id<MTLFunction> ff = shader->fragment_func;
    id<MTLBinaryArchive> archive = shader->archive;
    bool archive_first = (archive != nil && mtl_archive_first_use(shader, key));
    char cache_name_buf[GPU_MTL_CACHE_NAME_CAPACITY];
    memcpy(cache_name_buf, shader->cache_name, sizeof(cache_name_buf));
    u64 cache_hash = shader->cache_hash;
#ifndef ENABLE_ARC
    [device retain];
    [vf retain];
    [ff retain];
    [archive retain];
#endif
    pthread_mutex_unlock(&_mtl_pso_lock);

    NSString *name_copy = cache_name_buf[0] ? [NSString stringWithUTF8String:cache_name_buf] : nil;
    NSString *target_path = (archive != nil && cache_name_buf[0]) ? mtl_cache_copy_path(cache_name_buf, cache_hash) : nil;
    bool has_builtin = _mtl_cache.has_builtin;
    MTLRenderPipelineDescriptor *desc = mtl_v2_make_render_pipeline_desc(vf, ff, key);
    gpu_mtl_pipeline_key key_copy = *key;
#ifndef ENABLE_ARC
    [name_copy retain];
    [target_path retain];
#endif
    long qos = priority == GPU_PIPELINE_PRIORITY_HIGH ? QOS_CLASS_USER_INITIATED : QOS_CLASS_UTILITY;
    dispatch_async(dispatch_get_global_queue(qos, 0), ^{
        if (archive_first && archive != nil) {
            desc.binaryArchives = @[archive];
            NSError *arch_err = nil;
            id<MTLRenderPipelineState> hit = [device newRenderPipelineStateWithDescriptor:desc
                                                                                 options:MTLPipelineOptionFailOnBinaryArchiveMiss
                                                                              reflection:NULL
                                                                                   error:&arch_err];
            if (hit != nil) {
                pthread_mutex_lock(&_mtl_pso_lock);
                if (_state.valid && shader_id < _state.shader_count &&
                    _state.shaders[shader_id].generation == gen) {
                    mtl_v2_insert_pso_locked(&_state.shaders[shader_id], &key_copy, hit);
                }
                pthread_mutex_unlock(&_mtl_pso_lock);
                gpu_v2_prewarm_complete(handle, true);
#ifndef ENABLE_ARC
                [hit release];
                [desc release];
                [target_path release];
                [name_copy release];
                [archive release];
                [ff release];
                [vf release];
                [device release];
#endif
                return;
            }
        }
        desc.binaryArchives = nil;
        [device newRenderPipelineStateWithDescriptor:desc
                                   completionHandler:^(id<MTLRenderPipelineState> pso, NSError *err) {
            (void)err;
            if (pso != nil) {
                pthread_mutex_lock(&_mtl_pso_lock);
                if (_state.valid && shader_id < _state.shader_count &&
                    _state.shaders[shader_id].generation == gen) {
                    mtl_v2_insert_pso_locked(&_state.shaders[shader_id], &key_copy, pso);
                }
                pthread_mutex_unlock(&_mtl_pso_lock);
                if (archive != nil && target_path != nil && name_copy != nil) {
                    MTLRenderPipelineDescriptor *store_desc = [desc copy];
#ifndef ENABLE_ARC
                    [archive retain];
                    [target_path retain];
                    [name_copy retain];
#endif
                    dispatch_async(mtl_cache_queue(), ^{
                        if ([archive addRenderPipelineFunctionsWithDescriptor:store_desc error:nil]) {
                            mtl_cache_write_archive(archive, target_path, name_copy, cache_hash, has_builtin);
                        }
#ifndef ENABLE_ARC
                        [store_desc release];
                        [name_copy release];
                        [target_path release];
                        [archive release];
#endif
                    });
                }
            }
            gpu_v2_prewarm_complete(handle, pso != nil);
#ifndef ENABLE_ARC
            [desc release];
            [target_path release];
            [name_copy release];
            [archive release];
            [ff release];
            [vf release];
            [device release];
#endif
        }];
    });
    return true;
}

static ns_bool mtl_v2_pipeline_prewarm_compute(u32 shader, i32 priority, u32 handle) {
    ns_unused(shader);
    ns_unused(priority);
    ns_unused(handle);
    // Compute PSOs are already created during shader creation.
    return false;
}

static ns_bool mtl_v2_pipeline_prewarm_graphics(u32 shader, const gpu_v2_state_desc *state,
                                                i32 color0_fmt, i32 color1_fmt,
                                                i32 color2_fmt, i32 color3_fmt,
                                                i32 depth_fmt, i32 sample_count,
                                                i32 priority, u32 handle) {
    if (!state) return false;
    MTLPixelFormat colors[4] = {
        _mtl_pixel_format((gpu_pixel_format)color0_fmt),
        _mtl_pixel_format((gpu_pixel_format)color1_fmt),
        _mtl_pixel_format((gpu_pixel_format)color2_fmt),
        _mtl_pixel_format((gpu_pixel_format)color3_fmt),
    };
    MTLPixelFormat depth = _mtl_pixel_format((gpu_pixel_format)depth_fmt);
    MTLPixelFormat stencil = depth == MTLPixelFormatDepth32Float_Stencil8 ? depth : MTLPixelFormatInvalid;
    gpu_mtl_pipeline_key key = mtl_v2_normalize_key(state, colors, depth, stencil,
                                                    sample_count > 1 ? (u32)sample_count : 1);
    return mtl_v2_pipeline_prewarm_key(shader, &key, priority, handle);
}

static ns_bool mtl_v2_pipeline_prewarm_pass(u32 shader, const gpu_v2_state_desc *state,
                                            u32 color0, u32 color1, u32 color2, u32 color3,
                                            u32 depth_tex, i32 priority, u32 handle) {
    if (!state) return false;
    u32 tex_ids[4] = {color0, color1, color2, color3};
    MTLPixelFormat colors[4] = {0, 0, 0, 0};
    u32 sample_count = 1;
    for (u32 i = 0; i < 4; ++i) {
        if (!tex_ids[i] || tex_ids[i] >= _state.texture_count) continue;
        gpu_texture_mtl *t = &_state.textures[tex_ids[i]];
        colors[i] = _mtl_pixel_format(t->format);
        if (t->sample_count > sample_count) sample_count = t->sample_count;
    }
    MTLPixelFormat depth = MTLPixelFormatInvalid;
    MTLPixelFormat stencil = MTLPixelFormatInvalid;
    if (depth_tex && depth_tex < _state.texture_count) {
        gpu_texture_mtl *dt = &_state.textures[depth_tex];
        depth = _mtl_pixel_format(dt->format);
        if (depth == MTLPixelFormatDepth32Float_Stencil8) stencil = depth;
        if (dt->sample_count > sample_count) sample_count = dt->sample_count;
    }
    gpu_mtl_pipeline_key key = mtl_v2_normalize_key(state, colors, depth, stencil, sample_count);
    return mtl_v2_pipeline_prewarm_key(shader, &key, priority, handle);
}

static ns_bool mtl_v2_pipeline_prewarm_screen(u32 shader, const gpu_v2_state_desc *state,
                                              ns_bool depth_test, i32 priority, u32 handle) {
    if (!state) return false;
    ns_unused(depth_test);
    MTLPixelFormat colors[4] = {
        _state.swapchain.color_format ? _mtl_pixel_format(_state.swapchain.color_format) : MTLPixelFormatBGRA8Unorm,
        MTLPixelFormatInvalid,
        MTLPixelFormatInvalid,
        MTLPixelFormatInvalid,
    };
    u32 sample_count = _state.swapchain.sample_count > 1 ? (u32)_state.swapchain.sample_count : 1;
    gpu_mtl_pipeline_key key = mtl_v2_normalize_key(state, colors,
                                                    MTLPixelFormatDepth32Float_Stencil8,
                                                    MTLPixelFormatDepth32Float_Stencil8,
                                                    sample_count);
    return mtl_v2_pipeline_prewarm_key(shader, &key, priority, handle);
}

// The depth-stencil state for the current render state and pass. Without a
// depth or stencil attachment there is nothing to configure; with one, every
// draw sets a state, so a stencil-writing draw never leaks into the next.
static id<MTLDepthStencilState> mtl_v2_depth_stencil_state(void) {
    bool depth = _state.v2_pass_depth != MTLPixelFormatInvalid && _state.v2_pass_depth_test;
    bool stencil = _state.v2_pass_stencil != MTLPixelFormatInvalid &&
                   gpu_v2_stencil_enabled(&_state.v2_render_state);
    if (_state.v2_pass_depth == MTLPixelFormatInvalid && _state.v2_pass_stencil == MTLPixelFormatInvalid) return nil;
    gpu_mtl_dso_entry key = {
        .depth_compare = depth ? _state.v2_render_state.depth_compare : COMPARE_ALWAYS,
        .depth_write = depth && _state.v2_render_state.depth_write,
        .stencil_compare = stencil ? _state.v2_render_state.stencil_compare : COMPARE_ALWAYS,
        .stencil_pass_op = stencil ? _state.v2_render_state.stencil_pass_op : STENCIL_OP_KEEP,
    };
    for (u32 i = 0; i < _state.dso_count; ++i) {
        gpu_mtl_dso_entry *entry = &_state.dso_cache[i];
        if (entry->depth_compare == key.depth_compare && entry->depth_write == key.depth_write &&
            entry->stencil_compare == key.stencil_compare && entry->stencil_pass_op == key.stencil_pass_op) {
            return entry->dso;
        }
    }
    if (_state.dso_count >= GPU_MTL_DSO_CACHE_SIZE) {
        NSLog(@"gpu: depth-stencil state cache exhausted");
        return nil;
    }
    MTLDepthStencilDescriptor *desc = [MTLDepthStencilDescriptor new];
    desc.depthCompareFunction = _mtl_compare_function((gpu_compare_func)key.depth_compare);
    desc.depthWriteEnabled = key.depth_write ? YES : NO;
    if (stencil) {
        MTLStencilDescriptor *face = [MTLStencilDescriptor new];
        face.stencilCompareFunction = _mtl_compare_function((gpu_compare_func)key.stencil_compare);
        face.stencilFailureOperation = MTLStencilOperationKeep;
        face.depthFailureOperation = MTLStencilOperationKeep;
        face.depthStencilPassOperation = _mtl_stencil_op((gpu_stencil_op)key.stencil_pass_op);
        face.readMask = 0xff;
        face.writeMask = 0xff;
        desc.frontFaceStencil = face;
        desc.backFaceStencil = face;
#ifndef ENABLE_ARC
        [face release];
#endif
    }
    key.dso = [_state.device.device newDepthStencilStateWithDescriptor:desc];
#ifndef ENABLE_ARC
    [desc release];
#endif
    if (!key.dso) return nil;
    _state.dso_cache[_state.dso_count++] = key;
    return key.dso;
}

// The zero-capacity binding disables both recorders outside a capture.
static bool mtl_frame_ensure_sink(void) {
    if (!_state.mesh_sink) {
        _state.mesh_sink = [_state.device.device newBufferWithLength:128 options:MTLResourceStorageModeShared];
        if (!_state.mesh_sink) return false;
        memset(_state.mesh_sink.contents, 0, 128);
    }
    return true;
}

// A dedicated binding per draw travels inside the Metal trace, including device captures.
static bool mtl_frame_mesh_buffer(u64 vertices, const gpu_shader_mtl *shader) {
    if (!mtl_frame_ensure_sink()) return false;
    id<MTLBuffer> buffer = nil;
    if (vertices && [MTLCaptureManager sharedCaptureManager].isCapturing) {
        u32 capacity = (u32)MIN(vertices * 2, 262144ull);
        NSUInteger bytes = 128 + 24 * capacity + sizeof(_state.frame_raster);
        if (_state.mesh_bytes + bytes <= 64 * 1024 * 1024) {
            buffer = [_state.device.device newBufferWithLength:bytes options:MTLResourceStorageModeShared];
            if (buffer) {
                _state.mesh_bytes += bytes;
                buffer.label = @"NS Frame VS v1";
                u32 *header = buffer.contents;
                memset(header, 0, 128);
                header[1] = capacity;
                header[2] = (u32)_state.v2_root_offset;
                for (u32 i = 0; i < _state.v2_storage_slot_count; ++i)
                    header[GPU_MTL_STORAGE_BINDING_BASE + i] = (u32)_state.v2_storage_offsets[i];
                header[31] = 0x4e534631;
                u32 *r = header + 32 + 6 * capacity;
                memcpy(r, _state.frame_raster, sizeof(_state.frame_raster));
                const gpu_v2_state_desc *state = &_state.v2_render_state;
                bool depth = _state.v2_pass_depth != MTLPixelFormatInvalid && _state.v2_pass_depth_test;
                bool stencil = _state.v2_pass_stencil != MTLPixelFormatInvalid && gpu_v2_stencil_enabled(state);
                r[18] = depth ? state->depth_compare : COMPARE_ALWAYS;
                r[19] = depth && state->depth_write;
                r[20] = stencil ? state->stencil_compare : COMPARE_ALWAYS;
                r[21] = stencil ? state->stencil_pass_op : STENCIL_OP_KEEP;
                r[22] = _state.v2_stencil_ref;
                r[23] = state->cull_mode | (state->face_winding << 8);
                r[24] = state->color_mask;
                r[25] = shader->frame_discard | (shader->frame_depth_output << 1);
            }
        }
    }
    [_state.cmd_encoder setVertexBuffer:buffer ?: _state.mesh_sink offset:0 atIndex:2];
#ifndef ENABLE_ARC
    [buffer release];
#endif
    return true;
}

// Header words 4..8 describe the captured scissor subrectangle. For large
// targets keep a centered region, or a small user-selected focus area.
static u64 mtl_frame_debug_pixels(u32 *h, u64 words) {
    const u32 *rect = _state.frame_raster + 4;
    u64 width = rect[2], height = rect[3];
    if (!width || !height || width > 65536 || height > 65536) return 0;
    i64 cx = _state.frame_raster[0] + _state.frame_raster[2] / 2;
    i64 cy = _state.frame_raster[1] + _state.frame_raster[3] / 2;
    const char *sx = getenv("NS_FRAME_DEBUG_X"), *sy = getenv("NS_FRAME_DEBUG_Y");
    if (sx && sy) {
        cx = strtol(sx, NULL, 10);
        cy = strtol(sy, NULL, 10);
        if (cx < rect[0] || cx >= (i64)(rect[0] + width) ||
            cy < rect[1] || cy >= (i64)(rect[1] + height)) return 0;
        width = MIN(width, 64);
        height = MIN(height, 64);
    }
    u64 area = words / (1 + h[1]);
    if (!area) return 0;
    if (width * height > area) {
        double scale = sqrt((double)area / (width * height));
        width = MAX(1, (u64)(width * scale));
        height = MIN(area / width, height);
        if (!height) return 0;
    }
    h[4] = (u32)MAX((i64)rect[0], MIN(cx - (i64)width / 2, (i64)rect[0] + rect[2] - (i64)width));
    h[5] = (u32)MAX((i64)rect[1], MIN(cy - (i64)height / 2, (i64)rect[1] + rect[3] - (i64)height));
    h[6] = (u32)width;
    h[7] = (u32)height;
    h[8] = (u32)MIN(sx && sy ? 8 : 2, (words / (width * height) - 1) / h[1]);
    return width * height * (1 + h[1] * h[8]);
}

static id<MTLBuffer> mtl_frame_recording(gpu_frame_debug debug, const u32 *h, u64 words, NSString *label) {
    if (!words) return nil;
    NSUInteger bytes = (h[2] + words) * 4;
    id<MTLBuffer> buffer = [_state.device.device newBufferWithLength:bytes options:MTLResourceStorageModeShared];
    if (!buffer) return nil;
    buffer.label = label;
    memcpy(buffer.contents, h, 64);
    memcpy((u8 *)buffer.contents + 64, debug.map, debug.length);
    return buffer;
}

static id<MTLBuffer> mtl_frame_new_debug_buffer(gpu_frame_debug debug, u64 vertices, bool pixel) {
    if (!vertices || !debug.map || ![MTLCaptureManager sharedCaptureManager].isCapturing) return nil;
    u32 h[16] = {0x4e534431, debug.stride, 16 + (debug.length + 3) / 4};
    h[9] = debug.length;
    h[11] = pixel ? 2 : 1;
    u64 budget = MIN(192ull * 1024 * 1024 - _state.debug_bytes, (pixel ? 96ull : 8ull) * 1024 * 1024);
    if (budget / 4 <= h[2]) return nil;
    u64 words = budget / 4 - h[2];
    if (pixel) {
        words = mtl_frame_debug_pixels(h, words);
    } else {
        h[3] = (u32)MIN(vertices * 2, words / h[1]);
        words = h[3] * h[1];
    }
    id<MTLBuffer> buffer = mtl_frame_recording(debug, h, words, pixel ? @"NS Debug FS v1" : @"NS Debug VS v1");
    _state.debug_bytes += buffer.length;
    return buffer;
}

static bool mtl_frame_debug_bind(gpu_frame_debug debug, u64 vertices, bool pixel) {
    if (!debug.stride) return true;
    if (!mtl_frame_ensure_sink()) return false;
    id<MTLBuffer> buffer = mtl_frame_new_debug_buffer(debug, vertices, pixel);
    if (pixel) [_state.cmd_encoder setFragmentBuffer:buffer ?: _state.mesh_sink offset:0 atIndex:2];
    else [_state.cmd_encoder setVertexBuffer:buffer ?: _state.mesh_sink offset:0 atIndex:1];
#ifndef ENABLE_ARC
    [buffer release];
#endif
    return true;
}

static gpu_shader_mtl *mtl_v2_prepare_draw(u64 vertices, u32 calls) {
    if (!_state.cmd_encoder || !_state.v2_shader || _state.v2_shader >= _state.shader_count) return NULL;
    gpu_shader_mtl *shader = &_state.shaders[_state.v2_shader];
    id<MTLRenderPipelineState> pso = mtl_v2_ensure_pipeline(shader);
    if (!pso) return NULL;
    [_state.cmd_encoder setRenderPipelineState:pso];
    [_state.cmd_encoder setCullMode:_mtl_cull_mode((gpu_cull_mode)_state.v2_render_state.cull_mode)];
    [_state.cmd_encoder setFrontFacingWinding:_mtl_winding((gpu_face_winding)_state.v2_render_state.face_winding)];
    id<MTLDepthStencilState> depth_stencil = mtl_v2_depth_stencil_state();
    if (depth_stencil) [_state.cmd_encoder setDepthStencilState:depth_stencil];
    if (_state.v2_pass_stencil != MTLPixelFormatInvalid) [_state.cmd_encoder setStencilReferenceValue:_state.v2_stencil_ref];
    mtl_v2_bind_root(shader, _state.cmd_encoder, false);
    if (shader->records_vertices && !mtl_frame_mesh_buffer(vertices, shader)) return NULL;
    // Count all issued draws, including indirect batches, to follow the
    // one-based draw number shown in NS Frame on a focused recapture.
    _state.frame_draw += calls;
    if ((shader->debug_vs.stride || shader->debug_fs.stride) && [MTLCaptureManager sharedCaptureManager].isCapturing) {
        const char *draw = getenv("NS_FRAME_DEBUG_DRAW");
        unsigned long focus = draw ? strtoul(draw, NULL, 10) : 0;
        if (focus && focus != _state.frame_draw) vertices = 0;
    }
    if (!mtl_frame_debug_bind(shader->debug_vs, vertices, false) ||
        !mtl_frame_debug_bind(shader->debug_fs, vertices, true)) return NULL;
    return shader;
}

static void mtl_v2_draw(i32 vertex_base, i32 vertex_count, i32 instance_count) {
    if (!mtl_v2_prepare_draw((u64)vertex_count * instance_count, 1)) return;
    [_state.cmd_encoder drawPrimitives:_mtl_primitive_type((gpu_primitive_type)_state.v2_render_state.primitive_type)
                            vertexStart:(NSUInteger)vertex_base
                            vertexCount:(NSUInteger)vertex_count
                          instanceCount:(NSUInteger)instance_count];
}

static void mtl_v2_draw_indexed(u32 slot, u64 offset, i32 index_type,
                                i32 index_count, i32 instance_count, i32 base_vertex) {
    if (slot >= GPU_RESOURCE_POOL_SIZE || !_state.v2_memory[slot] ||
        !mtl_v2_prepare_draw((u64)index_count * instance_count, 1)) return;
    [_state.cmd_encoder drawIndexedPrimitives:_mtl_primitive_type((gpu_primitive_type)_state.v2_render_state.primitive_type)
                                   indexCount:(NSUInteger)index_count
                                    indexType:_mtl_index_type((gpu_index_type)index_type)
                                  indexBuffer:_state.v2_memory[slot]
                            indexBufferOffset:(NSUInteger)offset
                                instanceCount:(NSUInteger)instance_count
                                   baseVertex:base_vertex
                                 baseInstance:0];
}

static void mtl_v2_draw_indirect(u32 slot, u64 offset, i32 draw_count, i32 stride) {
    if (slot >= GPU_RESOURCE_POOL_SIZE || !_state.v2_memory[slot] || !mtl_v2_prepare_draw(0, MAX(0, draw_count))) return;
    NSUInteger step = stride > 0 ? (NSUInteger)stride : sizeof(MTLDrawPrimitivesIndirectArguments);
    for (i32 i = 0; i < draw_count; ++i) {
        [_state.cmd_encoder drawPrimitives:_mtl_primitive_type((gpu_primitive_type)_state.v2_render_state.primitive_type)
                           indirectBuffer:_state.v2_memory[slot]
                     indirectBufferOffset:(NSUInteger)offset + (NSUInteger)i * step];
    }
}

static void mtl_v2_draw_indexed_indirect(u32 index_slot, u64 index_offset, i32 index_type,
                                         u32 args_slot, u64 args_offset, i32 draw_count, i32 stride) {
    if (index_slot >= GPU_RESOURCE_POOL_SIZE || args_slot >= GPU_RESOURCE_POOL_SIZE ||
        !_state.v2_memory[index_slot] || !_state.v2_memory[args_slot] || !mtl_v2_prepare_draw(0, MAX(0, draw_count))) return;
    for (i32 i = 0; i < draw_count; ++i) {
        [_state.cmd_encoder drawIndexedPrimitives:_mtl_primitive_type((gpu_primitive_type)_state.v2_render_state.primitive_type)
                                       indexType:_mtl_index_type((gpu_index_type)index_type)
                                     indexBuffer:_state.v2_memory[index_slot]
                               indexBufferOffset:(NSUInteger)index_offset
                                  indirectBuffer:_state.v2_memory[args_slot]
                            indirectBufferOffset:(NSUInteger)args_offset + (NSUInteger)i * stride];
    }
}

// Threads a dispatch aims to put in one threadgroup, matching the size the
// WGSL and HLSL backends declare for the same kernels.
#define GPU_MTL_THREADGROUP_THREADS 64

// Grow groups across the grid's axes toward whole SIMD groups. Every axis
// must divide the grid exactly: dispatchThreadgroups works on simulators and
// devices without nonuniform dispatch support, but cannot trim edge groups.
// Kernels may omit bounds checks, so padding would execute unwanted threads.
static MTLSize mtl_v2_threadgroup_size(id<MTLComputePipelineState> pso, i32 x, i32 y, i32 z) {
    NSUInteger lanes = MAX((NSUInteger)1, pso.threadExecutionWidth);
    NSUInteger budget = MAX((NSUInteger)1, pso.maxTotalThreadsPerThreadgroup);
    NSUInteger total = ((GPU_MTL_THREADGROUP_THREADS + lanes - 1) / lanes) * lanes;
    if (total > budget) total = budget;
    NSUInteger grid[3] = {
        (NSUInteger)MAX(x, 1), (NSUInteger)MAX(y, 1), (NSUInteger)MAX(z, 1)
    };
    NSUInteger group[3] = {1, 1, 1};
    NSUInteger threads = 1;
    ns_bool grew = true;
    while (grew && threads < total) {
        grew = false;
        for (i32 axis = 0; axis < 3; ++axis) {
            if (threads * 2 > total) break;
            if (grid[axis] % (group[axis] * 2) != 0) continue;
            group[axis] *= 2;
            threads *= 2;
            grew = true;
        }
    }
    return MTLSizeMake(group[0], group[1], group[2]);
}

// NSD1 compute header: origin[3], span[3], map length, lanes, stage,
// threads per group[3]. Keep whole threadgroups, even for a partial grid.
static id<MTLBuffer> mtl_frame_compute_log(gpu_frame_debug debug, MTLSize grid, MTLSize group) {
    if (!debug.map || ![MTLCaptureManager sharedCaptureManager].isCapturing) return nil;
    const char *filter = getenv("NS_FRAME_DEBUG_DISPATCH");
    unsigned long focus = filter ? strtoul(filter, NULL, 10) : 0;
    if (focus && focus != _state.frame_dispatch) return nil;
    u32 h[16] = {0x4e534431, debug.stride, 16 + (debug.length + 3) / 4};
    h[9] = debug.length;
    h[10] = (u32)(group.width * group.height * group.depth);
    h[11] = 3;
    h[12] = (u32)group.width;
    h[13] = (u32)group.height;
    h[14] = (u32)group.depth;
    u64 budget = MIN(64ull * 1024 * 1024 - _state.compute_debug_bytes, 16ull * 1024 * 1024);
    if (budget / 4 <= h[2] || !h[10]) return nil;
    u64 words = h[10] * h[1];
    u64 capacity = (budget / 4 - h[2]) / words;
    if (!capacity) return nil;
    const char *keys[] = {"NS_FRAME_DEBUG_GROUP_X", "NS_FRAME_DEBUG_GROUP_Y", "NS_FRAME_DEBUG_GROUP_Z"};
    NSUInteger extent[] = {grid.width, grid.height, grid.depth};
    for (int i = 0; i < 3; ++i) {
        const char *value = focus ? getenv(keys[i]) : NULL;
        unsigned long origin = value ? strtoul(value, NULL, 10) : 0;
        if (origin > INT32_MAX || (extent[i] && origin >= extent[i])) return nil;
        h[3 + i] = (u32)origin;
        // With indirect arguments the GPU owns the grid size. Log one
        // requested group without synchronizing or reading the arguments.
        h[6 + i] = value || !extent[i] ? 1 : (u32)MIN(capacity, extent[i]);
        capacity /= h[6 + i];
        words *= h[6 + i];
    }
    id<MTLBuffer> buffer = mtl_frame_recording(debug, h, words, @"NS Debug CS v1");
    _state.compute_debug_bytes += buffer.length;
    return buffer;
}

static bool mtl_frame_bind_compute(id<MTLComputeCommandEncoder> encoder, gpu_frame_debug debug, MTLSize grid, MTLSize group) {
    ++_state.frame_dispatch;
    if (!debug.stride) return true;
    if (!mtl_frame_ensure_sink()) return false;
    id<MTLBuffer> buffer = mtl_frame_compute_log(debug, grid, group);
    [encoder setBuffer:buffer ?: _state.mesh_sink offset:0 atIndex:2];
#ifndef ENABLE_ARC
    [buffer release];
#endif
    return true;
}

static void mtl_v2_dispatch(const char *label, i32 x, i32 y, i32 z) {
    if (x <= 0 || y <= 0 || z <= 0) return;
    if (!_state.v2_shader || _state.v2_shader >= _state.shader_count) return;
    gpu_shader_mtl *shader = &_state.shaders[_state.v2_shader];
    if (!shader->compute_pso) return;
    mtl_v2_ensure_frame();
    if (_state.blit_encoder) mtl_v2_mem_copy_end();
    if (_state.cmd_buffer == nil) return;
    id<MTLComputeCommandEncoder> encoder = mtl_compute_encoder();
    mtl_v2_label_encoder(encoder, label);
    [encoder setComputePipelineState:shader->compute_pso];
    mtl_v2_bind_root(shader, encoder, true);
    // Kernels that observe workgroups use the same full groups as WGSL.
    // Existing kernels can use groups that divide the logical extent.
    MTLSize group = shader->fixed_workgroup ? MTLSizeMake(NS_WORKGROUP_X, NS_WORKGROUP_Y, NS_WORKGROUP_Z)
                                         : mtl_v2_threadgroup_size(shader->compute_pso, x, y, z);
    MTLSize count = MTLSizeMake(((NSUInteger)x + group.width - 1) / group.width,
                              ((NSUInteger)y + group.height - 1) / group.height,
                              ((NSUInteger)z + group.depth - 1) / group.depth);
    if (mtl_frame_bind_compute(encoder, shader->debug_cs, count, group))
        [encoder dispatchThreadgroups:count threadsPerThreadgroup:group];
    [encoder endEncoding];
}

static void mtl_v2_dispatch_indirect(const char *label, u32 slot, u64 offset) {
    if (slot >= GPU_RESOURCE_POOL_SIZE || !_state.v2_memory[slot] ||
        !_state.v2_shader || _state.v2_shader >= _state.shader_count) return;
    gpu_shader_mtl *shader = &_state.shaders[_state.v2_shader];
    if (!shader->compute_pso) return;
    mtl_v2_ensure_frame();
    if (_state.blit_encoder) mtl_v2_mem_copy_end();
    id<MTLComputeCommandEncoder> encoder = mtl_compute_encoder();
    mtl_v2_label_encoder(encoder, label);
    [encoder setComputePipelineState:shader->compute_pso];
    mtl_v2_bind_root(shader, encoder, true);
    MTLSize group = shader->fixed_workgroup ? MTLSizeMake(NS_WORKGROUP_X, NS_WORKGROUP_Y, NS_WORKGROUP_Z)
                                            : MTLSizeMake(8, 1, 1);
    if (mtl_frame_bind_compute(encoder, shader->debug_cs, MTLSizeMake(0, 0, 0), group))
        [encoder dispatchThreadgroupsWithIndirectBuffer:_state.v2_memory[slot]
                                  indirectBufferOffset:(NSUInteger)offset
                                 threadsPerThreadgroup:group];
    [encoder endEncoding];
}

// MetalFX is loaded only by the feature dylib. The interpreter and generated
// projects do not gain a mandatory framework dependency; older OSes fall back.
#if __has_include(<MetalFX/MetalFX.h>) && !(defined(TARGET_OS_VISION) && TARGET_OS_VISION)
#import <MetalFX/MetalFX.h>
#include <math.h>
#define GPU_MTL_FX_COUNT 64

typedef struct {
    NSUInteger width, height;
    MTLPixelFormat format;
    MTLTextureUsage usage;
} gpu_mtl_fx_texture;
typedef struct {
    u32 handle;
    i32 kind;
    id effect;
    gpu_mtl_fx_texture color, depth, motion, output;
    bool history;
} gpu_mtl_fx;
static gpu_mtl_fx mtl_fx[GPU_MTL_FX_COUNT];
static u32 mtl_fx_serial;

static Class mtl_fx_class(i32 kind) {
    static void *framework;
    if (!framework) framework = dlopen("/System/Library/Frameworks/MetalFX.framework/MetalFX", RTLD_LAZY | RTLD_LOCAL);
    if (!framework) return Nil;
    switch (kind) {
        case GPU_FX_SPATIAL: return NSClassFromString(@"MTLFXSpatialScalerDescriptor");
        case GPU_FX_TEMPORAL: return NSClassFromString(@"MTLFXTemporalScalerDescriptor");
        case GPU_FX_FRAME_INTERPOLATION: return NSClassFromString(@"MTLFXFrameInterpolatorDescriptor");
        default: return Nil;
    }
}

static ns_bool mtl_v2_fx_supported(i32 kind) {
    if (!_state.valid || !_state.device.device) return false;
    Class cls = mtl_fx_class(kind);
    if (!cls || ![cls respondsToSelector:@selector(supportsDevice:)]) return false;
    if (@available(macOS 13.0, iOS 16.0, *)) {
        return [cls supportsDevice:_state.device.device];
    }
    return false;
}

#if TARGET_OS_OSX
// Optional macOS launch hint for HDR temporal upscaling. The worker only
// sees a retained descriptor and device, never the mutable texture/FX pools.
static dispatch_group_t mtl_temporal_job;
static id mtl_temporal_result;
static id mtl_temporal_template;
static double mtl_temporal_elapsed;

static id mtl_temporal_take(id requested) {
    if (!mtl_temporal_job) return nil;
    double begin = CACurrentMediaTime();
    dispatch_group_wait(mtl_temporal_job, DISPATCH_TIME_FOREVER);
    mtl_temporal_wait_us = (CACurrentMediaTime() - begin) * 1e6;
    mtl_temporal_worker_us = mtl_temporal_elapsed;
    id result = mtl_temporal_result;
    bool match = false;
    if (@available(macOS 13.0, *)) {
        MTLFXTemporalScalerDescriptor *a = mtl_temporal_template, *b = requested;
        match = b && a.inputWidth == b.inputWidth && a.inputHeight == b.inputHeight &&
                a.outputWidth == b.outputWidth && a.outputHeight == b.outputHeight &&
                a.colorTextureFormat == b.colorTextureFormat && a.depthTextureFormat == b.depthTextureFormat &&
                a.motionTextureFormat == b.motionTextureFormat && a.outputTextureFormat == b.outputTextureFormat &&
                a.autoExposureEnabled == b.autoExposureEnabled;
    }
#ifndef ENABLE_ARC
    dispatch_release(mtl_temporal_job);
    [mtl_temporal_template release];
    if (!match) [result release];
#endif
    mtl_temporal_matched = match && result != nil;
    mtl_temporal_job = nil;
    mtl_temporal_result = nil;
    mtl_temporal_template = nil;
    return match ? result : nil;
}

static void mtl_temporal_prewarm(id<MTLDevice> device) {
    mtl_temporal_take(nil);
    mtl_temporal_worker_us = 0;
    const char *hint = getenv("NS_METAL_TEMPORAL_PREWARM");
    unsigned w, h, dw, dh;
    char extra;
    if (!hint || sscanf(hint, "hdr:%5ux%5u:%5ux%5u%c", &w, &h, &dw, &dh, &extra) != 4 ||
        !w || !h || w > dw || h > dh || dw > 16384 || dh > 16384 ||
        !mtl_v2_fx_supported(GPU_FX_TEMPORAL)) return;
    if (@available(macOS 13.0, *)) {
        MTLFXTemporalScalerDescriptor *desc = [mtl_fx_class(GPU_FX_TEMPORAL) new];
        desc.inputWidth = w; desc.inputHeight = h;
        desc.outputWidth = dw; desc.outputHeight = dh;
        desc.colorTextureFormat = MTLPixelFormatRGBA16Float;
        desc.depthTextureFormat = MTLPixelFormatDepth32Float;
        desc.motionTextureFormat = MTLPixelFormatRG16Float;
        desc.outputTextureFormat = [device supportsFamily:MTLGPUFamilyApple3] ?
                                   MTLPixelFormatRG11B10Float : MTLPixelFormatRGBA16Float;
        desc.autoExposureEnabled = YES;
        mtl_temporal_template = desc;
        mtl_temporal_job = dispatch_group_create();
        dispatch_group_async(mtl_temporal_job, dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
            @autoreleasepool {
                double begin = CACurrentMediaTime();
                mtl_temporal_result = [desc newTemporalScalerWithDevice:device];
                mtl_temporal_elapsed = (CACurrentMediaTime() - begin) * 1e6;
            }
        });
    }
}
#endif

static id<MTLTexture> mtl_fx_texture(u32 index) {
    if (!index || index >= _state.texture_count) return nil;
    id<MTLTexture> texture = _state.textures[index].texture;
    if (texture.textureType != MTLTextureType2D || texture.sampleCount != 1 ||
        texture.storageMode == MTLStorageModeMemoryless) return nil;
    return texture;
}

static bool mtl_fx_shape(id<MTLTexture> a, id<MTLTexture> b) {
    return a && b && a.width == b.width && a.height == b.height;
}
static gpu_mtl_fx_texture mtl_fx_key(id<MTLTexture> t, MTLTextureUsage usage) {
    return (gpu_mtl_fx_texture){t.width, t.height, t.pixelFormat, usage};
}
static bool mtl_fx_match(id<MTLTexture> t, gpu_mtl_fx_texture key) {
    return t && t.width == key.width && t.height == key.height && t.pixelFormat == key.format &&
           (t.usage & key.usage) == key.usage;
}
static bool mtl_fx_usage(id<MTLTexture> t, MTLTextureUsage usage) {
    return t && (t.usage & usage) == usage;
}

static u32 mtl_v2_fx_create(i32 kind, u32 color, u32 depth, u32 motion, u32 output) {
    if (!mtl_v2_fx_supported(kind)) return 0;
    id<MTLTexture> c = mtl_fx_texture(color), o = mtl_fx_texture(output);
    id<MTLTexture> d = mtl_fx_texture(depth), m = mtl_fx_texture(motion);
    if (!c || !o || c == o || o.storageMode != MTLStorageModePrivate ||
        o.width < c.width || o.height < c.height) return 0;
    if (kind == GPU_FX_FRAME_INTERPOLATION && !mtl_fx_shape(c, o)) return 0;
    if (kind == GPU_FX_TEMPORAL && !mtl_fx_shape(c, d)) return 0;
    if (kind != GPU_FX_SPATIAL && (!d || !m || !mtl_fx_shape(d, m) ||
        d.width > c.width || d.height > c.height ||
        (m.pixelFormat != MTLPixelFormatRG16Float && m.pixelFormat != MTLPixelFormatRG32Float) ||
        (d.pixelFormat != MTLPixelFormatDepth32Float && d.pixelFormat != MTLPixelFormatR32Float))) return 0;
    gpu_mtl_fx *slot = NULL;
    for (u32 i = 0; i < GPU_MTL_FX_COUNT; i++) if (!mtl_fx[i].handle) { slot = &mtl_fx[i]; break; }
    if (!slot || mtl_fx_serial == UINT32_MAX) return 0;
    id effect = nil;
    MTLTextureUsage cu = 0, du = 0, mu = 0, ou = 0;
    if (@available(macOS 13.0, iOS 16.0, *)) {
        if (kind == GPU_FX_SPATIAL) {
            MTLFXSpatialScalerDescriptor *desc = [mtl_fx_class(kind) new];
            desc.inputWidth = c.width; desc.inputHeight = c.height;
            desc.outputWidth = o.width; desc.outputHeight = o.height;
            desc.colorTextureFormat = c.pixelFormat; desc.outputTextureFormat = o.pixelFormat;
            desc.colorProcessingMode = MTLFXSpatialScalerColorProcessingModeHDR;
            id<MTLFXSpatialScaler> fx = [desc newSpatialScalerWithDevice:_state.device.device];
            effect = fx;
            cu = fx.colorTextureUsage; ou = fx.outputTextureUsage;
#ifndef ENABLE_ARC
            [desc release];
#endif
        } else if (kind == GPU_FX_TEMPORAL) {
            MTLFXTemporalScalerDescriptor *desc = [mtl_fx_class(kind) new];
            desc.inputWidth = c.width; desc.inputHeight = c.height;
            desc.outputWidth = o.width; desc.outputHeight = o.height;
            desc.colorTextureFormat = c.pixelFormat; desc.outputTextureFormat = o.pixelFormat;
            desc.depthTextureFormat = d.pixelFormat; desc.motionTextureFormat = m.pixelFormat;
            desc.autoExposureEnabled = YES;
            id<MTLFXTemporalScaler> fx = nil;
#if TARGET_OS_OSX
            fx = mtl_temporal_take(desc);
#endif
            if (!fx) fx = [desc newTemporalScalerWithDevice:_state.device.device];
            effect = fx;
            cu = fx.colorTextureUsage; du = fx.depthTextureUsage; mu = fx.motionTextureUsage; ou = fx.outputTextureUsage;
#ifndef ENABLE_ARC
            [desc release];
#endif
        }
    }
#if __has_include(<MetalFX/MTLFXFrameInterpolator.h>)
    if (@available(macOS 26.0, iOS 26.0, *)) {
        if (kind == GPU_FX_FRAME_INTERPOLATION) {
            MTLFXFrameInterpolatorDescriptor *desc = [mtl_fx_class(kind) new];
            desc.inputWidth = d.width; desc.inputHeight = d.height;
            desc.outputWidth = o.width; desc.outputHeight = o.height;
            desc.colorTextureFormat = c.pixelFormat; desc.outputTextureFormat = o.pixelFormat;
            desc.depthTextureFormat = d.pixelFormat; desc.motionTextureFormat = m.pixelFormat;
            id<MTLFXFrameInterpolator> fx = [desc newFrameInterpolatorWithDevice:_state.device.device];
            effect = fx;
            cu = fx.colorTextureUsage; du = fx.depthTextureUsage; mu = fx.motionTextureUsage; ou = fx.outputTextureUsage;
#ifndef ENABLE_ARC
            [desc release];
#endif
        }
    }
#endif
    if (!effect || !mtl_fx_usage(c, cu) || !mtl_fx_usage(o, ou) ||
        (kind != GPU_FX_SPATIAL && (!mtl_fx_usage(d, du) || !mtl_fx_usage(m, mu)))) {
#ifndef ENABLE_ARC
        [effect release];
#endif
        return 0;
    }
    // Keep scalar keys: encodes may replace all bound textures, and destroying
    // an input must not leave a dangling template pointer in this record.
    *slot = (gpu_mtl_fx){ .handle = ++mtl_fx_serial, .kind = kind, .effect = effect,
                         .color = mtl_fx_key(c, cu), .depth = mtl_fx_key(d, du),
                         .motion = mtl_fx_key(m, mu), .output = mtl_fx_key(o, ou) };
    return slot->handle;
}

static void mtl_v2_fx_destroy(u32 handle) {
    for (u32 i = 0; i < GPU_MTL_FX_COUNT; i++) if (mtl_fx[i].handle == handle) {
#ifndef ENABLE_ARC
        [mtl_fx[i].effect release];
#endif
        memset(&mtl_fx[i], 0, sizeof(mtl_fx[i]));
        return;
    }
}
static void mtl_v2_fx_destroy_all(void) {
#if TARGET_OS_OSX
    mtl_temporal_take(nil);
#endif
    for (u32 i = 0; i < GPU_MTL_FX_COUNT; i++) if (mtl_fx[i].handle) mtl_v2_fx_destroy(mtl_fx[i].handle);
}

static ns_bool mtl_v2_fx_encode(u32 handle, u32 color, u32 depth, u32 motion,
                               u32 previous, u32 output, const gpu_fx_frame *p) {
    gpu_mtl_fx *slot = NULL;
    for (u32 i = 0; i < GPU_MTL_FX_COUNT; i++) if (mtl_fx[i].handle == handle) { slot = &mtl_fx[i]; break; }
    if (!slot || _state.cmd_encoder || !_state.valid) return false;
    id<MTLTexture> c = mtl_fx_texture(color), o = mtl_fx_texture(output);
    id<MTLTexture> d = mtl_fx_texture(depth), m = mtl_fx_texture(motion), prev = mtl_fx_texture(previous);
    // Honor the exact usage requirements returned by this effect instance.
    if (!mtl_fx_match(c, slot->color) ||
        !mtl_fx_match(o, slot->output) ||
        o.storageMode != MTLStorageModePrivate || c == o || o == d || o == m || o == prev) return false;
    if (slot->kind != GPU_FX_SPATIAL &&
        (!mtl_fx_match(d, slot->depth) ||
         !mtl_fx_match(m, slot->motion) ||
         !isfinite(p->jitter_x) || !isfinite(p->jitter_y) ||
         !isfinite(p->motion_scale_x) || !isfinite(p->motion_scale_y))) return false;
    if (slot->kind == GPU_FX_FRAME_INTERPOLATION &&
        (!mtl_fx_match(prev, slot->color) || prev == c ||
         !isfinite(p->delta_time) || p->delta_time <= 0 ||
         !isfinite(p->near_plane) || p->near_plane <= 0 ||
         !isfinite(p->far_plane) || p->far_plane <= p->near_plane ||
         !isfinite(p->field_of_view) || p->field_of_view <= 0 || p->field_of_view >= 180 ||
         !isfinite(p->aspect_ratio) || p->aspect_ratio <= 0)) return false;
    mtl_v2_ensure_frame();
    if (!_state.cmd_buffer) return false;
    if (_state.blit_encoder) mtl_v2_mem_copy_end();
    bool reset = p->reset || !slot->history;
    // MetalFX owns its encoders. Only during capture, submit the group
    // alone so GPUStartTime / GPUEndTime measure exactly this group.
    // Do not end the frame or recycle the upload ring between submissions.
    if (frame_labels) {
        // Keep the application's original submission boundaries. MetalFX
        // owns the encoders, so show the group without fabricating a duration.
        if (@available(macOS 11.0, iOS 14.0, *)) {
            if (mtl_timing_slot(_state.cmd_buffer, @"fx") != NSNotFound) {
                frame_labels[frame_labels.count - 1] = @"MetalFX";
            }
        }
    } else if (frame_timing_path) {
        [_state.cmd_buffer commit];
        _state.cmd_buffer = mtl_frame_buffer();
        if (!_state.cmd_buffer) return false;
        [frame_fx_buffers addIndex:frame_buffers.count - 1];
    }
    if (@available(macOS 13.0, iOS 16.0, *)) {
        if (slot->kind == GPU_FX_SPATIAL) {
            id<MTLFXSpatialScaler> fx = slot->effect;
            fx.colorTexture = c; fx.outputTexture = o;
            fx.inputContentWidth = c.width; fx.inputContentHeight = c.height;
            [_state.cmd_buffer pushDebugGroup:@"MetalFX HDR spatial upscale"];
            [fx encodeToCommandBuffer:_state.cmd_buffer];
            [_state.cmd_buffer popDebugGroup];
        } else if (slot->kind == GPU_FX_TEMPORAL) {
            id<MTLFXTemporalScaler> fx = slot->effect;
            fx.colorTexture = c; fx.depthTexture = d; fx.motionTexture = m; fx.outputTexture = o;
            fx.inputContentWidth = c.width; fx.inputContentHeight = c.height;
            fx.jitterOffsetX = p->jitter_x; fx.jitterOffsetY = p->jitter_y;
            fx.motionVectorScaleX = p->motion_scale_x; fx.motionVectorScaleY = p->motion_scale_y;
            fx.depthReversed = YES; fx.reset = reset; fx.preExposure = 1.0f;
            [_state.cmd_buffer pushDebugGroup:@"MetalFX temporal upscale"];
            [fx encodeToCommandBuffer:_state.cmd_buffer];
            [_state.cmd_buffer popDebugGroup];
        }
    }
#if __has_include(<MetalFX/MTLFXFrameInterpolator.h>)
    if (@available(macOS 26.0, iOS 26.0, *)) {
        if (slot->kind == GPU_FX_FRAME_INTERPOLATION) {
            id<MTLFXFrameInterpolator> fx = slot->effect;
            fx.colorTexture = c; fx.prevColorTexture = prev; fx.outputTexture = o;
            fx.depthTexture = d; fx.motionTexture = m;
            fx.jitterOffsetX = p->jitter_x; fx.jitterOffsetY = p->jitter_y;
            fx.motionVectorScaleX = p->motion_scale_x; fx.motionVectorScaleY = p->motion_scale_y;
            fx.deltaTime = p->delta_time; fx.nearPlane = p->near_plane; fx.farPlane = p->far_plane;
            fx.fieldOfView = p->field_of_view; fx.aspectRatio = p->aspect_ratio;
            fx.depthReversed = YES; fx.shouldResetHistory = reset;
            [_state.cmd_buffer pushDebugGroup:@"MetalFX midpoint frame interpolation"];
            [fx encodeToCommandBuffer:_state.cmd_buffer];
            [_state.cmd_buffer popDebugGroup];
        }
    }
#endif
    if (frame_timing_path) {
        [_state.cmd_buffer commit];
        _state.cmd_buffer = nil;
        gpu_mtl_begin_cmd_buffer();
    }
    slot->history = true;
    return true;
}
#else
static ns_bool mtl_v2_fx_supported(i32 kind) { ns_unused(kind); return false; }
static u32 mtl_v2_fx_create(i32 kind, u32 c, u32 d, u32 m, u32 o) { return 0; }
static ns_bool mtl_v2_fx_encode(u32 h, u32 c, u32 d, u32 m, u32 p, u32 o, const gpu_fx_frame *f) { return false; }
static void mtl_v2_fx_destroy(u32 handle) { ns_unused(handle); }
static void mtl_v2_fx_destroy_all(void) {}
#endif

static const gpu_v2_ops _mtl_v2_ops = {
    .frame_begin = mtl_v2_ensure_frame,
    .fx_supported = mtl_v2_fx_supported,
    .fx_create = mtl_v2_fx_create,
    .fx_encode = mtl_v2_fx_encode,
    .fx_destroy = mtl_v2_fx_destroy,
    .mem_create = mtl_v2_mem_create,
    .mem_map_file = mtl_v2_mem_map_file,
    .mem_destroy = mtl_v2_mem_destroy,
    .mem_write = mtl_v2_mem_write,
    .mem_read = mtl_v2_mem_read,
    .mem_host_ptr = mtl_v2_mem_host_ptr,
    .mem_copy = mtl_v2_mem_copy,
    .mem_copy_end = mtl_v2_mem_copy_end,
    .texture_create = mtl_v2_texture_create,
    .texture_create_msaa = mtl_v2_texture_create_msaa,
    .texture_upload = mtl_v2_texture_upload,
    .texture_format_supported = mtl_v2_texture_format_supported,
    .texture_generate_mipmaps = mtl_v2_texture_generate_mipmaps,
    .texture_copy_from_buffer = mtl_v2_texture_copy_from_buffer,
    .texture_destroy = mtl_v2_texture_destroy,
    .sampler_create = mtl_v2_sampler_create,
    .sampler_destroy = mtl_v2_sampler_destroy,
    .shader_graphics_create = mtl_v2_shader_graphics_create,
    .shader_compute_create = mtl_v2_shader_compute_create,
    .shader_destroy = mtl_v2_shader_destroy,
    .pass_begin = mtl_v2_pass_begin,
    .pass_begin_msaa = mtl_v2_pass_begin_msaa,
    .screen_pass_begin = mtl_v2_screen_pass_begin,
    .pass_end = mtl_v2_pass_end,
    .set_shader = mtl_v2_set_shader,
    .set_state = mtl_v2_set_state,
    .set_stencil_ref = mtl_v2_set_stencil_ref,
    .set_root = mtl_v2_set_root,
    .set_storage = mtl_v2_set_storage,
    .set_texture_table = mtl_v2_set_texture_table,
    .draw = mtl_v2_draw,
    .draw_indexed = mtl_v2_draw_indexed,
    .draw_indirect = mtl_v2_draw_indirect,
    .draw_indexed_indirect = mtl_v2_draw_indexed_indirect,
    .dispatch = mtl_v2_dispatch,
    .dispatch_indirect = mtl_v2_dispatch_indirect,
    .pipeline_prewarm_compute = mtl_v2_pipeline_prewarm_compute,
    .pipeline_prewarm_graphics = mtl_v2_pipeline_prewarm_graphics,
    .pipeline_prewarm_pass = mtl_v2_pipeline_prewarm_pass,
    .pipeline_prewarm_screen = mtl_v2_pipeline_prewarm_screen,
};
