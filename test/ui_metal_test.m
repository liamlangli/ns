// Exercise the SDK's generated vertex/fragment pairs on an offscreen target.
// Include the backend to read the result without a window or a capture API.
#include "../lib/src/gpu.metal.m"
#include "../lib/src/ui.c"

enum { width = 256, height = 128 };

static void read_rgba(u32 target, u32 *pixels) {
    gpu_wait_idle();
    id<MTLBuffer> buffer = [_state.device.device newBufferWithLength:width * height * 4
                                                             options:MTLResourceStorageModeShared];
    id<MTLCommandBuffer> cmd = [_state.cmd_queue commandBuffer];
    id<MTLBlitCommandEncoder> blit = [cmd blitCommandEncoder];
    [blit copyFromTexture:_state.textures[target].texture sourceSlice:0 sourceLevel:0
             sourceOrigin:MTLOriginMake(0, 0, 0) sourceSize:MTLSizeMake(width, height, 1)
                 toBuffer:buffer destinationOffset:0 destinationBytesPerRow:width * 4
   destinationBytesPerImage:width * height * 4];
    [blit endEncoding];
    [cmd commit];
    [cmd waitUntilCompleted];
    assert(cmd.status == MTLCommandBufferStatusCompleted);
    memcpy(pixels, buffer.contents, width * height * 4);
    [buffer release];
}

static void draw_scene(ui_renderer *r) {
    const u32 red = 0xff0000ffu, green = 0xff00ff00u, blue = 0xffff0000u;
    ui_begin_frame(r);
    ui_push_clip(r, 4, 4, 12, 12);
    ui_fill_rect(r, 0, 0, 24, 24, red, 0);
    ui_pop_clip(r);
    ui_fill_round_rect(r, 32, 2, 24, 24, 8, green, 1);
    ui_stroke_round_rect(r, 68, 4, 24, 24, 6, 4, blue, 1);
    ui_fill_arc(r, 112, 16, 10, 4, 0, 6.283185307, red, 1);
    ui_fill_triangle(r, 132, 2, 156, 2, 132, 26, green, 0);

    // Switch RGBA textures to force a non-zero vertex origin.
    const u32 colors[] = {0xff604020u, 0xff884422u};
    for (int i = 0; i < 2; i++) {
        u32 tex = ui_create_rgba_texture(&colors[i], 1, 1, "ui test image");
        int atlas = ui_atlas_adopt(r, tex, 1, 1);
        assert(atlas >= 3);
        ui_atlas_draw(r, atlas, 160 + i * 32, 4, 24, 24);
    }
    ui_draw_text(r, 2, 34, "Nanoscript", 22, 0xffffffffu, UI_FONT_MAIN);

    // The second retained draw has both a non-zero slab origin and a
    // projection. Its own buffer contains only vertices.
    int first = ui_rect_batch_create(r), second = ui_rect_batch_create(r);
    ui_rect_batch_begin(r, first);
    ui_rect_batch_add(r, first, 8, 76, 24, 24, green);
    ui_rect_batch_draw(r, first);
    ui_rect_batch_begin(r, second);
    ui_rect_batch_add_smooth(r, second, 44, 76, 32, 24, red);
    ui_begin_plane(r, 60, 88, 0, 0, 300, 48, 80, 24, 16);
    ui_rect_batch_draw(r, second);
    ui_end_plane(r);
    ui_begin_plane(r, 120, 90, 0.25, 0, 300, 96, 76, 48, 28);
    ui_fill_rect(r, 80, 68, 80, 50, blue, 0);
    ui_end_plane(r);
}

static void check_scene(const u32 *p) {
    assert(p[8 * width + 8] == 0xff0000ffu && p[8 * width + 20] == 0);
    assert(p[12 * width + 44] == 0xff00ff00u && p[2 * width + 32] == 0);
    assert(p[16 * width + 68] == 0xffff0000u && p[16 * width + 80] == 0);
    assert(p[16 * width + 102] == 0xff0000ffu);
    assert(p[6 * width + 136] == 0xff00ff00u);
    assert(p[8 * width + 164] == 0xff604020u && p[8 * width + 196] == 0xff884422u);
    int ink = 0;
    for (int i = 32 * width; i < 68 * width; i++) ink += (p[i] >> 24) > 128;
    assert(ink > 100);
    assert(p[88 * width + 16] == 0xff00ff00u);
    assert(p[88 * width + 60] == 0xff0000ffu && p[88 * width + 46] == 0);
    assert(p[90 * width + 120] == 0xffff0000u && p[90 * width + 92] == 0);
}

static void check_focus(ui_renderer *r, u32 target, const u32 *sharp) {
    ui_flush_frame frame = {.width = width, .height = height};
    frame.projection_words[18] = width;
    frame.projection_words[19] = height;
    r->plane_count = 1;
    r->plane_dof[0][0] = 8.0f;
    r->plane_dof[0][1] = 0.15f;
    r->plane_dof[0][2] = 88.0f;
    r->plane_dof[0][3] = 0.025f;
    r->plane_fringe[0] = 0.25f;
    gpu_pass_begin("test focus", target, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0);
    ui_composite_focus(r, &frame, 1);
    gpu_pass_end();
    u32 blurred[width * height];
    read_rgba(target, blurred);
    assert(!memcmp(blurred + 88 * width, sharp + 88 * width, width * 4));
    int changed = 0;
    for (int i = 0; i < 32 * width; i++) changed += blurred[i] != sharp[i];
    assert(changed > 100);
}

// At 1x the ink in a thin stem or a dot should stay nearly constant across
// subpixel positions. A 24 pt retained batch at half scale must agree with
// the immediate 12 pt glyphs, including the fallback face in the font pack.
static void check_small_text(ui_renderer *r, u32 target) {
    const char *glyphs[] = {"l", ".", "0", "中"};
    assert(ui_load_builtin_chinese_font(r));
    ui_begin_frame(r);
    int batch = ui_rect_batch_create(r);
    ui_rect_batch_begin(r, batch);
    for (int row = 0; row < 4; row++) {
        int face = row == 2 ? UI_FONT_MONO : UI_FONT_MAIN;
        for (int i = 0; i < 16; i++) {
            double x = 16 * i + 1 + (i % 4) * 0.25;
            double y = 16 * row + 1 + (i / 4) * 0.25;
            ui_draw_text(r, x, y, glyphs[row], 12, 0xffffffffu, face);
            ui_rect_batch_add_text(r, batch, 2 * x, 2 * y, glyphs[row], 24, 0xffffffffu, face);
        }
    }
    ui_rect_batch_draw_scaled(r, batch, 0, 64, 0.5);
    ui_flush_to(r, NULL, target, width, height, false);
    u32 pixels[width * height];
    read_rgba(target, pixels);
    for (int row = 0; row < 4; row++) {
        int low = 16 * 16 * 255, high = 0;
        for (int i = 0; i < 16; i++) {
            int ink = 0;
            for (int y = 0; y < 16; y++) for (int x = 0; x < 16; x++) {
                int p = (16 * row + y) * width + 16 * i + x;
                int alpha = pixels[p] >> 24;
                assert(abs(alpha - (int)(pixels[p + 64 * width] >> 24)) <= 2);
                ink += alpha;
            }
            if (ink < low) low = ink;
            if (ink > high) high = ink;
        }
        assert(low > 255 && high < low * 1.10);
    }
    ui_rect_batch_destroy(r, batch);
}

static void draw_font_batch(ui_renderer *r, u32 target, i32 batch, u32 *pixels) {
    ui_begin_frame(r);
    ui_rect_batch_draw_scaled(r, batch, 0, 0, 1);
    ui_flush_to(r, NULL, target, width, height, false);
    read_rgba(target, pixels);
}

// Reusing a batch built with the original pack must give the same pixels
// after the large fallback face arrives. The Latin text stays visible.
static void check_deferred_font(ui_renderer *r, u32 target) {
    assert(r->font_pack_zh);
    i32 batch = ui_rect_batch_create(r);
    ui_rect_batch_begin(r, batch);
    ui_rect_batch_add_text(r, batch, 8, 8, "Lens", 20, 0xffffffffu, UI_FONT_MONO);
    ui_rect_batch_add_text(r, batch, 8, 64, "中文", 20, 0xffffffffu, UI_FONT_MONO);
    u32 expected[width * height], pixels[width * height];
    draw_font_batch(r, target, batch, expected);
    assert(ui_load_builtin_chinese_font(r));
    assert(!ui_font_job_needed(r));
    draw_font_batch(r, target, batch, pixels);
    assert(r->font_pack && !r->font_pack_zh && ui_font_job_needed(r));
    assert(!memcmp(pixels, expected, 48 * width * sizeof(u32)));
    assert(memcmp(pixels, expected, sizeof(pixels)));
    ui_font_job *job = ui_font_job_next(r);
    assert(job && !ui_font_job_needed(r));
    assert(!ui_font_job_next(r));
    ui_font_job_decode(job);
    assert(!r->font_pack_zh && ui_font_job_finish(r, job));
    assert(r->font_pack_zh && !ui_font_job_needed(r));
    draw_font_batch(r, target, batch, pixels);
    assert(!memcmp(pixels, expected, sizeof(pixels)));
    ui_rect_batch_destroy(r, batch);
}

int main(void) {
    @autoreleasepool {
        if (!gpu_request_default_device()) { puts("ui_metal_test: no Metal device, skipped"); return 0; }
        ui_renderer *r = ui_renderer_create(NULL);
        assert(r && r->gpu_ready);
        assert(ui_load_builtin_font(r));
        r->rect = r->safe_rect = (ui_rect){0, 0, width, height};
        assert(ui_dof_ready(r, width, height));
        u32 target = gpu_texture_create(width, height, 1, PIXELFORMAT_RGBA8,
                                        TEXTURE_USAGE_READ | TEXTURE_USAGE_RENDER_TARGET, 1, TEXTURE_2D, "test focus");
        assert(target);
        draw_scene(r);
        ui_flush_to(r, NULL, r->dof_scene, width, height, false);
        u32 sharp[width * height];
        read_rgba(r->dof_scene, sharp);
        check_scene(sharp);
        check_focus(r, target, sharp);
        check_small_text(r, target);
        check_deferred_font(r, target);
        gpu_texture_destroy(target);
        ui_renderer_destroy(r);
        gpu_destroy_device();
        puts("ui_metal_test: clip, primitives, texture offsets, text, projected batches and focus passed");
    }
    return 0;
}
