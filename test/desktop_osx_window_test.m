#include <assert.h>
#include <stdio.h>

#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
#include "../lib/src/desktop.osx.m"
#pragma clang diagnostic pop

int main(void) {
    @autoreleasepool {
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
