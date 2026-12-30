# Profiling Lens

Run the installed native app in the repository you want to measure.

```sh
ns lens --profile
```

To select a different project in PowerShell, pass its folder. Use the second
form from an extracted Windows test package.

```powershell
ns lens --profile "D:\work\large project"
.\ns.exe lens --profile "D:\work\large project"
```

`ns lens <folder> --profile` and `--benchmark` also work. The compiler's
`ns profile` command is unchanged.

Keep the window visible and at its original size. Lens opens the project,
runs five scenes automatically and closes. No mouse or keyboard input is
needed. The run uses the saved window size, starts in Code mode and leaves
the saved view, panels, recent projects and editor alone. After publishing
the size-based map, the scanner hashes and measures sources up to 1 MiB
in the background. Lens can inspect local Git
status and skips automatic remote fetches during the run.

## Finding the report

Send **`.bin/ns_lens/ns_lens_profile.json` inside the measured project**.
For the PowerShell example above, the report is at
`D:\work\large project\bin\ns_lens\ns_lens_profile.json`.
This folder is excluded from file watching, so checkpoints do not trigger
rescans. If the folder cannot be written, Lens tries its per-user application
data directory and prints the destination. The report contains timings and
counts. It omits project paths, filenames, source text and Git identifiers.

Each run replaces the previous report. To compare a first open with a warm
cache, save a copy before running it again. A finished report has
`status` equal to `complete` and five entries in `cases`. Lens writes a
checkpoint after opening the map and after each case. A partial report is
also useful if the app stalls or the window is closed early.

| Status | Meaning |
| --- | --- |
| `running` | A checkpoint from an unfinished run |
| `interrupted` | The window was closed early |
| `output_resized` | The framebuffer size changed |
| `clock_interrupted` | The frame clock stopped advancing |
| `gpu_unavailable` | The graphics backend could not create a device |
| `scan_failed` or `scan_timeout` | The scan failed or opening exceeded 90 seconds |
| `empty_map` | No code leaves were available to draw |

## Reading the measurements

The opening section includes the time to the first map, the worst UI frame
and the initial scan. `opening_slowest_frame` identifies the longest opening
interval and `opening_slowest_cpu_ms` gives the time spent in its UI callback.
The scan separates watcher setup, enumeration, entry processing and UI
publication. On open, entry processing uses file metadata. On refresh,
it includes source measurement. Worker time overlaps rendering.
When the window uses the Chinese fallback font, `fallback_font` separates
background atlas decoding from the upload on the UI thread. It stays null
until the font is ready.
`at_snapshot_limit` means the snapshot reached 16,384 entries, including
directories. The count alone cannot tell how many additional files exist.

| Scene | Workload |
| --- | --- |
| `overview` | Fit the full Code map in the window |
| `pan_zoom` | Move across the map and change its scale |
| `minimap` | Hold a closer view while detailed bars become available |
| `refresh` | Request a fresh filesystem snapshot in that same view |
| `detail` | Focus a source near the center at a readable size |

Lens records up to 120 frame intervals per scene with a six-second time
budget. It keeps the peaks from up to 12 warmup frames in `warmup_max`.
A slow first frame of 750 ms or more is included in the main samples.
Refresh captures the first frame immediately. The scan can outlive its
scene on a slow filesystem. `refresh_scan` stays null until it finishes.
The separate `refresh_frame` captures the frame that displays the new layout
even if all 120 intervals were collected before the scan finished.

- `fps` uses measured frame intervals. `frame_ms` includes presentation
  and time outside the UI callback. Each distribution has p50, p95, p99
  and maximum values. `slowest_frame` puts measurements from the same
  frame together. Check `over_100ms` for visible stalls.
- `cpu_ms` measures wall time spent in the UI callback, including any
  blocking calls. `workspace_tick_ms` covers scan dispatch and publication.
  `cpu_render_ms` includes the map, UI and update work. Within that total,
  `stream_ms` covers consuming worker results and preparing minimaps, and
  `map_ms` covers the map draw pass. `ui_flush_ms` measures UI submission.
- Windows uses the same profiled DX12 device as Vision. It enables GPU
  timestamps and disables DX12 VSync for this run. Compare `gpu_ms`,
  `present_ms`, `fence_wait_ms`, draw calls and upload bytes. GPU timestamps
  arrive several frames late. Unavailable metrics are null. Metal retains
  its normal presentation cadence.
- The test continuously requests frames. `idle_redraw_ms` shows the delay
  Lens would request with no recent input. A value of 1000 explains the
  normal `1 FPS (idle)` display. A delay of zero requests the next frame
  immediately. `inactive_frames` includes warmup and indicates time spent
  without foreground focus during the test.
- `visible_files`, `simplified_files`, `pending_minimaps`, `glyph_files`,
  `io_workers` and `detail_reduction` help connect a spike to the amount of
  work on screen. Visible files include leaves skipped for size or missing
  source. These count toward `simplified_files` and stay out of the pending
  count. Higher `detail_reduction` values raise the size threshold for detail.
- `outlined_files` and `named_files` count the file borders and names drawn
  each frame. Names include shortened labels. `drawn_minimaps` counts
  nonempty source images and vector batches drawn in the view. A cached
  image can be off screen or too small to draw.
- `end_drawn_minimaps` and `end_pending_minimaps` describe the last sampled
  frame. On large projects the overview can finish while sources are still
  loading. `resident_minimaps` includes `resident_tiles`. `tile_pages` counts
  allocated 4 MiB image pages. `minimap_vertices` covers the vector cache.
  These cache counts and `rss_mib` are taken at the end of the scene.

For an interactive run, set `NS_LENS_PERF=1` and launch Lens normally.
It prints rolling CPU, render, flush and frame interval statistics every
60 rendered frames when the process has a console.
