#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wnullability-completeness"
#include "../lib/src/view.osx.m"
#pragma clang diagnostic pop

static i32 terminate_count;

static void unexpected_frame(view *v) {
    ns_unused(v);
    assert(false && "frame callback ran during termination");
}

static void on_terminate(view *v) {
    terminate_count++;
    assert(view_mtk_view.isPaused);
    assert(!view_mtk_view.enableSetNeedsDisplay);

    // A frame-rate change and a queued draw can arrive during teardown.
    view_set_frame_per_second(v, 120);
    assert(view_mtk_view.isPaused);
    assert(!view_mtk_view.enableSetNeedsDisplay);
    [(ViewDelegate *)view_mtk_view.delegate drawInMTKView:view_mtk_view];
}

static void test_status_agent(void) {
    const char *items = "~Waiting\n-\nMute\n-\nQuit";
    assert(view_status_wait("mic", "Microphone", items, 1) == -1);
    assert(NSApp.activationPolicy == NSApplicationActivationPolicyAccessory);
    assert(!view_window && !view_mtk_view);
    assert(view_status_item.visible && view_status_item.button.image);
    assert(view_status_item.button.title.length == 0);
    NSMenu *menu = view_status_item.menu;
    assert(menu.numberOfItems == 5 && ![menu itemAtIndex:0].enabled);
    assert([menu itemAtIndex:1].separatorItem);
    [menu performActionForItemAtIndex:2];
    assert(view_status_wait("mic", "Microphone", items, 0) == 2);
    assert(view_status_item.menu == menu);
    assert(view_status_wait("mic.slash.fill", "Microphone", "~Waiting\n-\nUnmute\n-\nQuit", 0) == -1);
    assert([view_status_item.menu itemAtIndex:2].enabled);
    [view_status_item.menu performActionForItemAtIndex:4];
    assert(view_status_wait("mic.slash.fill", "Microphone", items, 0) == 4);
    assert(view_status_wait("", "", "", 0) == -1);
    assert(!view_status_item && !view_status_target);
}

int main(void) {
    @autoreleasepool {
        test_status_agent();
        ViewDelegate *delegate = [[ViewDelegate alloc] init];
        view_mtk_view = [[MTKView alloc] init];
        view_mtk_view.delegate = delegate;
        _view.on_frame = unexpected_frame;
        _view.on_terminate = on_terminate;
        view_set_frame_per_second(&_view, 60);
        assert(!view_mtk_view.isPaused);

        view_osx_finish();
        view_osx_finish();
        assert(terminate_count == 1);

        [view_mtk_view release];
        [delegate release];
        puts("view_osx_terminate_test: passed");
    }
    return 0;
}
