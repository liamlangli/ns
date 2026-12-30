#include <assert.h>
#include <stdio.h>

#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
#include "../lib/src/desktop.osx.m"
#pragma clang diagnostic pop

static void test_display_visibility(void) {
    desktop_display screens[] = {{11, false}, {22, false}, {33, false}};
    desktop_display_restore(screens, 3, 22, NULL, 0);
    assert(screens[0].id == 22 && screens[0].visible && screens[1].visible && screens[2].visible);
    // Hiding an auxiliary display leaves the frame driver in place.
    desktop_display_set(screens, 3, 1, false);
    assert(desktop_display_id(screens, 3, 1) == 0 && desktop_display_id(screens, 3, 3) == 0);
    assert(screens[0].id == 22 && screens[0].visible && !screens[1].visible && screens[2].visible);
    // Hiding the driver transfers presentation to the remaining display.
    desktop_display_set(screens, 3, 0, false);
    assert(desktop_display_id(screens, 3, 0) == 33 && desktop_display_id(screens, 3, 2) == 0);
    assert(screens[0].id == 33 && screens[0].visible && !screens[1].visible && !screens[2].visible);
    desktop_display next[] = {{11, false}, {33, false}, {44, false}};
    desktop_display_restore(next, 3, 11, screens, 3);
    assert(next[0].id == 33 && next[0].visible && !next[1].visible && next[2].visible);
    desktop_display_set(screens, 3, 0, false);
    assert(!screens[0].visible && !screens[1].visible && !screens[2].visible);
    desktop_display_restore(next, 3, 11, screens, 3);
    assert(!next[0].visible && !next[1].visible && !next[2].visible);
    desktop_display_set(screens, 3, desktop_display_index(screens, 3, 11), true);
    assert(screens[0].id == 11 && screens[0].visible && !screens[1].visible && !screens[2].visible);
    desktop_display_set(screens, 3, 2, true);
    assert(screens[0].id == 11 && screens[0].visible && !screens[1].visible && screens[2].visible);
}

int main(void) {
    @autoreleasepool {
        test_display_visibility();
        // Foreground regular window (with and without title) stays visible on the dome.
        assert(desktop_classify_window(YES, YES, YES, NO, NSApplicationActivationPolicyRegular, YES) == 1);
        assert(desktop_classify_window(YES, YES, YES, NO, NSApplicationActivationPolicyRegular, NO) == 1);

        // Foreground accessory window stays visible on the dome.
        assert(desktop_classify_window(YES, YES, YES, NO, NSApplicationActivationPolicyAccessory, YES) == 1);

        // Minimized / off-screen regular window with title moves to background list.
        assert(desktop_classify_window(NO, YES, YES, NO, NSApplicationActivationPolicyRegular, YES) == 2);
        // Off-screen regular window without title is skipped.
        assert(desktop_classify_window(NO, YES, YES, NO, NSApplicationActivationPolicyRegular, NO) == 0);

        // Hidden regular app moves to background list rather than dome.
        assert(desktop_classify_window(YES, YES, YES, YES, NSApplicationActivationPolicyRegular, YES) == 2);

        // Invisible / unshareable regular window (absent from CG on-screen list) moves to background.
        assert(desktop_classify_window(YES, NO, YES, NO, NSApplicationActivationPolicyRegular, YES) == 2);

        // Parked off-screen regular window (outside all displays) moves to background.
        assert(desktop_classify_window(YES, YES, NO, NO, NSApplicationActivationPolicyRegular, YES) == 2);

        // Hidden / off-screen accessory helper is skipped completely.
        assert(desktop_classify_window(NO, YES, YES, NO, NSApplicationActivationPolicyAccessory, YES) == 0);

        // Prohibited activation policy is skipped completely.
        assert(desktop_classify_window(YES, YES, YES, NO, NSApplicationActivationPolicyProhibited, YES) == 0);

        // Display intersection helper.
        assert(desktop_rect_intersects_any(CGRectMake(0, 0, 800, 600), NULL, 0));
        CGRect displays[2] = {
            CGRectMake(0, 0, 1920, 1080),
            CGRectMake(1920, 0, 1920, 1080)
        };
        assert(desktop_rect_intersects_any(CGRectMake(100, 100, 800, 600), displays, 2));
        assert(desktop_rect_intersects_any(CGRectMake(1800, 100, 400, 300), displays, 2));
        assert(!desktop_rect_intersects_any(CGRectMake(-10000, -10000, 800, 600), displays, 2));

        puts("desktop_osx_window_test: window classification and display intersection passed");
    }
    return 0;
}
