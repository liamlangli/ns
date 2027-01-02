# Pie menus

`use ui` and keep one `ui_pie {}` per menu. Initialise each separately because
the animation arrays share storage when copied. Use monotonic seconds and the
same coordinates as the UI renderer for both the pointer and the bounds.

## Per-menu style

Start with `ui_pie_default_style()`, change the fields you need, then pass
the value to `ui_pie_open_styled`. It copies the style for that opening,
including the closing animation. The original `ui_pie_open` uses defaults.

| Field | Default | Effect |
| --- | ---: | --- |
| `radius` | 100 | Outer radius at rest |
| `inner_radius` | 34 | Inner edge of the sectors and cancellation radius |
| `lift` | 24 | Extra outer radius at full hover |
| `gap` | 5 | Full width between parallel sides |
| `inner_corner` | ≈ 5.37 | Corner radius on the inner edge |
| `outer_corner` | 6 | Corner radius at rest, scaling with the outer edge |
| `opacity` | 1 | Multiplier for the sector background alpha |
| `hub_opacity` | 1 | Multiplier for the centre background alpha |

Use UI coordinates for distances. Opening requires
`radius > inner_radius > 0`. The radius and lift shrink to fit the available
bounds. The gap and corner radii can be zero and are limited to keep the
sectors separate during animation. The button used to launch the pie has
its own position, size and colour.

Both opacity values are clamped to 0–1. With an opaque fill and
`opacity = 0.8`, the radial gradient goes from 80% at the outer rim to 20%
at the inner rim. Text, swatches, the marker and the close glyph keep their
own alpha. Changing a fill's opacity leaves hit testing unchanged.

## A colour picker

This example draws swatches with the standard sector background and marker.
The caller can draw anything at `item.x`, `item.y`, including icons, multiple
lines of text, or live values. The menu holds no references to this content.

```ns
use ui

let picker = ui_pie {}
let swatches = [0xff5555eeu, 0xff55cc55u, 0xffee5555u, 0xff55eeeeu]
let selected = 0

fn show_picker(x: f64, y: f64, now: f64) {
    let style = ui_pie_default_style()
    style.radius = 88.0
    style.inner_radius = 28.0
    style.lift = 16.0
    style.gap = 7.0
    style.inner_corner = 3.0
    style.outer_corner = 9.0
    style.opacity = 0.7
    style.hub_opacity = 0.5
    ui_pie_open_styled(ref picker, swatches.len, x, y, true, now, style)
}

fn update_picker(bounds: ui_rect, x: f64, y: f64, released: bool, cancel: bool, now: f64) {
    let choice = ui_pie_update(ref picker, bounds, x, y, released, cancel, now)
    if choice >= 0 { selected = choice }
}

fn draw_picker(r: ref ui_renderer, now: f64) {
    let frame = ui_pie_frame_at(ref picker, now)
    if frame.opacity <= 0.0 { return }
    for i in 0 ..< picker.count {
        let item = ui_pie_item_at(ref picker, frame, i)
        let marker = 0u
        if i == selected { marker = 0xffb8b8b8u }
        ui_pie_draw_item(r, frame, item, 0xff202020u, marker)
        let ink = ui_pie_fade(swatches[i], item.opacity)
        ui_fill_circle(r, item.x, item.y, 8.0 + 2.0 * item.hover, ink, 1.0)
    }
    ui_pie_draw_hub(r, frame, 0xff191919u, 0xffb8b8b8u)
}
```

## Input and rendering

1. Call `ui_pie_open` or `ui_pie_open_styled` once on the trigger press.
   Both return false for counts outside 1–12. Index zero is at the top,
   then clockwise.
2. Call `ui_pie_update` each frame while open, including the release frame.
   In hold mode, pass the trigger release as `confirm`. Direction is measured
   from the original press even beyond the rim or near a window edge.
   With `hold = false`, pass a pointer press as `confirm`. Only the visible
   sectors can be clicked. In either mode, confirming at the centre cancels.
   The return value is the committed index or `-1`. The caller decides which
   events to consume. Pass `cancel` for Escape or a secondary click.
3. Call `ui_pie_frame_at` before drawing, including while the menu closes.
   Keep requesting frames while `ui_pie_animating` is true. `ui_pie_close`
   starts a normal exit. `ui_pie_cancel` clears the interaction immediately.
4. Use `ui_pie_item_at` for each index. `hot` is the current hit, `hover` is
   the animated weight, and `opacity` includes the delayed content reveal.
   The slice angles are in radians. The default drawing helpers are optional.
   Use `frame.disk` and `frame.opacity` to draw a custom centre.

## Optional draggable button

Create its initial position with `ui_pie_knob_at`. Pass a separate
`ui_pie_drag {}` and the button disk by reference to `ui_pie_knob_pointer`.
A true return captures the pointer. Save the updated position when
`drag.moved` is true. Open on `drag.clicked` and consume the triggering press
before updating the menu. Draw the shell with `ui_pie_draw_knob` at
`1.0 - frame.opacity` and add the current label or icon at the button centre.

## Multi-level menus

Use `ui_pie_step` instead of `ui_pie_update` when items expand outward into
concentric submenu rings/fans anchored to their parent slice:

1. `ui_pie_step(ref p, bounds, x, y, confirm, cancel, now)` returns a
   `ui_pie_event { kind, depth, row }`.
   - `UI_PIE_ACT_SELECT`: the caller checks whether `(depth, row)` opens a
     submenu. If so, call
     `ui_pie_open_ring(ref p, depth + 1, row, level, count, now)`. For a leaf
     action, call `ui_pie_close(ref p, now)` and run the action.
   - `UI_PIE_ACT_CANCEL`: returned when dismissing from the centre hub,
     cancelling, or clicking outside all rings. All open rings retract
     together.
   - `UI_PIE_ACT_NONE`: returns the hovered `(depth, row)` (or `-1, -1` over
     gaps) so callers can expand/collapse child rings on hover while preserving
     open outer rings across radial gaps.
2. Use `ui_pie_close_rings_from(ref p, from_depth, now)` to collapse outer
   rings (for example when hovering a leaf or pressing Backspace). Up to
   `UI_PIE_MAX_DEPTH` (4) concentric layers are supported.
3. Draw each visible layer `0..UI_PIE_MAX_DEPTH` using
   `ui_pie_ring_visible`, `ui_pie_ring_frame_at`, `ui_pie_ring_count`, and
   `ui_pie_ring_item_at`. Mark submenu slices with `ui_pie_draw_submenu_mark`.

[Menu geometry and input tests](../test/ui_pie_test.ns) run with
`bin/nsc run test/ui_pie_test.ns`. See [Lens](../nscode/ns_lens/src/mode_pie.ns)
for concentric outward submenus, keyboard gestures and two-line labels, and the
[Wasm UI test](../test/wasm/ui.ns) for caller-drawn swatches.
