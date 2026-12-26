# Nanoscript Dark UI Style

Use `ns_style_dark` for a Tweakpane-style editor with a live preview. The style defines layout, control shapes, visible states and input behavior as well as colors. [NS Gen](../nscode/ns_gen/README.md) implements it in Nanoscript on desktop and WASM.

## Layout and hierarchy

- Give the inspector **one borderless surface**. Use a slightly lighter full-width band for each folder title. Keep the settings and playback on the darker panel background. Leave out strokes, row outlines, nested cards, decorative separators and hard shadow rims.
- Use whitespace, indentation, disclosure chevrons and text brightness to distinguish levels. Use the same title color band for open and closed folders. Brighten the whole band on hover. Show the reset icon while hovering an open header, or keep it visible on touch layouts.
- Start with a 328 pt inspector at the upper right, a 20 pt outer margin, 15 pt inset and 6 pt outer radius. Align a 30 pt folder header and its property labels on the same text baseline grid. Indent label text 21 pt from the disclosure column. Give labels 84 pt, then share the remaining width between controls and readouts.
- Use 27 pt rows with 22 pt controls at ordinary desktop size. Reserve the full row height for pointer input. Use 3 pt corners on recessed selectors. Leave 4.5 pt above and below each group of property rows.
- Place the view tools on one uninterrupted strip. Use gaps to group related actions and a short mark beneath an active tool. Give the primary file action the strongest emphasis.
- Keep the subject centered in the available viewport. Use a quiet charcoal backdrop with a broad, soft pool of light behind the subject.

## Control behavior

| Control | At rest | During interaction |
| --- | --- | --- |
| Folder | Full-width title band with a small chevron | Toggle each folder independently. Reveal newly opened controls with the smallest necessary scroll. Keep playback in place while the folder list scrolls. |
| Selector | Show the current value and chevron in a single recessed field | Open an anchored list above or below the field. Mark the selected item with a check. Support arrow keys, Enter, Escape and outside dismissal. |
| Slider | A 2 pt rail and a rectangular 6 × 14 pt thumb | A press on the rail sets an absolute value. Brighten the thumb while hovering or dragging. |
| Number | Plain right-aligned monospace value with its unit | Reveal the field background on hover or drag. A horizontal drag adjusts the value relative to the initial press. |
| Color | One swatch and its hexadecimal value | Expand a palette and RGB sliders at the point of use. Show a check on the selected swatch. |
| Playback | Clip, elapsed time, speed and transport controls share the inspector footer | Scrubbing pauses playback. Offer speeds in a selector. Disable transport for static poses. |

Keep a menu above the inspector clip. Consume the press that selects or dismisses an item so it cannot also move a slider or orbit the camera. Keep a drag captured until release and record one undo step per edit. Playback time stays outside edit history.

On narrow screens, place the inspector under the preview. Place the active title band below the tabs, show one group at a time and keep playback accessible. In short landscape windows, put the compact inspector beside the viewport. A color editor may temporarily use the available rows in a compact group.

## Type and palette

Use `UI_FONT_MAIN` at 12–13 pt for controls and `UI_FONT_MONO` at 11 pt for measurements, time and counts. Load CJK fallback with `ui_load_builtin_chinese_font`. Center text with `ui_text_v_center_y`. Draw actions from the [shared icon atlas](ui_icons.md) at 12–16 pt.

Keep the interface and viewport backdrop neutral with equal red, green and blue channels. Preserve the original colors of brand artwork, material samples and previewed objects.

The table uses RGB hex. The renderer takes packed `0xAABBGGRR` colors.

| Token | RGB | Use |
| --- | --- | --- |
| `field` | `#222222` | Selectors, menus and active readouts |
| `panel` | `#2d2d2d` | Settings and playback |
| `folder_bg` | `#383838` | Folder titles and compact section heading |
| `hover` | `#444444` | Hovered folder title, tool or menu item |
| `track` | `#5d5d5d` | Slider and timeline rails |
| `dim` | `#a9a9a9` | Measurements and status text |
| `muted` | `#b7b7b7` | Property names and secondary icons |
| `selected` | `#cfcfcf` | Thumb, value text and primary action |
| `ink` | `#272727` | Text on the primary action |
| `bright` | `#ededed` | Expanded titles, active labels and values |

## Reference code

- [Surface, typography and control geometry](../nscode/ns_gen/src/style_dark.ns)
- [Folders and scrolling](../nscode/ns_gen/src/panels.ns)
- [Slider and color interactions](../nscode/ns_gen/src/widgets.ns)
- [Choice menus](../nscode/ns_gen/src/dropdown.ns)
- [Responsive viewport](../nscode/ns_gen/src/layout.ns)
- [Playback footer](../nscode/ns_gen/src/playback.ns)

The separate [ns_style_high_contrast](ns_style_high_contrast.md) guide covers the outlined monochrome controls used by NS Lens.
