# Nanoscript Default UI Style

Default GUI style guide for Nanoscript applications, modeled on `nscode/ns_lens`.

## Design Principles

- **Pure neutral monochrome dark**: avoid blue/purple tints, saturated primary fills, and decorative badges.
- **Translucent floating chrome**: float bars, popups, dialogs, and drawers over content instead of stacking opaque blocks.
- **Crisp geometry**: use `1.0 px` hairlines (`feather = 0.0`) and small radii (`3.0 pt` / `4.0 pt`).
- **Dense monospace typography**: build visual hierarchy with brightness, whitespace, and `1 px` hairlines rather than oversized headings or heavy card grids.

## Color Palette

| Token | Hex | Role |
| --- | --- | --- |
| `surface` | `#080808` | Deepest canvas / recessed background |
| `bg` | `#121212` | Primary background and window clear (`ui_color_rgba { 0.071, 0.071, 0.071, 1.0 }`) |
| `panel` | `#191919` | Panels, bars, and standard controls |
| `panel_hi` | `#202020` | Hover fill, elevated surface, subtle `1 px` divider |
| `sel` | `#444444` | Text selection, strong `1 px` hairline, disabled border/text |
| `muted` | `#909090` | Secondary/muted text, placeholders, default `1 px` border, scrollbar thumb, meter fill |
| `text` | `#dddddd` | Primary body text |
| `accent` | `#eeeeee` | Focus/active/hover border, bright label, text caret |

### Semantic Colors

Reserve chromatic colors strictly for semantic states (never for focus rings, primary buttons, or decorative badges):

| Color | Hex | Role |
| --- | --- | --- |
| `danger` | `#ff7777` | Errors, destructive states |
| `success` / `added` | `#61d394` / `#183e2b` | Success indicators and added diff lines |
| `deleted` | `#4b1e1e` | Deleted diff lines |

## Translucency & Floating Chrome

- **Top / status bars** floating over content: `#191919` with `0xb8` (~72%) alpha.
- **Floating panels, popups, dialogs, and drawers** (e.g. console/terminal): `#121212` or `#191919` with `0xcc` (`204`, 80%) alpha.
- **Row hover highlights** inside translucent panels: `#202020` with `0x66` (40%) alpha.
- Separate titles and headers inside translucent panels with a `1 px` hairline (`#202020` or `#444444`) instead of stacking opaque header fills.

## Geometry & Proportions

- **Corner radii**:
  - `3.0 pt` for buttons, inputs, popups, rows, and meters.
  - `4.0 pt` for larger floating panels and dialogs.
- **Outlines**: `1.0 px` with `feather = 0.0` (`ui_stroke_round_rect`).
- **Compact heights & dimensions**:
  - Top bar: `32 pt`
  - Status bar: `28 pt`
  - Bar controls: `20–24 pt`
  - List rows & standard buttons: `26 pt`
  - Status meters: `10 pt` height, `#121212` track, `1 px` `#909090` outline, `2.0 pt` inset `#909090` inner bar (`radius - 1.0`)
  - Vertical scrollbar thumbs: `2.0 px` width (minimum height `20 pt`)

## Typography

- For general GUI and web-style applications (such as `ns_scope`), default to `UI_FONT_MAIN` at `13–14 px`, loading the OS/Safari default proportional font at runtime via `use font` and `font_resolve_system_cached(cache_dir)` + `ui_load_font(r, path, path)` (falling back to bundled `latin_mono.nsfont` if unavailable).
- Reserve `UI_FONT_MONO` at `12.0 px` (`11–13 px`) for code tools (`ns_lens`), console/terminal drawers, diagnostics, and compact telemetry readouts.
- Call `ui_load_builtin_chinese_font(r)` for CJK fallback.
- Establish hierarchy through brightness (`#eeeeee` > `#dddddd` > `#909090`), whitespace, and `1 px` hairlines.
- Center single-line labels vertically with `ui_text_v_center_y` and clip bounded text with `ui_push_clip` / `ui_pop_clip`.

## Component Conventions

- **Buttons**: `#191919` fill, `1 px` `#909090` border, `#dddddd` label. Hover/active/strong states switch border and label to `#eeeeee`; disabled states use `#444444`. Avoid saturated primary fills.
- **Single-line inputs**: `#121212` fill, `3.0 pt` radius, `10 pt` horizontal padding, `1 px` `#909090` unfocused / `#eeeeee` focused border, `#444444` selection, `1.5 px` `#eeeeee` caret blinking at `2 Hz` (`60%` duty cycle).
- **Lists & empty states**: flat `26 pt` rows under `1 px` `#202020` section headers instead of heavy card grids.

## Reference Implementations

- [render.ns](../nscode/ns_lens/src/render.ns)
- [lens.ns](../nscode/ns_lens/src/lens.ns)
- [menu.ns](../nscode/ns_lens/src/menu.ns)
- [repos.ns](../nscode/ns_lens/src/repos.ns)
- [terminal.ns](../nscode/ns_lens/src/terminal.ns)
- [style.ns](../nscode/ns_scope/src/style.ns)
