// Exercises IOSurface import and frame lifetime without capturing the desktop
// or requesting any OS permission. Uses a synthetic producer pixel buffer.
#include "../lib/src/gpu.metal.m"

// Keep the target texture for readback before presenting the driver. Without
// the intermediate copy, both outputs would contain the last camera's pixels.
static id<MTLTexture> captured_output;
@interface TestOutputLayer : CAMetalLayer
@end
@implementation TestOutputLayer
- (id<CAMetalDrawable>)nextDrawable {
    id<CAMetalDrawable> drawable = [super nextDrawable];
    captured_output = drawable.texture;
    return drawable;
}
@end
static id<MTLBuffer> read_output_pixels(void);
static void check_output_pixels(id<MTLBuffer> pixels);
static void test_distinct_outputs(MTKView *driver, NSView *secondary) {
    gpu_metal_set_mirrors((void *)@[secondary]);
    _state.cmd_buffer = [_state.cmd_queue commandBuffer];
    _state.cur_drawable = [(CAMetalLayer *)driver.layer nextDrawable];
    MTLRenderPassDescriptor *pass = [MTLRenderPassDescriptor renderPassDescriptor];
    pass.colorAttachments[0].texture = _state.cur_drawable.texture;
    pass.colorAttachments[0].loadAction = MTLLoadActionClear;
    pass.colorAttachments[0].storeAction = MTLStoreActionStore;
    pass.colorAttachments[0].clearColor = MTLClearColorMake(1, 0, 0, 1);
    [[_state.cmd_buffer renderCommandEncoderWithDescriptor:pass] endEncoding];
    _state.screen_pass_count = 1;
    _state.screen_depth_cleared = true;
    captured_output = nil;
    gpu_metal_present_mirror(0);
    assert(captured_output && !_state.screen_pass_count && !_state.screen_depth_cleared);
    pass.colorAttachments[0].clearColor = MTLClearColorMake(0, 0, 1, 1);
    [[_state.cmd_buffer renderCommandEncoderWithDescriptor:pass] endEncoding];
    assert(gpu_mtl_present_mirrors(_state.cmd_buffer, _state.cur_drawable.texture) == 0);
    id<MTLBuffer> pixels = read_output_pixels();
    [_state.cmd_buffer presentDrawable:_state.cur_drawable];
    [_state.cmd_buffer commit];
    [_state.cmd_buffer waitUntilCompleted];
    assert(_state.cmd_buffer.status == MTLCommandBufferStatusCompleted);
    check_output_pixels(pixels);
    _state.cur_drawable = nil;
    _state.cmd_buffer = nil;
    _state.separate_outputs = false;
}

static id<MTLBuffer> read_output_pixels(void) {
    id<MTLBuffer> pixels = [_state.device.device newBufferWithLength:512 options:MTLResourceStorageModeShared];
    id<MTLBlitCommandEncoder> read = [_state.cmd_buffer blitCommandEncoder];
    for (int i = 0; i < 2; ++i) {
        id<MTLTexture> texture = i ? _state.cur_drawable.texture : captured_output;
        [read copyFromTexture:texture sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0, 0, 0)
             sourceSize:MTLSizeMake(1, 1, 1) toBuffer:pixels destinationOffset:i * 256
             destinationBytesPerRow:256 destinationBytesPerImage:256];
    }
    [read endEncoding];
    return pixels;
}

static void check_output_pixels(id<MTLBuffer> pixels) {
    const uint8_t *bgra = pixels.contents;
    assert(bgra[0] == 0 && bgra[2] == 255 && bgra[256] == 255 && bgra[258] == 0);
    [pixels release];
    captured_output = nil;
}

static void test_native_outputs(MTKView *driver, NSView *secondary) {
    gpu_metal_set_mirrors((void *)@[secondary]);
    _state.valid = true;
    ((CAMetalLayer *)driver.layer).drawableSize = CGSizeMake(96, 64);
    for (int frame = 0; frame < 2; ++frame) {
        @autoreleasepool {
            NSUInteger height = 80 + 8 * frame;
            ((CAMetalLayer *)secondary.layer).drawableSize = CGSizeMake(48, height);
            id<MTLCommandBuffer> buffer = [_state.cmd_queue commandBuffer];
            _state.cmd_buffer = buffer;
            _state.cur_drawable = [(CAMetalLayer *)driver.layer nextDrawable];
            _state.drawable_presented = false;
            gpu_metal_begin_display(1);
            mtl_v2_screen_pass_begin("portrait", (gpu_color){1, 0, 0, 1}, true, 0);
            assert(_state.cmd_encoder && captured_output.width == 48 && captured_output.height == height);
            assert(mtl_output_depths[@1].width == 48 && mtl_output_depths[@1].height == height);
            mtl_v2_pass_end();
            mtl_v2_screen_pass_begin("overlay", (gpu_color){0, 1, 0, 1}, false, 0);
            assert(_state.screen_pass_count == 2);
            mtl_v2_pass_end();
            gpu_metal_begin_display(0);
            mtl_v2_screen_pass_begin("landscape", (gpu_color){0, 0, 1, 1}, true, 0);
            assert(_state.cmd_encoder && _state.screen_pass_count == 1);
            assert(_state.screen_depth_stencil.width == 96 && _state.screen_depth_stencil.height == 64);
            mtl_v2_pass_end();
            id<MTLBuffer> pixels = read_output_pixels();
            gpu_mtl_end_frame(driver);
            [buffer waitUntilCompleted];
            assert(buffer.status == MTLCommandBufferStatusCompleted && !mtl_outputs.count);
            check_output_pixels(pixels);
        }
    }
    [_state.screen_depth_stencil release];
    _state.screen_depth_stencil = nil;
    _state.valid = false;
    _state.drawable_presented = false;
    _state.separate_outputs = false;
}

// A pair of small, non-activating windows exercises the actual drawable path
// on a single monitor. Opt in on a machine with a WindowServer session.
static void test_mirror_windows(void) {
    [NSApplication sharedApplication];
    [NSApp finishLaunching];
    NSWindow *windows[2];
    NSView *views[2];
    for (int i = 0; i < 2; ++i) {
        NSRect rect = NSMakeRect(60 + 160 * i, 100, 128, 96);
        windows[i] = [[NSWindow alloc] initWithContentRect:rect styleMask:NSWindowStyleMaskBorderless
            backing:NSBackingStoreBuffered defer:NO];
        if (i == 0) {
            MTKView *driver = [[MTKView alloc] initWithFrame:rect device:_state.device.device];
            driver.paused = YES;
            driver.framebufferOnly = NO;
            driver.autoResizeDrawable = NO;
            views[i] = driver;
        } else {
            views[i] = [[NSView alloc] initWithFrame:rect];
            TestOutputLayer *layer = [TestOutputLayer layer];
            layer.device = _state.device.device;
            layer.framebufferOnly = NO;
            views[i].layer = layer;
            views[i].wantsLayer = YES;
        }
        windows[i].contentView = views[i];
        [windows[i] orderFrontRegardless];
    }
    gpu_metal_set_mirrors((void *)@[views[0], views[1]]);
    for (int frame = 0; frame < 4; ++frame) {
        @autoreleasepool {
            if (frame == 1) [windows[0] orderOut:nil];
            if (frame == 2) [windows[0] orderFrontRegardless];
            if (frame == 3) [windows[1] orderOut:nil];
            NSDate *until = [NSDate dateWithTimeIntervalSinceNow:0.08];
            NSEvent *event;
            while ((event = [NSApp nextEventMatchingMask:NSEventMaskAny untilDate:until
                                                  inMode:NSDefaultRunLoopMode dequeue:YES])) [NSApp sendEvent:event];
            if (frame == 2) {
                test_distinct_outputs((MTKView *)views[0], views[1]);
                test_native_outputs((MTKView *)views[0], views[1]);
                gpu_metal_set_mirrors((void *)@[views[0], views[1]]);
            }
            NSUInteger width = 64 + 8 * frame;
            MTLTextureDescriptor *desc = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                width:width height:48 mipmapped:NO];
            desc.usage = MTLTextureUsageRenderTarget;
            id<MTLTexture> src = [_state.device.device newTextureWithDescriptor:desc];
            id<MTLCommandBuffer> buffer = [_state.cmd_queue commandBuffer];
            MTLRenderPassDescriptor *pass = [MTLRenderPassDescriptor renderPassDescriptor];
            pass.colorAttachments[0].texture = src;
            pass.colorAttachments[0].loadAction = MTLLoadActionClear;
            pass.colorAttachments[0].storeAction = MTLStoreActionStore;
            pass.colorAttachments[0].clearColor = MTLClearColorMake(0.1 * frame, 0.2, 0.3, 1);
            [[buffer renderCommandEncoderWithDescriptor:pass] endEncoding];
            NSUInteger presented = gpu_mtl_present_mirrors(buffer, src);
            assert(presented == (frame % 2 == 0 ? 2 : 1));
            [buffer commit];
            [buffer waitUntilCompleted];
            assert(buffer.status == MTLCommandBufferStatusCompleted);
            for (int i = 0; i < 2; ++i) {
                CAMetalLayer *layer = (CAMetalLayer *)views[i].layer;
                assert(layer.drawableSize.width == (windows[i].isVisible ? width : width - 8));
            }
            [src release];
        }
    }
    gpu_metal_set_mirrors(NULL);
    for (int i = 0; i < 2; ++i) {
        [windows[i] orderOut:nil];
        [windows[i] release];
        [views[i] release];
    }
    puts("desktop_metal_test: distinct pixels, synchronized output, hide and restore passed");
}

int main(void) {
    @autoreleasepool {
        _state.device.device = MTLCreateSystemDefaultDevice();
        if (!_state.device.device) { puts("desktop_metal_test: no Metal device, skipped"); return 0; }
        _state.cmd_queue = [_state.device.device newCommandQueue];
        if (getenv("NS_TEST_MIRROR_WINDOWS")) test_mirror_windows();
        _state.texture_count = 1;
        NSDictionary *attributes = @{(id)kCVPixelBufferIOSurfacePropertiesKey: @{}, (id)kCVPixelBufferMetalCompatibilityKey: @YES};
        CVPixelBufferRef pixel = NULL;
        assert(CVPixelBufferCreate(NULL, 16, 8, kCVPixelFormatType_32BGRA, (CFDictionaryRef)attributes, &pixel) == kCVReturnSuccess);
        CVPixelBufferLockBaseAddress(pixel, 0);
        uint8_t *data = CVPixelBufferGetBaseAddress(pixel);
        size_t row = CVPixelBufferGetBytesPerRow(pixel);
        for (size_t y = 0; y < 8; ++y) for (size_t x = 0; x < 16; ++x) {
            uint8_t *p = data + row * y + x * 4;
            p[0] = (uint8_t)(x + y); p[1] = 42; p[2] = 99; p[3] = 255;
        }
        CVPixelBufferUnlockBaseAddress(pixel, 0);
        u32 texture = mtl_v2_texture_create(1, 1, 1, PIXELFORMAT_BGRA8, TEXTURE_USAGE_READ, 1, TEXTURE_2D, "desktop import test image");
        assert(texture != 0);
        assert(!gpu_metal_import_pixel_buffer(texture, pixel, "desktop import test image"));
        _state.cmd_buffer = [_state.cmd_queue commandBuffer];
        assert(gpu_metal_import_pixel_buffer(texture, pixel, "desktop import test image"));
        assert(_state.textures[texture].width == 16 && _state.textures[texture].height == 8);
        assert(_state.textures[texture].texture.iosurface != NULL);
        id<MTLBuffer> readback = [_state.device.device newBufferWithLength:256 * 8 options:MTLResourceStorageModeShared];
        id<MTLBlitCommandEncoder> blit = [_state.cmd_buffer blitCommandEncoder];
        [blit copyFromTexture:_state.textures[texture].texture sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0, 0, 0) sourceSize:MTLSizeMake(16, 8, 1) toBuffer:readback destinationOffset:0 destinationBytesPerRow:256 destinationBytesPerImage:256 * 8];
        [blit endEncoding];
        // The producer releases its last reference before GPU execution. The
        // import must keep the surface from returning to the producer's pool.
        CVPixelBufferRelease(pixel);
        [_state.cmd_buffer commit]; [_state.cmd_buffer waitUntilCompleted];
        assert(_state.cmd_buffer.status == MTLCommandBufferStatusCompleted);
        const uint8_t *result = readback.contents;
        for (size_t y = 0; y < 8; ++y) for (size_t x = 0; x < 16; ++x) {
            const uint8_t *p = result + 256 * y + x * 4;
            assert(p[0] == x + y && p[1] == 42 && p[2] == 99 && p[3] == 255);
        }
        mtl_v2_texture_destroy(texture);
        // Capture rebuilds and interactive resize must recycle destroyed slots.
        for (int i = 0; i < GPU_RESOURCE_POOL_SIZE + 10; ++i) {
            u32 slot = mtl_v2_texture_create(1, 1, 1, PIXELFORMAT_RGBA8, TEXTURE_USAGE_READ, 1, TEXTURE_2D, "desktop texture recycle test");
            assert(slot == texture); mtl_v2_texture_destroy(slot);
        }
        assert(_state.texture_count == 2);
        if (_state.pixel_buffer_cache) CFRelease(_state.pixel_buffer_cache);
        [readback release]; [_state.cmd_queue release]; [_state.device.device release];
        puts("desktop_metal_test: IOSurface pixels, GPU lifetime, slot recycling passed");
    }
    return 0;
}
