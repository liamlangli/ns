#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wnullability-completeness"
#include "../lib/src/view.osx.m"
#pragma clang diagnostic pop

#include <math.h>

static void send_scroll_event(ViewMTKView *v, CGEventRef cg, BOOL expected_precise) {
    assert(cg != NULL);
    NSEvent *ev = [NSEvent eventWithCGEvent:cg];
    assert(ev != nil);
    assert([ev hasPreciseScrollingDeltas] == expected_precise);
    [v scrollWheel:ev];
}

int main(void) {
    @autoreleasepool {
        ViewMTKView *v = [[ViewMTKView alloc] init];

        // 1. Notched mouse wheel, 1 line vertical.
        CGEventRef cg1 = CGEventCreateScrollWheelEvent2(NULL, kCGScrollEventUnitLine, 1, 1, 0, 0);
        send_scroll_event(v, cg1, NO);
        CFRelease(cg1);
        assert(fabs(_view.scroll_y - 40.0) < 1e-6);
        assert(fabs(_view.scroll_x) < 1e-6);
        view_input_reset(&_view);

        // 2. Fractional notched mouse wheel.
        CGEventRef cg2 = CGEventCreateScrollWheelEvent2(NULL, kCGScrollEventUnitLine, 1, 0, 0, 0);
        CGEventSetDoubleValueField(cg2, kCGScrollWheelEventFixedPtDeltaAxis1, -0.25);
        send_scroll_event(v, cg2, NO);
        CFRelease(cg2);
        assert(fabs(_view.scroll_y - (-10.0)) < 1e-6);
        view_input_reset(&_view);

        // 3. Horizontal notched mouse wheel.
        CGEventRef cg3 = CGEventCreateScrollWheelEvent2(NULL, kCGScrollEventUnitLine, 2, 0, 1, 0);
        send_scroll_event(v, cg3, NO);
        CFRelease(cg3);
        assert(fabs(_view.scroll_x - 40.0) < 1e-6);
        assert(fabs(_view.scroll_y) < 1e-6);
        view_input_reset(&_view);

        // 4. Precise trackpad / pixel scroll.
        CGEventRef cg4 = CGEventCreateScrollWheelEvent2(NULL, kCGScrollEventUnitPixel, 1, 12, 0, 0);
        send_scroll_event(v, cg4, YES);
        CFRelease(cg4);
        assert(fabs(_view.scroll_y - 12.0) < 1e-6);
        assert(fabs(_view.scroll_x) < 1e-6);
        view_input_reset(&_view);

        // 5. Three-finger orbit guard ignores scroll events.
        view_on_trackpad_fingers(&_view, 3);
        CGEventRef cg5 = CGEventCreateScrollWheelEvent2(NULL, kCGScrollEventUnitLine, 1, 1, 0, 0);
        send_scroll_event(v, cg5, NO);
        CFRelease(cg5);
        assert(fabs(_view.scroll_y) < 1e-6);
        view_on_trackpad_fingers(&_view, 0);
        view_input_reset(&_view);

        [v release];
        puts("view_osx_scroll_test: passed");
    }
    return 0;
}
