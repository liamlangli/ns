// Exercise the emitted geometry directly: a faded internal edge exposes the
// background even when neighbouring triangles use identical coordinates.
#include "../lib/src/ui.c"
#include "ns_spirv.h"
#include <assert.h>

static void test_joined_triangles(f64 feather) {
    ui_renderer *r = calloc(1, sizeof(*r));
    assert(r);
    ui_vertex vertices[64];
    r->rect = (ui_rect){0, 0, 100, 100};
    r->vertices = vertices;
    r->vertex_capacity = 64;
    const u32 translucent = 0x1affffffu;
    ui_fill_triangle(r, 50, 50, 80, 40, 80, 60, translucent, feather);
    ui_fill_triangle(r, 50, 50, 80, 60, 50, 80, translucent, feather);
    assert(r->vertex_count == 6);
    for (i32 i = 0; i < r->vertex_count; ++i) {
        assert(vertices[i].color == translucent);
    }
    // The shared edge has the same endpoints and alpha in both primitives.
    assert(vertices[0].x == vertices[3].x && vertices[0].y == vertices[3].y);
    assert(vertices[2].x == vertices[4].x && vertices[2].y == vertices[4].y);
    free(r);
}

static void test_standalone_feather(void) {
    ui_renderer *r = calloc(1, sizeof(*r));
    assert(r);
    ui_vertex vertices[64];
    r->rect = (ui_rect){0, 0, 100, 100};
    r->vertices = vertices;
    r->vertex_capacity = 64;
    ui_fill_triangle(r, 10, 10, 90, 10, 50, 90, 0x80ffffffu, 1.5);
    assert(r->vertex_count == 21);
    assert(vertices[0].color == 0x80ffffffu);
    assert(vertices[3].color == 0x00ffffffu);
    assert(vertices[3].x == 10 && vertices[3].y == 10);
    free(r);
}

static void test_line_feather(f64 x0, f64 y0, f64 x1, f64 y1, f64 thickness, f64 feather) {
    ui_renderer *r = calloc(1, sizeof(*r));
    assert(r);
    ui_vertex vertices[64];
    r->rect = (ui_rect){0, 0, 100, 100};
    r->vertices = vertices;
    r->vertex_capacity = 64;
    const u32 color = 0x4dffffffu;
    ui_stroke_line(r, x0, y0, x1, y1, thickness, color, feather);
    const f64 len = hypot(x1 - x0, y1 - y0);
    const f64 dx = (x1 - x0) / len, dy = (y1 - y0) / len;
    const f64 fade = fmin(fmax(feather, 0.0) * 0.5, thickness * 0.5);
    const f64 inner = thickness * 0.5 - fade;
    const f64 outer = thickness * 0.5 + fade;
    assert(r->vertex_count == (fade <= 0.0 ? 6 : (inner > 0.0 ? 18 : 12)));
    i32 transparent_count = 0;
    for (i32 i = 0; i < r->vertex_count; ++i) {
        const ui_vertex v = vertices[i];
        const f64 along = (v.x - x0) * dx + (v.y - y0) * dy;
        const f64 across = fabs((v.x - x0) * -dy + (v.y - y0) * dx);
        assert(fabs(along) < 0.00001 || fabs(along - len) < 0.00001);
        if ((v.color >> 24) == 0) {
            assert(fabs(across - outer) < 0.00001);
            assert(v.color == (color & 0x00ffffffu));
            transparent_count++;
        } else {
            assert(v.color == color);
            assert(fabs(across - inner) < 0.00001);
        }
    }
    assert(transparent_count == (fade <= 0.0 ? 0 : 6));
    free(r);
}

static void test_arc_coverage_mode(f64 feather) {
    ui_renderer *r = calloc(1, sizeof(*r));
    assert(r);
    ui_vertex vertices[64];
    r->rect = (ui_rect){0, 0, 100, 100};
    r->vertices = vertices;
    r->vertex_capacity = 64;
    ui_fill_arc(r, 50, 50, 12, 2, 0, M_PI / 3, 0x4dffffffu, feather);
    assert(r->vertex_count == 6);
    assert(r->commands[0].kind == UI_KIND_ARC_SDF);
    for (i32 i = 0; i < 6; ++i) {
        assert(vertices[i].range == (feather > 0.0 ? 12 : -12));
        assert(vertices[i].color == 0x4dffffffu);
    }
    free(r);
}

static void test_ring_sector(void) {
    ui_renderer *r = calloc(1, sizeof(*r));
    assert(r);
    ui_vertex vertices[128];
    r->rect = (ui_rect){0, 0, 100, 100};
    r->vertices = vertices;
    r->vertex_capacity = 128;
    ui_fill_ring_sector(r, 50, 50, 8, 15, 0, M_PI / 2, 0x80ffffffu);
    assert(r->vertex_count > 6);
    for (i32 i = 0; i < r->vertex_count; ++i) {
        const ui_vertex v = vertices[i];
        const f64 radius = hypot(v.x - 50, v.y - 50);
        assert(v.x >= 50 && v.y >= 50);
        assert(fabs(radius - 8) < 0.00001 || fabs(radius - 15) < 0.00001);
        assert(v.color == 0x80ffffffu);
    }
    free(r);
}

// A panel 0.4 x 0.6 units one unit in front of an identity camera: the
// canvas corners land on the panel corners, and a fingertip hovers, presses
// when it crosses the plane, holds through jitter and releases on the way out.
static void test_panel(void) {
    ui_renderer *r = calloc(1, sizeof(*r));
    assert(r);
    r->rect = (ui_rect){0, 0, 400, 600};
    r->safe_rect = r->rect;
    f32 identity[16] = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1};
    ui_set_panel(r, identity, 0, 0, -1, 2, 0, 0, 0, 3, 0, 0.2, 0.3);
    assert(r->panel);
    // Column 0 is right * half_width, column 3 the centre: (u, v) = (1, 1) is
    // the top-right corner at (0.2, 0.3, -1).
    assert(fabs(r->panel_clip[0] - 0.2f) < 1e-6 && fabs(r->panel_clip[5] - 0.3f) < 1e-6);
    assert(fabs(r->panel_clip[14] + 1.0f) < 1e-6 && r->panel_clip[15] == 1.0f);

    ui_panel_touch t = *ui_panel_touch_update(r, 0, true, 0.1, -0.15, -0.9);
    assert(fabs(t.x - 300.0) < 1e-9 && fabs(t.y - 450.0) < 1e-9);
    assert(t.inside && t.hover && !t.down && !t.pressed && fabs(t.depth - 0.1) < 1e-9);
    t = *ui_panel_touch_update(r, 0, true, 0.1, -0.15, -1.01);
    assert(t.pressed && t.down && !t.hover);
    // Back to just in front of the plane, inside the release margin: held.
    t = *ui_panel_touch_update(r, 0, true, 0.1, -0.15, -0.998);
    assert(t.down && !t.pressed && !t.released);
    t = *ui_panel_touch_update(r, 0, true, 0.1, -0.15, -0.98);
    assert(t.released && !t.down);
    // A press needs the fingertip seen in front first; a lost one releases.
    t = *ui_panel_touch_update(r, 1, true, 0.0, 0.0, -1.2);
    assert(!t.pressed && !t.down);
    ui_panel_touch_update(r, 1, true, 0.0, 0.0, -0.95);
    t = *ui_panel_touch_update(r, 1, true, 0.0, 0.0, -1.05);
    assert(t.pressed && t.down);
    t = *ui_panel_touch_update(r, 1, false, 0.0, 0.0, -1.05);
    assert(t.released && !t.down);
    // Outside the canvas nothing hovers or presses.
    ui_panel_touch_update(r, 2, true, 0.5, 0.0, -0.95);
    t = *ui_panel_touch_update(r, 2, true, 0.5, 0.0, -1.05);
    assert(!t.inside && !t.pressed);
    ui_clear_panel(r);
    assert(!r->panel);
    free(r);
}

static void test_batch_text_range(const char *source, i32 offset, i32 length, const char *expected) {
    ui_renderer *r = calloc(1, sizeof(*r));
    assert(r);
    ui_glyph latin[] = {
        {.code = 32, .x_advance = 6},
        {.code = 65, .width = 5, .height = 8, .x_offset = 1, .x_advance = 6},
        {.code = 66, .width = 5, .height = 8, .x_advance = 6, .atlas_x = 8},
    };
    ui_glyph chinese[] = {{.code = 19968, .width = 10, .height = 10, .x_advance = 10}};
    r->fonts[UI_FONT_MONO] = (ui_font){.glyphs = latin, .glyph_count = 3,
        .texture_width = 128, .texture_height = 128, .font_size = 10, .line_height = 12};
    r->fonts[UI_FONT_ZH] = (ui_font){.glyphs = chinese, .glyph_count = 1,
        .texture_width = 128, .texture_height = 128, .font_size = 10, .line_height = 12};
    i32 a = ui_rect_batch_create(r), b = ui_rect_batch_create(r);
    ui_rect_batch_begin(r, a);
    ui_rect_batch_begin(r, b);
    ui_rect_batch_add_text(r, a, 3, 4, expected, 12, 0x12345678u, UI_FONT_MONO);
    ui_rect_batch_add_text_range(r, b, 3, 4, source, offset, length, 12, 0x12345678u, UI_FONT_MONO);
    ui_rect_batch *original = ui_rect_batch_get(r, a), *range = ui_rect_batch_get(r, b);
    assert(original->vertex_count == range->vertex_count);
    assert(original->kind == range->kind && original->texture_id == range->texture_id);
    if (original->vertex_count) assert(memcmp(original->vertices, range->vertices,
        (size_t)original->vertex_count * sizeof(ui_vertex)) == 0);
    ui_rect_batch_destroy(r, a);
    ui_rect_batch_destroy(r, b);
    free(r);
}

// A retained glyph batch may hold Latin and Chinese MSDF faces together: the
// Chinese fallback is tessellated, not skipped, and each glyph records its face.
static void test_batch_mixed_msdf_faces(void) {
    ui_renderer *r = calloc(1, sizeof(*r));
    assert(r);
    ui_glyph latin[] = {
        {.code = 65, .width = 5, .height = 8, .x_offset = 1, .x_advance = 6},
        {.code = 66, .width = 5, .height = 8, .x_advance = 6, .atlas_x = 8},
    };
    ui_glyph chinese[] = {{.code = 19968, .width = 10, .height = 10, .x_advance = 10}};
    r->fonts[UI_FONT_MONO] = (ui_font){.glyphs = latin, .glyph_count = 2,
        .texture_width = 128, .texture_height = 128, .font_size = 10, .line_height = 12, .distance_range = 4};
    r->fonts[UI_FONT_ZH] = (ui_font){.glyphs = chinese, .glyph_count = 1,
        .texture_width = 128, .texture_height = 128, .font_size = 20, .line_height = 24, .distance_range = 6};
    i32 batch = ui_rect_batch_create(r);
    ui_rect_batch_begin(r, batch);
    ui_rect_batch_add_text(r, batch, 0, 0, "A\xe4\xb8\x80""B", 10, 0xffffffffu, UI_FONT_MONO);
    ui_rect_batch *b = ui_rect_batch_get(r, batch);
    assert(b->vertex_count == 18);
    assert(b->kind == UI_KIND_MSDF);
    assert(b->msdf_zh);
    assert(b->texture_id == UI_FONT_TEXTURE);
    const u32 main_meta = (u32)UI_KIND_MSDF | (UI_FACE_MAIN << UI_META_FACE_SHIFT);
    const u32 zh_meta = (u32)UI_KIND_MSDF | (UI_FACE_ZH << UI_META_FACE_SHIFT);
    assert(b->vertices[0].meta == main_meta);
    assert(b->vertices[6].meta == zh_meta);
    assert(b->vertices[12].meta == main_meta);
    for (i32 i = 0; i < b->vertex_count; i++) {
        const ui_font *face = &r->fonts[i / 6 == 1 ? UI_FONT_ZH : UI_FONT_MONO];
        assert(b->vertices[i].range == face->distance_range && b->vertices[i].weight == face->font_size);
    }
    ui_rect_batch_destroy(r, batch);
    free(r);
}

static void test_batch_append(void) {
    ui_renderer *r = calloc(1, sizeof(*r));
    assert(r);
    i32 a = ui_rect_batch_create(r), b = ui_rect_batch_create(r);
    ui_rect_batch_begin(r, a);
    ui_rect_batch_begin(r, b);
    ui_rect_batch_add(r, a, 1, 2, 3, 4, 0xffffffffu);
    ui_rect_batch_add(r, b, 5, 6, 7, 8, 0x12345678u);
    ui_rect_batch *dst = ui_rect_batch_get(r, a), *src = ui_rect_batch_get(r, b);
    assert(ui_rect_batch_append(r, a, b));
    assert(dst->vertex_count == 12 && src->vertex_count == 6);
    assert(memcmp(dst->vertices + 6, src->vertices, 6 * sizeof(ui_vertex)) == 0);
    // A smooth rectangle marks every vertex for the shader's two-axis filter;
    // a plain one leaves the mark clear.
    ui_rect_batch_add_smooth(r, b, 5, 6, 7, 8, 0x12345678u);
    assert(src->vertex_count == 12 && src->kind == UI_KIND_IMAGE);
    for (i32 i = 0; i < 12; i++) assert(src->vertices[i].range == (i < 6 ? 0.0f : 1.0f));
    src->vertex_count = 6;
    assert(!ui_rect_batch_append(r, a, a));
    src->texture_id++;
    assert(!ui_rect_batch_append(r, a, b) && dst->vertex_count == 12);
    src->texture_id--;
    src->kind = UI_KIND_MSDF;
    assert(!ui_rect_batch_append(r, a, b) && dst->vertex_count == 12);
    ui_rect_batch_begin(r, a);
    assert(ui_rect_batch_append(r, a, b));
    assert(dst->kind == UI_KIND_MSDF && dst->vertex_count == 6);
    ui_rect_batch_destroy(r, a);
    ui_rect_batch_destroy(r, b);
    free(r);
}

static u32 meta_of(ui_renderer *r, i32 command) {
    return r->vertices[r->commands[command].vertex_offset].meta;
}

static u32 meta(i32 kind, u32 face, u32 projection) {
    return (u32)kind | (face << UI_META_FACE_SHIFT) | (projection << UI_META_PROJECTION_SHIFT);
}

// Screen point of the plane point (x, y) through plane `index`'s matrix.
static void plane_screen(ui_renderer *r, i32 index, f64 x, f64 y, f64 *sx, f64 *sy) {
    const f32 *m = r->planes[index];
    const f64 nx = 2.0 * x / r->rect.w - 1.0;
    const f64 ny = 1.0 - 2.0 * y / r->rect.h;
    const f64 cx = m[0] * nx + m[4] * ny + m[12];
    const f64 cy = m[1] * nx + m[5] * ny + m[13];
    const f64 cw = m[3] * nx + m[7] * ny + m[15];
    *sx = (cx / cw + 1.0) * 0.5 * r->rect.w;
    *sy = (1.0 - cy / cw) * 0.5 * r->rect.h;
}

// A spin turns the plane counterclockwise about its pivot in pixels, the
// screen's aspect notwithstanding, and before the tilt: the pivot row stays
// at depth 1 and points above it still recede.
static void test_plane_spin(void) {
    ui_renderer *r = calloc(1, sizeof(*r));
    assert(r);
    r->rect = r->safe_rect = (ui_rect){0, 0, 200, 100};
    ui_begin_frame(r);
    ui_begin_plane(r, 100, 50, 0.0, M_PI / 2, 400, 0, 0, 200, 100);
    ui_end_plane(r);
    f64 sx = 0.0, sy = 0.0;
    plane_screen(r, 0, 130, 50, &sx, &sy);
    assert(fabs(sx - 100.0) < 1e-3 && fabs(sy - 20.0) < 1e-3);
    plane_screen(r, 0, 100, 60, &sx, &sy);
    assert(fabs(sx - 110.0) < 1e-3 && fabs(sy - 50.0) < 1e-3);
    ui_begin_plane(r, 100, 50, 0.4, M_PI / 2, 400, 0, 0, 200, 100);
    ui_end_plane(r);
    // Right of the pivot spins up the screen, where the tilt pushes it away.
    plane_screen(r, 1, 130, 50, &sx, &sy);
    assert(fabs(sx - 100.0) < 1e-3 && sy > 20.0 && sy < 50.0);
    // Below the pivot spins onto the pivot row, which the tilt leaves alone.
    plane_screen(r, 1, 100, 60, &sx, &sy);
    assert(fabs(sx - 110.0) < 1e-3 && fabs(sy - 50.0) < 1e-3);
    free(r);
}

// Rectangles, arcs, an image under a clip, a tilted plane and a screen
// overlay recorded in one frame are one draw, and every vertex carries the
// kind, MSDF face and projection the one shader needs; solid shapes sample
// nothing. A panel puts everything but the overlay on it.
static void test_one_draw(void) {
    ui_renderer *r = calloc(1, sizeof(*r));
    assert(r);
    r->rect = r->safe_rect = (ui_rect){0, 0, 200, 100};
    for (i32 i = 0; i < UI_MAX_TEXTURES; i++) r->textures[i] = 100 + (u32)i;
    ui_begin_frame(r);
    ui_fill_rect(r, 0, 0, 10, 10, 0xffffffffu, 0.0);
    ui_fill_arc(r, 50, 50, 12, 2, 0, M_PI / 3, 0xffffffffu, 0.0);
    ui_push_clip(r, 0, 0, 50, 50);
    r->current_texture_id = 3;
    ui_push_quad_ex(r, 0, 0, 10, 10, 0, 0, 1, 1, 0xffffffffu, UI_KIND_IMAGE, 0, 0, 0);
    ui_pop_clip(r);
    ui_begin_plane(r, 100, 50, 0.3, 0.0, 400, 0, 0, 200, 100);
    ui_fill_rect(r, 20, 20, 10, 10, 0xffffffffu, 0.0);
    ui_end_plane(r);
    ui_begin_overlay(r);
    ui_fill_rect(r, 30, 30, 10, 10, 0xffffffffu, 0.0);
    ui_end_overlay(r);
    assert(r->command_count == 5);

    assert(ui_plan_draws(r, false, false));
    assert(r->draw_count == 1);
    assert(r->draws[0].command == -1 && r->draws[0].vertex_offset == 0);
    assert(r->draws[0].vertex_count == r->vertex_count);
    assert(r->draws[0].rgba == 100 && !r->draws[0].msdf && !r->plan_msdf);
    assert(meta_of(r, 0) == meta(UI_KIND_SOLID, 0, 0));
    assert(meta_of(r, 1) == meta(UI_KIND_ARC_SDF, 0, 0));
    assert(meta_of(r, 2) == meta(UI_KIND_IMAGE, 0, 0));
    assert(meta_of(r, 3) == meta(UI_KIND_SOLID, 0, 1));
    assert(meta_of(r, 4) == meta(UI_KIND_SOLID, 0, 0));
    // The clipped quad keeps its clip per vertex rather than as a scissor.
    assert(r->vertices[r->commands[2].vertex_offset].clip > 0.0f);

    assert(ui_plan_draws(r, true, false));
    assert(r->draw_count == 1);
    assert(meta_of(r, 0) == meta(UI_KIND_SOLID, 0, UI_PROJECTION_PANEL));
    assert(meta_of(r, 3) == meta(UI_KIND_SOLID, 0, UI_PROJECTION_PANEL));
    assert(meta_of(r, 4) == meta(UI_KIND_SOLID, 0, 0));
    // The immersive HUD projects everything itself.
    assert(ui_plan_draws(r, false, true));
    assert(meta_of(r, 3) == meta(UI_KIND_SOLID, 0, 0));

    // A second RGBA texture starts a second draw, as does a retained batch;
    // solid shapes and MSDF text join any draw.
    ui_begin_frame(r);
    r->current_texture_id = 3;
    ui_push_quad_ex(r, 0, 0, 10, 10, 0, 0, 1, 1, 0xffffffffu, UI_KIND_IMAGE, 0, 0, 0);
    ui_push_quad_ex(r, 10, 0, 20, 10, 0, 0, 1, 1, 0xffffffffu, UI_KIND_IMAGE, 0, 0, 0);
    ui_fill_rect(r, 0, 0, 10, 10, 0xffffffffu, 0.0);
    r->current_texture_id = 4;
    ui_push_quad_ex(r, 0, 0, 10, 10, 0, 0, 1, 1, 0xffffffffu, UI_KIND_IMAGE, 0, 0, 0);
    const i32 batch = ui_rect_batch_create(r);
    ui_rect_batch_begin(r, batch);
    ui_rect_batch_add(r, batch, 1, 2, 3, 4, 0xffffffffu);
    ui_rect_batch_draw_range(r, batch, 0, 6, 0, 0, 1, 1);
    ui_fill_rect(r, 0, 0, 10, 10, 0xffffffffu, 0.0);
    r->current_texture_id = UI_FONT_ZH_TEXTURE;
    ui_push_quad_ex(r, 0, 0, 10, 10, 0, 0, 1, 1, 0xffffffffu, UI_KIND_MSDF, 4, 42, 0);
    assert(r->command_count == 6);
    assert(ui_plan_draws(r, false, false));
    assert(r->draw_count == 4);
    assert(r->draws[0].rgba == 100);
    assert(r->draws[0].vertex_count == r->commands[0].vertex_count + r->commands[1].vertex_count);
    assert(r->draws[1].rgba == 101 && r->draws[1].vertex_offset == r->commands[2].vertex_offset);
    assert(r->draws[2].command == 3 && r->draws[2].rgba == 0);
    // A retained rectangle batch filters its coverage, since it scales freely.
    assert(r->draws[2].batch_meta == meta(UI_KIND_COVERAGE, 0, 0));
    assert(r->draws[3].command == -1 && r->draws[3].rgba == 0 && r->draws[3].msdf);
    assert(r->plan_msdf && r->plan_zh);
    assert(meta_of(r, 5) == meta(UI_KIND_MSDF, UI_FACE_ZH, 0));

    // Vertices no command can take are taken back, so a draw never covers them.
    const i32 vertices = r->vertex_count;
    r->command_count = UI_MAX_COMMANDS;
    r->current_texture_id = 4;
    ui_push_quad_ex(r, 0, 0, 10, 10, 0, 0, 1, 1, 0xffffffffu, UI_KIND_IMAGE, 0, 0, 0);
    assert(r->vertex_count == vertices);
    ui_renderer_destroy(r);
    gpu_commit();
}

static void assert_slab_invariants(const ui_renderer *r) {
    u64 alloc_sum = 0;
    u64 used_sum = 0;
    for (i32 i = 0; i < UI_BATCH_SLAB_MAX; i++) {
        const ui_batch_slab *s = &r->batch_slabs[i];
        if (!s->used) continue;
        alloc_sum += s->capacity_bytes;
        used_sum += (u64)s->used_verts * UI_VERTEX_STRIDE;
        u32 free_sum = 0;
        for (i32 f = 0; f < s->free_count; f++) {
            assert(s->free_spans[f].count > 0);
            if (f > 0) {
                assert(s->free_spans[f - 1].offset + s->free_spans[f - 1].count < s->free_spans[f].offset);
            }
            free_sum += s->free_spans[f].count;
        }
        u32 retired_sum = 0;
        for (i32 j = 0; j < r->retired_span_count; j++) {
            if (r->retired_spans[j].slab_id == i + 1) retired_sum += r->retired_spans[j].count;
        }
        assert(s->used_verts + free_sum + retired_sum == s->capacity_verts);
    }
    assert(alloc_sum == r->batch_pool_allocated_bytes);
    assert(used_sum == r->batch_pool_used_bytes);
}

static void test_batch_gpu_pressure(void) {
    ui_renderer *r = calloc(1, sizeof(*r));
    assert(r);
    r->rect = r->safe_rect = (ui_rect){0, 0, 640, 480};
    ui_begin_frame(r);
    enum { batches = 300 };
    for (i32 i = 0; i < batches; i++) {
        i32 id = ui_rect_batch_create(r);
        assert(id > 0);
        ui_rect_batch_begin(r, id);
        ui_rect_batch_add(r, id, 1, 2, 3, 4, 0xffffffffu);
        ui_rect_batch_draw_range(r, id, 0, 6, 10, 20, 2, 3);
    }
    u32 clips, roots;
    assert(ui_upload_storage(r, &clips, &roots));
    assert_slab_invariants(r);
    i32 cached = 0, streamed = 0;
    for (i32 i = 0; i < batches; i++) {
        ui_rect_batch *batch = &r->rect_batches[i];
        ui_command *cmd = &r->commands[i];
        if (batch->slab_id > 0) cached++;
        if (!cmd->rect_batch_id) streamed++;
    }
    // All 300 retained batches reside inside the persistent slab pool with zero overflow.
    assert(cached == batches && streamed == 0);
    assert(r->vertex_count == 0);
    assert(ui_batch_slab_active_count(r) == 1);

    // A full command list reserves all root parameters in framed storage.
    // Uploading them must not allocate another byte of the transient ring.
    ui_begin_frame(r);
    for (i32 i = 0; i < UI_MAX_COMMANDS; i++) {
        ui_rect_batch_draw_range(r, 1, 0, 6, 0, 0, 1, 1);
    }
    assert(ui_upload_storage(r, &clips, &roots));
    assert(roots % GPU_V2_ALLOC_ALIGN == 0);
    assert((u64)roots + UI_MAX_COMMANDS * GPU_V2_ALLOC_ALIGN <= r->storage_capacity);
    gpu_addr before = gpu_frame_alloc(1, GPU_V2_ALLOC_ALIGN);
    ui_gpu_root root = {.screen_width = 640, .screen_height = 480};
    for (i32 i = 0; i < UI_MAX_COMMANDS; i++) {
        gpu_addr addr = r->storage + roots + (u64)i * GPU_V2_ALLOC_ALIGN;
        gpu_write(addr, &root, sizeof(root));
    }
    gpu_addr after = gpu_frame_alloc(1, GPU_V2_ALLOC_ALIGN);
    assert(after - before == GPU_V2_ALLOC_ALIGN);
    ui_gpu_root read = {0};
    assert(gpu_read(r->storage + roots + (UI_MAX_COMMANDS - 1) * GPU_V2_ALLOC_ALIGN,
                    &read, sizeof(read)));
    assert(read.screen_width == 640 && read.screen_height == 480);

    // Encoding a retained batch stamps its slab-relative quad_origin.
    ui_begin_frame(r);
    ui_rect_batch_draw_range(r, 2, 0, 6, 5, 6, 1, 1);
    assert(ui_plan_draws(r, false, false));
    assert(ui_upload_storage(r, &clips, &roots));
    ui_flush_frame ff = {.width = 640, .height = 480, .clip_offset = clips, .root_offset = roots};
    ui_encode_draws(r, &ff, 0, r->draw_count);
    ui_gpu_root b2_root = {0};
    assert(gpu_read(r->storage + roots, &b2_root, sizeof(b2_root)));
    assert(b2_root.quad_origin == r->rect_batches[1].gpu_offset);
    assert(r->rect_batches[1].last_gpu_frame == r->frame_serial);

    // Off-screen batches stay resident instead of thrashing after 3 frames.
    for (i32 i = 0; i <= GPU_SWAP_BUFFER_COUNT + 2; i++) {
        gpu_commit();
        ui_begin_frame(r);
    }
    ui_rect_batch_draw_range(r, 1, 0, 6, 0, 0, 1, 1);
    assert(ui_upload_storage(r, &clips, &roots));
    assert_slab_invariants(r);
    assert(r->rect_batches[0].slab_id > 0 && !r->rect_batches[0].dirty);
    assert(r->rect_batches[1].slab_id > 0 && !r->rect_batches[1].dirty);

    // Modifying a recently drawn batch retires its old span instead of overwriting in flight.
    r->rect_batches[1].last_gpu_frame = r->frame_serial;
    ui_rect_batch_begin(r, 2);
    ui_rect_batch_add(r, 2, 3, 4, 5, 6, 0x00ff00ffu);
    ui_rect_batch_draw_range(r, 2, 0, 6, 0, 0, 1, 1);
    assert(ui_upload_storage(r, &clips, &roots));
    assert(r->retired_span_count > 0);
    assert_slab_invariants(r);

    // Pressure-only LRU eviction preserves CPU vertices and marks victim dirty.
    ui_renderer_destroy(r);
    gpu_commit();

    ui_renderer *p = calloc(1, sizeof(*p));
    assert(p);
    p->rect = p->safe_rect = (ui_rect){0, 0, 640, 480};
    p->batch_pool_budget_bytes = 2400; // fits exactly 10 quads (60 vertices * 40 bytes)
    for (i32 i = 0; i < 10; i++) {
        ui_begin_frame(p);
        i32 id = ui_rect_batch_create(p);
        ui_rect_batch_begin(p, id);
        ui_rect_batch_add(p, id, i, 0, 10, 10, 0xffffffffu);
        ui_rect_batch_draw_range(p, id, 0, 6, 0, 0, 1, 1);
        assert(ui_upload_storage(p, &clips, &roots));
        p->rect_batches[id - 1].last_gpu_frame = p->frame_serial;
        gpu_commit();
    }
    for (i32 i = 0; i < GPU_SWAP_BUFFER_COUNT + 1; i++) {
        ui_begin_frame(p);
        gpu_commit();
    }
    // Draw batch 11: forces LRU eviction of batch 1, preserving batch 1's CPU data.
    ui_begin_frame(p);
    i32 id11 = ui_rect_batch_create(p);
    ui_rect_batch_begin(p, id11);
    ui_rect_batch_add(p, id11, 99, 0, 10, 10, 0xffffffffu);
    ui_rect_batch_draw_range(p, id11, 0, 6, 0, 0, 1, 1);
    assert(ui_upload_storage(p, &clips, &roots));
    assert_slab_invariants(p);
    assert(p->rect_batches[id11 - 1].slab_id > 0);
    assert(p->rect_batches[0].slab_id == 0 && p->rect_batches[0].dirty);
    assert(p->rect_batches[0].vertex_count == 6);

    // Live single-frame demand exceeding budget falls back to overflow storage cleanly.
    ui_begin_frame(p);
    for (i32 i = 1; i <= 11; i++) {
        ui_rect_batch_draw_range(p, i, 0, 6, 0, 0, 1, 1);
    }
    assert(ui_upload_storage(p, &clips, &roots));
    assert_slab_invariants(p);
    assert(p->vertex_count == 6);
    ui_renderer_destroy(p);
    gpu_commit();
}

// A Chinese glyph drawn in Latin text from the Chinese face is moved so its
// middle meets the middle of the Latin capitals beside it, whatever line
// metrics each face brings. The numbers are baloo2's H and gensen's 中.
static void test_mixed_faces_share_a_middle(void) {
    ui_renderer *r = calloc(1, sizeof(*r));
    assert(r);
    ui_vertex vertices[64];
    r->rect = r->safe_rect = (ui_rect){0, 0, 200, 100};
    r->vertices = vertices;
    r->vertex_capacity = 64;
    ui_glyph latin[] = {{.code = 'H', .width = 38, .height = 44, .y_offset = 32, .x_advance = 43}};
    ui_glyph chinese[] = {{.code = 0x4E2D, .width = 38, .height = 43, .y_offset = 4, .x_advance = 42}};
    r->fonts[UI_FONT_MAIN] = (ui_font){.glyphs = latin, .glyph_count = 1, .texture_width = 512, .texture_height = 416, .font_size = 64};
    r->fonts[UI_FONT_ZH] = (ui_font){.glyphs = chinese, .glyph_count = 1, .texture_width = 2541, .texture_height = 2620, .font_size = 42};
    ui_detect_cap_metrics(&r->fonts[UI_FONT_MAIN]);
    ui_detect_cap_metrics(&r->fonts[UI_FONT_ZH]);
    assert(r->fonts[UI_FONT_MAIN].middle == 54.0 && r->fonts[UI_FONT_ZH].middle == 25.5);
    ui_draw_text(r, 0, 10, "H\xe4\xb8\xad", 20, 0xffffffffu, UI_FONT_MAIN);
    assert(r->vertex_count == 12);
    // Each quad's top and bottom: its first vertex and its third.
    const f64 latin_middle = (vertices[0].y + vertices[2].y) * 0.5;
    const f64 chinese_middle = (vertices[6].y + vertices[8].y) * 0.5;
    assert(fabs(latin_middle - (10.0 + UI_CANONICAL_MIDDLE * 20.0)) < 1e-4);
    assert(fabs(chinese_middle - latin_middle) < 1e-4);
    free(r);
}

// Separate draw calls in UI_FONT_MAIN, UI_FONT_MONO, and UI_FONT_ZH share the
// exact same visual vertical midpoint both at the same raw y and when centered
// with ui_text_v_center_y, even when each atlas carries a different cap offset.
static void test_separate_faces_and_v_center_align(void) {
    ui_renderer *r = calloc(1, sizeof(*r));
    assert(r);
    ui_vertex vertices[64];
    r->rect = r->safe_rect = (ui_rect){0, 0, 200, 100};
    r->vertices = vertices;
    r->vertex_capacity = 64;
    ui_glyph main_glyphs[] = {{.code = 'H', .width = 28, .height = 34, .y_offset = 6, .x_advance = 30}};
    ui_glyph mono_glyphs[] = {{.code = '0', .width = 22, .height = 36, .y_offset = 14, .x_advance = 24},
                              {.code = 'H', .width = 21, .height = 35, .y_offset = 14, .x_advance = 24}};
    ui_glyph zh_glyphs[] = {{.code = 0x4E2D, .width = 38, .height = 43, .y_offset = 4, .x_advance = 42}};
    r->fonts[UI_FONT_MAIN] = (ui_font){.glyphs = main_glyphs, .glyph_count = 1, .texture_width = 512, .texture_height = 512, .font_size = 42};
    r->fonts[UI_FONT_MONO] = (ui_font){.glyphs = mono_glyphs, .glyph_count = 2, .texture_width = 512, .texture_height = 512, .font_size = 42};
    r->fonts[UI_FONT_ZH] = (ui_font){.glyphs = zh_glyphs, .glyph_count = 1, .texture_width = 2541, .texture_height = 2620, .font_size = 42};
    ui_detect_cap_metrics(&r->fonts[UI_FONT_MAIN]);
    ui_detect_cap_metrics(&r->fonts[UI_FONT_MONO]);
    ui_detect_cap_metrics(&r->fonts[UI_FONT_ZH]);
    assert(r->fonts[UI_FONT_MONO].middle == 31.5 && r->fonts[UI_FONT_ZH].middle == 25.5);

    const f64 ty_main = ui_text_v_center_y(r, 20.0, 40.0, 16.0, UI_FONT_MAIN);
    const f64 ty_mono = ui_text_v_center_y(r, 20.0, 40.0, 16.0, UI_FONT_MONO);
    const f64 ty_zh = ui_text_v_center_y(r, 20.0, 40.0, 16.0, UI_FONT_ZH);
    assert(fabs(ty_main - ty_mono) < 1e-6 && fabs(ty_mono - ty_zh) < 1e-6);

    ui_draw_text(r, 0.0, ty_main, "H", 16.0, 0xffffffffu, UI_FONT_MAIN);
    ui_draw_text(r, 20.0, ty_mono, "H", 16.0, 0xffffffffu, UI_FONT_MONO);
    ui_draw_text(r, 40.0, ty_zh, "\xe4\xb8\xad", 16.0, 0xffffffffu, UI_FONT_ZH);
    assert(r->vertex_count == 18);
    for (i32 i = 0; i < 3; i++) {
        const f64 mid = (vertices[i * 6 + 0].y + vertices[i * 6 + 2].y) * 0.5;
        assert(fabs(mid - 40.0) < 1e-4);
    }

    r->vertex_count = 0;
    ui_draw_text(r, 0.0, 12.0, "H", 20.0, 0xffffffffu, UI_FONT_MAIN);
    ui_draw_text(r, 20.0, 12.0, "H", 20.0, 0xffffffffu, UI_FONT_MONO);
    ui_draw_text(r, 40.0, 12.0, "\xe4\xb8\xad", 20.0, 0xffffffffu, UI_FONT_ZH);
    assert(r->vertex_count == 18);
    for (i32 i = 0; i < 3; i++) {
        const f64 mid = (vertices[i * 6 + 0].y + vertices[i * 6 + 2].y) * 0.5;
        assert(fabs(mid - (12.0 + UI_CANONICAL_MIDDLE * 20.0)) < 1e-4);
    }
    free(r);
}

// A preview shrinks into its cell inside a transparent border, averages
// colour by coverage, and draws from that cell of the one preview texture.
static void test_preview(void) {
    ui_renderer *r = calloc(1, sizeof(*r));
    assert(r);
    ui_vertex vertices[64];
    r->rect = (ui_rect){0, 0, 1000, 1000};
    r->vertices = vertices;
    r->vertex_capacity = 64;
    r->preview_pixels = calloc((size_t)UI_PREVIEW_SIZE * UI_PREVIEW_SIZE, 4);
    assert(r->preview_pixels);
    // 508 x 254: halves to 254 x 127. Even columns are opaque red, odd ones
    // transparent green, so each 2 x 2 box is half-covered pure red.
    io_image image = {.width = 508, .height = 254, .channels = 4};
    image.data = calloc((size_t)image.width * image.height, 4);
    assert(image.data);
    for (i32 i = 0; i < image.width * image.height; i++) {
        u8 *px = image.data + (size_t)i * 4;
        if ((i % image.width) % 2 == 0) {
            px[0] = 255;
            px[3] = 255;
        } else {
            px[1] = 255;
        }
    }
    const i32 slot = UI_PREVIEW_COLUMNS + 1;
    memset(r->preview_pixels, 0x7f, (size_t)UI_PREVIEW_SIZE * UI_PREVIEW_SIZE * 4);
    ui_preview_compose(r, slot, &image);
    r->preview_used[slot] = true;
    assert(r->preview_cell_widths[slot] == 254 && r->preview_cell_heights[slot] == 127);
    assert(ui_preview_width(r, slot + 1) == 508 && ui_preview_height(r, slot + 1) == 254);
    const i32 cx = UI_PREVIEW_CELL, cy = UI_PREVIEW_CELL;
    const u8 *border = r->preview_pixels + ((size_t)cy * UI_PREVIEW_SIZE + cx) * 4;
    assert(border[0] == 0 && border[3] == 0);
    const u8 *inside = r->preview_pixels + ((size_t)(cy + 1) * UI_PREVIEW_SIZE + cx + 1) * 4;
    assert(inside[0] == 255 && inside[1] == 0 && inside[3] == 128);
    const u8 *below = r->preview_pixels + ((size_t)(cy + 1 + 127) * UI_PREVIEW_SIZE + cx + 1) * 4;
    assert(below[3] == 0);
    // A neighbouring cell is left alone.
    assert(r->preview_pixels[((size_t)cy * UI_PREVIEW_SIZE + cx - 1) * 4] == 0x7f);

    ui_preview_draw(r, slot + 1, 10, 20, 100, 50, 0xffffffffu);
    assert(r->vertex_count == 6 && r->command_count == 1);
    assert(r->commands[0].texture_id == UI_PREVIEW_TEXTURE);
    r->preview_texture = 77;
    assert(ui_command_rgba(r, &r->commands[0]) == 77);
    f32 u_min = 1, v_min = 1, u_max = 0, v_max = 0;
    for (i32 i = 0; i < r->vertex_count; i++) {
        u_min = fminf(u_min, vertices[i].u);
        v_min = fminf(v_min, vertices[i].v);
        u_max = fmaxf(u_max, vertices[i].u);
        v_max = fmaxf(v_max, vertices[i].v);
    }
    assert(fabsf(u_min * UI_PREVIEW_SIZE - (cx + 1)) < 0.01f);
    assert(fabsf(v_min * UI_PREVIEW_SIZE - (cy + 1)) < 0.01f);
    assert(fabsf(u_max * UI_PREVIEW_SIZE - (cx + 1 + 254)) < 0.01f);
    assert(fabsf(v_max * UI_PREVIEW_SIZE - (cy + 1 + 127)) < 0.01f);

    // A released id no longer draws.
    ui_preview_release(r, slot + 1);
    ui_preview_draw(r, slot + 1, 10, 20, 100, 50, 0xffffffffu);
    assert(r->vertex_count == 6 && ui_preview_width(r, slot + 1) == 0);
    assert(ui_preview_load(r, "") == 0);
    free(image.data);
    free(r->preview_pixels);
    free(r);
}

static void test_world_scopes(void) {
    ui_renderer *r = calloc(1, sizeof(*r));
    assert(r);
    r->rect = r->safe_rect = (ui_rect){0, 0, 200, 100};
    ui_begin_frame(r);
    f32 vp[16] = {1,0,0,0, 0,1,0,0, 0,0,1,0, 0,0,0,1};
    f32 model[16] = {.01f,0,0,0, 0,.02f,0,0, 0,0,1,0, -.5f,-.5f,.4f,1};
    assert(ui_begin_world(r, vp, model));
    assert(!ui_begin_world(r, vp, model));
    ui_fill_rect(r, 10, 20, 20, 20, 0xffffffffu, 0);
    ui_end_world(r);
    const f32 first_translation = r->planes[0][12];
    model[12] = .25f;
    assert(ui_begin_world(r, vp, model));
    ui_fill_rect(r, 10, 20, 20, 20, 0xffffffffu, 0);
    ui_end_world(r);
    assert(r->plane_count == 2 && r->planes[0][12] == first_translation);
    assert(fabsf(r->planes[1][12] - r->planes[0][12] - .75f) < 1e-5f);
    assert(r->commands[0].plane == 1 && r->commands[1].plane == 2);
    assert(ui_plan_draws(r, false, false) && r->draw_count == 2);
    assert((r->vertices[0].meta & UI_META_WORLD) != 0);
    assert((r->draws[0].batch_meta & UI_META_WORLD) != 0);
    assert(ui_command_projection(r, &r->commands[0], true, true) == 1);
    // Conversion from the native renderer's drawable NDC recovers local UI.
    const f64 nx = 2.0 * 10 / 200 - 1.0, ny = 1.0 - 2.0 * 20 / 100;
    const f32 *m = r->planes[0];
    assert(fabs(m[0] * nx + m[4] * ny + m[12] - (-.4)) < 1e-5);
    assert(fabs(m[1] * nx + m[5] * ny + m[13] - (-.1)) < 1e-5);
    assert(fabs(m[14] - .4) < 1e-5);
    ui_fill_rect(r, 0, 0, 10, 10, 0xffffffffu, 0);
    assert(ui_plan_draws(r, false, false) && r->draw_count == 3);
    assert((r->vertices[r->commands[2].vertex_offset].meta & UI_META_WORLD) == 0);
    const i32 batch = ui_rect_batch_create(r);
    ui_rect_batch_begin(r, batch);
    ui_rect_batch_add(r, batch, 0, 0, 10, 10, 0xffffffffu);
    assert(ui_rect_batch_end(r, batch));
    assert(ui_begin_world(r, vp, model));
    ui_rect_batch_draw(r, batch);
    ui_end_world(r);
    assert(ui_plan_draws(r, false, false) && r->draw_count == 4);
    assert(r->draws[3].command >= 0 && (r->draws[3].batch_meta & UI_META_WORLD));
    ui_rect_batch_destroy(r, batch);
    ui_begin_frame(r);
    assert(r->plane_count == 0 && r->current_plane == 0);
    assert(!ui_begin_world(r, NULL, model));
    for (i32 i = 0; i < UI_MAX_PLANES; i++) { assert(ui_begin_world(r, vp, model)); ui_end_world(r); }
    assert(!ui_begin_world(r, vp, model));
    free(r->vertices); free(r->draws); free(r);
}

static void test_nsfont_builtin_assets(void) {
    // Keep ns_type allocators linked for io.dylib when running under debug builds.
    void *keep = ns_malloc(1);
    ns_free(keep);
    ui_renderer *r = calloc(1, sizeof(*r));
    assert(r);
    assert(ui_load_builtin_font(r));
    assert(r->fonts[UI_FONT_MAIN].glyph_count > 50);
    assert(r->fonts[UI_FONT_MONO].glyph_count > 50);
    assert(r->fonts[UI_FONT_MAIN].distance_range == 4 && r->fonts[UI_FONT_MONO].distance_range == 4);
    assert(r->fonts[UI_FONT_MAIN].texture_width == 512 && r->fonts[UI_FONT_MAIN].texture_height == 512);
    assert(ui_font_glyph(&r->fonts[UI_FONT_MAIN], 'A') != NULL);
    assert(ui_font_glyph(&r->fonts[UI_FONT_MONO], '0') != NULL);
    io_image *main_img = ui_font_image_load(r->font_main_image);
    assert(main_img && main_img->width == 512 && main_img->height == 512 && main_img->channels == 4);
    io_image_destroy(main_img);

    assert(ui_load_builtin_chinese_font(r));
    assert(r->fonts[UI_FONT_ZH].glyph_count > 3000);
    assert(r->fonts[UI_FONT_ZH].distance_range == 4);
    assert(ui_font_glyph(&r->fonts[UI_FONT_ZH], 0x4E2D) != NULL);
    io_image *zh_img = ui_font_image_load(r->font_zh_image);
    assert(zh_img && zh_img->width > 0 && zh_img->height > 0 && zh_img->channels == 4);
    const i32 zh_w = zh_img->width, zh_h = zh_img->height;
    assert(zh_w == (i32)r->fonts[UI_FONT_ZH].texture_width && zh_h == (i32)r->fonts[UI_FONT_ZH].texture_height);
    io_image_destroy(zh_img);

    // An in-flight job only owns its snapshot. Changing fonts invalidates
    // it, and window teardown can discard a decoded result without a GPU.
    assert(!ui_font_job_needed(r));
    r->font_zh_requested = true;
    ui_font_job *stale = ui_font_job_next(r);
    assert(stale && !ui_font_job_next(r));
    assert(ui_load_builtin_chinese_font(r));
    assert(!ui_font_job_finish(r, stale));
    assert(!r->font_zh_texture_failed);
    r->font_zh_requested = true;
    ui_font_job *closing = ui_font_job_next(r);
    assert(closing);

    for (i32 i = 0; i < UI_FONT_COUNT; i++) free(r->fonts[i].glyphs);
    free(r);
    ui_font_job_decode(closing);
    const i32 pack_w = zh_w >= 512 ? zh_w : 512;
    assert(closing->texels && closing->width == pack_w && closing->height == 512 + UI_FONT_PACK_GUTTER + zh_h);
    assert(!ui_font_job_finish(NULL, closing));
}

static void test_ui_dynamic_fonts(void) {
    // 1. Default renderer starts with zero font dependency.
    ui_renderer *r = calloc(1, sizeof(*r));
    assert(r);
    r->vertex_capacity = 64;
    r->vertices = calloc((size_t)r->vertex_capacity, sizeof(ui_vertex));
    assert(r->vertices);
    ui_apply_configured_fonts(r);
    for (i32 i = 0; i < UI_FONT_COUNT; i++) assert(r->fonts[i].glyph_count == 0);
    assert(r->font_main_image[0] == '\0' && r->font_mono_image[0] == '\0' && r->font_zh_image[0] == '\0');
    assert(r->font_texture_failed);
    assert(ui_text_width(r, "hello", 16.0, UI_FONT_MAIN) > 0.0);
    ui_draw_text(r, 0.0, 0.0, "a\nb", 16.0, 0xffffffffu, UI_FONT_MAIN);

    // 2. Loading a single slot leaves the other slots untouched.
    assert(ui_load_font_file(r, UI_FONT_MAIN, "lib/assets/latin_mono.nsfont"));
    assert(r->fonts[UI_FONT_MAIN].glyph_count > 50);
    assert(r->fonts[UI_FONT_MONO].glyph_count == 0);
    assert(!ui_separate_mono_atlas(r));

    // 3. Loading a separate atlas into UI_FONT_MONO packs MAIN + MONO together.
    assert(ui_load_font_file(r, UI_FONT_MONO, "lib/assets/avant_garde_bold.nsfont"));
    assert(r->fonts[UI_FONT_MONO].glyph_count > 50);
    assert(ui_separate_mono_atlas(r));
    ui_font_job job = {0};
    ui_font_job_paths(r, &job, false);
    assert(job.main_path[0] && job.mono_path[0] && strcmp(job.main_path, job.mono_path) != 0);
    ui_font_job_decode(&job);
    const i32 main_w = (i32)r->fonts[UI_FONT_MAIN].texture_width;
    const i32 main_h = (i32)r->fonts[UI_FONT_MAIN].texture_height;
    const i32 mono_w = (i32)r->fonts[UI_FONT_MONO].texture_width;
    const i32 mono_h = (i32)r->fonts[UI_FONT_MONO].texture_height;
    const i32 exp_w = main_w >= mono_w ? main_w : mono_w;
    const i32 exp_h = main_h + UI_FONT_PACK_GUTTER + mono_h;
    assert(job.texels && job.width == exp_w && job.height == exp_h);
    free(job.texels);

    // 4. Clearing a slot unloads its glyphs and path.
    assert(ui_load_font_file(r, UI_FONT_MAIN, ""));
    assert(r->fonts[UI_FONT_MAIN].glyph_count == 0 && r->font_main_image[0] == '\0');
    assert(!ui_separate_mono_atlas(r));
    for (i32 i = 0; i < UI_FONT_COUNT; i++) free(r->fonts[i].glyphs);
    free(r->vertices);
    free(r);

    // 5. Dynamic process-wide default font path configuration.
    ui_set_font_path(UI_FONT_MAIN, "lib/assets/latin_mono.nsfont");
    ui_renderer *r2 = calloc(1, sizeof(*r2));
    assert(r2);
    ui_apply_configured_fonts(r2);
    assert(r2->fonts[UI_FONT_MAIN].glyph_count > 50);
    assert(r2->fonts[UI_FONT_MONO].glyph_count == 0);
    for (i32 i = 0; i < UI_FONT_COUNT; i++) free(r2->fonts[i].glyphs);
    free(r2);

    ui_set_font_path(UI_FONT_MAIN, "");
    ui_renderer *r3 = calloc(1, sizeof(*r3));
    assert(r3);
    ui_apply_configured_fonts(r3);
    assert(r3->fonts[UI_FONT_MAIN].glyph_count == 0 && r3->font_texture_failed);
    for (i32 i = 0; i < UI_FONT_COUNT; i++) free(r3->fonts[i].glyphs);
    free(r3);
    g_ui_font_paths_set[UI_FONT_MAIN] = false;
}

static void test_ui_shader_bindings_and_quad_origin(void) {
    // A retained slab may be too small to contain a projection. Both
    // stages must return the inline root column before loading storage.
    const char *stages[] = {sdk_ui_hlsl_vs, sdk_ui_hlsl_fs};
    for (size_t i = 0; i < 2; ++i) {
        const char *source = stages[i];
        assert(strstr(source, "ByteAddressBuffer ns_storage_buffer_0 : register(t19);"));
        assert(!strstr(source, "RWByteAddressBuffer"));
        const char *projection = strstr(source, "float4 ui_projection(");
        assert(projection);
        const char *guard = strstr(projection, "if (ns_root_f32(30) > 0.5)");
        const char *root = strstr(projection, "return ui_root_quad(");
        const char *storage = strstr(projection, "return ui_quad(");
        assert(guard && root && storage && guard < root && root < storage);
    }
    assert(strstr(sdk_ui_hlsl_vs, "asuint(ns_root_f32(7))"));
    assert(strstr(sdk_ui_hlsl_fs, "nointerpolation uint meta"));
    {
        uint32_t *vs_w = NULL, *fs_w = NULL;
        size_t vs_wc = 0, fs_wc = 0;
        ns_spirv_info vs_info = {0}, fs_info = {0};
        assert(ns_spirv_is_encoded(sdk_ui_spirv_vs) && ns_spirv_decode(sdk_ui_spirv_vs, &vs_w, &vs_wc));
        assert(ns_spirv_is_encoded(sdk_ui_spirv_fs) && ns_spirv_decode(sdk_ui_spirv_fs, &fs_w, &fs_wc));
        assert(ns_spirv_reflect(vs_w, vs_wc, &vs_info) && (vs_info.usage & NS_SPIRV_USE_ROOT) && vs_info.storage_slot_count >= 1 && vs_info.flat_decorations >= 1);
        assert(ns_spirv_reflect(fs_w, fs_wc, &fs_info) && (fs_info.usage & NS_SPIRV_USE_ROOT) && fs_info.flat_decorations >= 1);
        free(vs_w);
        free(fs_w);
    }
    assert(strstr(sdk_ui_msl_fs, "uint meta [[flat]]"));

    // Verify ui_encode_draws stamps root.quad_origin == vertex_offset for both
    // immediate draws with non-zero vertex_offset and retained draws.
    ui_renderer *r = calloc(1, sizeof(*r));
    assert(r);
    r->rect = r->safe_rect = (ui_rect){0, 0, 200, 100};
    for (i32 i = 0; i < UI_MAX_TEXTURES; i++) r->textures[i] = 100 + (u32)i;
    ui_begin_frame(r);
    // Immediate draw 0 (vertex_offset 0) with texture 3.
    r->current_texture_id = 3;
    ui_push_quad_ex(r, 0, 0, 10, 10, 0, 0, 1, 1, 0xffffffffu, UI_KIND_IMAGE, 0, 0, 0);
    // Immediate draw 1 (vertex_offset 6) with texture 4.
    r->current_texture_id = 4;
    ui_push_quad_ex(r, 10, 0, 20, 10, 0, 0, 1, 1, 0xffffffffu, UI_KIND_IMAGE, 0, 0, 0);
    assert(ui_plan_draws(r, false, false));
    assert(r->draw_count == 2);
    assert(r->draws[0].command == -1 && r->draws[0].vertex_offset == 0);
    assert(r->draws[1].command == -1 && r->draws[1].vertex_offset == 6);

    ui_flush_frame f = {.width = 200, .height = 100};
    assert(ui_upload_storage(r, &f.clip_offset, &f.root_offset));
    ui_encode_draws(r, &f, 0, r->draw_count);

    ui_gpu_root root0 = {0}, root1 = {0};
    assert(gpu_read(r->storage + f.root_offset + 0u * GPU_V2_ALLOC_ALIGN, &root0, sizeof(root0)));
    assert(gpu_read(r->storage + f.root_offset + 1u * GPU_V2_ALLOC_ALIGN, &root1, sizeof(root1)));
    assert(root0.quad_origin == 0u);
    assert(root1.quad_origin == 6u);
    assert(root0.rgba_texture == 100.0f && root1.rgba_texture == 101.0f);
    assert(root0.font_texture == root0.rgba_texture && root1.font_texture == root1.rgba_texture);
    assert(root1.screen_width == 200.0f && root1.screen_height == 100.0f);
    ui_renderer_destroy(r);
    gpu_commit();
}

static void test_rrect_sdf_primitives(void) {
    assert(strstr(sdk_ui_msl_fs, "ui_rounded_opacity("));
    assert(ns_spirv_is_encoded(sdk_ui_spirv_fs));
    assert(strstr(sdk_ui_hlsl_fs, "ui_rounded_opacity("));

    ui_renderer *r = calloc(1, sizeof(*r));
    assert(r);
    r->rect = r->safe_rect = (ui_rect){0, 0, 200, 100};
    assert(ui_pixel_snap(r));
    ui_set_pixel_scale(r, 1.0);
    assert(fabs(ui_pixel_scale(r) - 1.0) < 1e-9);

    // 1) Four SDF primitives each emit 6 vertices and merge into one draw call
    //    while preserving the upper 19-bit stroke thickness in meta.
    ui_begin_frame(r);
    ui_fill_round_rect(r, 10, 10, 40, 20, 3.0, 0xffffffffu, 0.0);
    ui_stroke_round_rect(r, 10, 10, 40, 20, 3.0, 1.0, 0xffffffffu, 0.0);
    ui_stroke_rect(r, 60, 10, 40, 20, 1.0, 0xffffffffu, 0.0);
    ui_stroke_circle(r, 130, 20, 10.0, 1.0, 0xffffffffu, 0.0);
    assert(r->command_count == 1 && r->vertex_count == 24);
    assert(r->commands[0].kind == UI_KIND_RRECT_SDF);
    assert(ui_plan_draws(r, false, false));
    assert(r->draw_count == 1);
    assert((r->vertices[0].meta & UI_RRECT_META_MASK) == UI_KIND_RRECT_SDF);
    assert((r->vertices[0].meta >> UI_RRECT_META_SHIFT) == 0u);
    assert((r->vertices[6].meta & UI_RRECT_META_MASK) == UI_KIND_RRECT_SDF);
    assert((r->vertices[6].meta >> UI_RRECT_META_SHIFT) == 256u);
    assert((r->vertices[12].meta >> UI_RRECT_META_SHIFT) == 256u);
    assert((r->vertices[18].meta >> UI_RRECT_META_SHIFT) == 256u);

    // 2) Both (x, y, w, h) and (x+0.5, y+0.5, w-1, h-1) align outer edges to
    //    exact integer physical pixels across all target DPI scales.
    const f64 scales[] = {1.0, 1.25, 1.5, 1.75, 2.0, 3.0};
    for (i32 si = 0; si < 6; si++) {
        const f64 s = scales[si];
        ui_set_pixel_scale(r, s);
        ui_begin_frame(r);
        ui_stroke_round_rect(r, 12.0, 12.0, 64.0, 28.0, 3.0, 1.0, 0xffffffffu, 0.0);
        ui_stroke_round_rect(r, 12.5, 12.5, 63.0, 27.0, 3.0, 1.0, 0xffffffffu, 0.0);
        const ui_vertex *a = &r->vertices[0];
        const ui_vertex *b = &r->vertices[6];
        const f64 acx = a->x - a->u, acy = a->y - a->v;
        const f64 ax0 = acx - a->range, ax1 = acx + a->range;
        const f64 ay0 = acy - a->weight, ay1 = acy + a->weight;
        assert(fabs(ax0 * s - floor(ax0 * s + 0.5)) < 1e-4);
        assert(fabs(ax1 * s - floor(ax1 * s + 0.5)) < 1e-4);
        assert(fabs(ay0 * s - floor(ay0 * s + 0.5)) < 1e-4);
        assert(fabs(ay1 * s - floor(ay1 * s + 0.5)) < 1e-4);
        if (s == 1.0) {
            const f64 bcx = b->x - b->u, bcy = b->y - b->v;
            assert(fabs(ax0 - 12.0) < 1e-4 && fabs(ax1 - 76.0) < 1e-4);
            assert(fabs((bcx - b->range) - ax0) < 1e-4 && fabs((bcx + b->range) - ax1) < 1e-4);
            assert(fabs((bcy - b->weight) - ay0) < 1e-4 && fabs((bcy + b->weight) - ay1) < 1e-4);
            assert(fabs(a->softness - 3.0) < 1e-4 && fabs(b->softness - 3.5) < 1e-4);
        }
        // 0.5pt hairline snaps to minimum 1 physical pixel width.
        ui_begin_frame(r);
        ui_stroke_round_rect(r, 12.0, 12.0, 64.0, 28.0, 3.0, 0.5, 0xffffffffu, 0.0);
        const u32 fixed = r->vertices[0].meta >> UI_RRECT_META_SHIFT;
        assert(fabs((f64)fixed / 256.0 - fmax(0.5, 1.0 / s)) < 0.01);
    }

    // 3) Unsnapped mode and tilted planes emit exact sub-pixel coordinates and
    //    thickness without clamping or snapping.
    ui_set_pixel_scale(r, 1.0);
    ui_set_pixel_snap(r, false);
    assert(!ui_pixel_snap(r));
    ui_begin_frame(r);
    ui_stroke_round_rect(r, 10.25, 10.25, 40.0, 20.0, 3.0, 0.5, 0xffffffffu, 0.0);
    assert((r->vertices[0].meta >> UI_RRECT_META_SHIFT) == 128u);
    assert(fabs((r->vertices[0].x - r->vertices[0].u) - 30.25) < 1e-4);
    ui_set_pixel_snap(r, true);
    ui_begin_frame(r);
    ui_begin_plane(r, 100, 50, 0.3, 0.0, 400, 0, 0, 200, 100);
    ui_stroke_round_rect(r, 10.25, 10.25, 40.0, 20.0, 3.0, 0.5, 0xffffffffu, 0.0);
    ui_end_plane(r);
    assert((r->vertices[0].meta >> UI_RRECT_META_SHIFT) == 128u);

    // 4) radius == 0 works for both SDF and feathered fallback.
    ui_begin_frame(r);
    ui_fill_round_rect(r, 10, 10, 40, 20, 0.0, 0xffffffffu, 0.0);
    assert(r->vertex_count == 6 && r->vertices[0].softness == 0.0f);
    ui_begin_frame(r);
    ui_fill_round_rect(r, 10, 10, 40, 20, 0.0, 0xffffffffu, 3.0);
    assert(r->vertex_count > 6);

    // 5) Thin fill_rect divider and feather=0 stroke_line snap to 1 physical px.
    ui_begin_frame(r);
    ui_fill_rect(r, 10.0, 20.3, 50.0, 0.5, 0xffffffffu, 0.0);
    assert(r->vertex_count == 6);
    assert(fabs(r->vertices[0].y - 20.0) < 1e-4 && fabs(r->vertices[2].y - 21.0) < 1e-4);
    ui_begin_frame(r);
    ui_stroke_line(r, 10.0, 20.0, 60.0, 20.0, 0.5, 0xffffffffu, 0.0);
    assert(r->vertex_count == 6);
    assert(fabs(r->vertices[0].y - 21.0) < 1e-4 && fabs(r->vertices[2].y - 20.0) < 1e-4);

    ui_renderer_destroy(r);
    gpu_commit();
}

int main(void) {
    test_rrect_sdf_primitives();
    test_ui_shader_bindings_and_quad_origin();
    test_nsfont_builtin_assets();
    test_ui_dynamic_fonts();
    test_world_scopes();
    test_preview();
    test_plane_spin();
    test_mixed_faces_share_a_middle();
    test_separate_faces_and_v_center_align();
    test_batch_gpu_pressure();
    test_one_draw();
    test_batch_text_range("@@AB\nA!!", 2, 4, "AB\nA");
    test_batch_text_range("@@A一B!!", 2, 5, "A一B");
    test_batch_text_range("@@一A!!", 2, 4, "一A");
    test_batch_text_range("@@A\xe4\xb8!!", 2, 3, "A\xe4\xb8");
    test_batch_text_range("@@A", 2, 99, "A");
    test_batch_text_range("@@A", 99, 3, "");
    test_batch_mixed_msdf_faces();
    test_batch_append();
    test_panel();
    test_joined_triangles(0.0);
    test_joined_triangles(-1.0);
    test_standalone_feather();
    test_line_feather(10, 20, 90, 20, 2, 1.5);
    test_line_feather(20, 90, 20, 10, 2, 1.5);
    test_line_feather(10, 10, 70, 90, 2, 1.5);
    test_line_feather(10, 20, 90, 20, 2, 0);
    test_line_feather(10, 10, 70, 90, 2, 0);
    test_line_feather(20, 90, 20, 10, 2, -1);
    test_line_feather(10, 20, 90, 20, 1, 3);
    test_arc_coverage_mode(0);
    test_arc_coverage_mode(-1);
    test_arc_coverage_mode(1.5);
    test_ring_sector();
    puts("ui triangle, line and arc coverage tests passed");
    return 0;
}
