#pragma once
#include "ns_type.h"

// Slot zero owns the frame callback and swap chain. Keep it on a visible
// display whenever possible, even when its original display is hidden.
typedef struct desktop_display {
    uintptr_t id;
    ns_bool visible;
} desktop_display;

static inline u64 desktop_display_id(const desktop_display *screens, i32 count, i32 slot) {
    if (slot < 0 || slot >= count || !screens[slot].visible) return 0;
    return (u64)screens[slot].id;
}

static inline i32 desktop_display_index(const desktop_display *screens, i32 count, uintptr_t id) {
    for (i32 i = 0; i < count; ++i) if (screens[i].id == id) return i;
    return -1;
}

static inline void desktop_display_promote(desktop_display *screens, i32 index) {
    desktop_display old = screens[0];
    screens[0] = screens[index];
    screens[index] = old;
}

static inline void desktop_display_set(desktop_display *screens, i32 count, i32 index, ns_bool visible) {
    screens[index].visible = visible;
    if (screens[0].visible) return;
    for (i32 i = 1; i < count; ++i) {
        if (screens[i].visible) {
            desktop_display_promote(screens, i);
            return;
        }
    }
}

// Reconcile a layout change by display identity. New displays follow the
// running/hidden state. Unplugging the last visible display keeps one running.
static inline void desktop_display_restore(desktop_display *screens, i32 count, uintptr_t primary,
                                           const desktop_display *old, i32 previous) {
    if (!count) return;
    i32 first = desktop_display_index(screens, count, primary);
    if (first > 0) desktop_display_promote(screens, first);
    ns_bool running = !previous || old[0].visible;
    for (i32 i = 0; i < count; ++i) {
        i32 prior = desktop_display_index(old, previous, screens[i].id);
        screens[i].visible = prior < 0 ? running : old[prior].visible;
    }
    desktop_display_set(screens, count, 0, screens[0].visible);
    if (running) screens[0].visible = true;
}
