#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wnullability-completeness"
#include "../lib/src/view.osx.m"
#pragma clang diagnostic pop

int main(void) {
    @autoreleasepool {
        view *v = view_create("titlebar test", 800, 600);
        assert(v != NULL);
        assert(view_window != nil);

        const NSWindowStyleMask mask = [view_window styleMask];
        assert((mask & NSWindowStyleMaskTitled) != 0);
        assert((mask & NSWindowStyleMaskClosable) != 0);
        assert((mask & NSWindowStyleMaskMiniaturizable) != 0);
        assert((mask & NSWindowStyleMaskResizable) != 0);
        assert((mask & NSWindowStyleMaskFullSizeContentView) != 0);
        assert([view_window titlebarAppearsTransparent] == YES);
        assert([view_window titleVisibility] == NSWindowTitleHidden);
        if (@available(macOS 11.0, *)) {
            assert([view_window titlebarSeparatorStyle] == NSTitlebarSeparatorStyleNone);
        }

        // Windowed full-size content view keeps safe_area_top at 0 so chrome
        // owns the top edge while shifting controls past inset_left.
        assert(v->safe_area_top == 0.0);
        assert(view_titlebar_height(v) == 32.0);
        assert(view_titlebar_inset_left(v) > 60.0);
        assert(view_titlebar_inset_right(v) == 0.0);
        assert(view_titlebar_hovered_button(v) == 0);
        assert(view_titlebar_pressed_button(v) == 0);
        assert(!view_window_is_fullscreen(v));

        // No-drag hit regions.
        view_titlebar_clear_rects(v);
        assert(!view_titlebar_is_no_drag(v, 100.0, 10.0));
        view_titlebar_add_no_drag(v, 80.0, 0.0, 120.0, 32.0);
        assert(view_titlebar_is_no_drag(v, 80.0, 0.0));
        assert(view_titlebar_is_no_drag(v, 199.0, 31.0));
        assert(!view_titlebar_is_no_drag(v, 200.0, 10.0));
        assert(!view_titlebar_is_no_drag(v, 100.0, 32.0));
        view_titlebar_clear_rects(v);
        assert(!view_titlebar_is_no_drag(v, 100.0, 10.0));

        // Custom titlebar height updates cleanly.
        view_set_titlebar_height(v, 40.0);
        assert(view_titlebar_height(v) == 40.0);
        view_set_titlebar_height(v, -5.0);
        assert(view_titlebar_height(v) == 0.0);
        view_set_titlebar_height(v, 32.0);

        // Foreign view structs (e.g. ns_scope guest views) get zero insets.
        view guest = {0};
        assert(view_titlebar_height(&guest) == 0.0);
        assert(view_titlebar_inset_left(&guest) == 0.0);
        assert(view_titlebar_inset_right(&guest) == 0.0);
        assert(!view_window_is_maximized(&guest));
        assert(!view_window_is_fullscreen(&guest));

        puts("view_osx_titlebar_test: passed");
    }
    return 0;
}
