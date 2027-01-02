# NS Frame

NS Frame is a Nanoscript Metal frame inspector for macOS, iPhone and iPad.
The Mac viewer uses the NS view and GPU libraries, Xcode's `gpucapture` and
Apple's
[gpudebug](https://developer.apple.com/documentation/xcode/debugging-with-interactive-command-line-tools)
to replay it. The viewer, event index, capture launcher and tests live here.

## Start

Use a Mac with a working Metal display and a selected Xcode installation
that includes `gpudebug`. Tested with Xcode 27.3 and gpudebug 1.0.
From the repository root with a built SDK, try the following commands.

```sh
xcrun gpudebug --version
bin/ns frame --demo
```

The [demo](../../sample/ns/frame_capture.ns) opens a small target window,
requests one capture and exits. Select the first draw to see the left half
of a textured cube. Press Right for the second draw, which transforms the
cube differently and overlaps the first near the center. Click a pixel to
inspect its history or press M to view the geometry. Select the final
`Dispatch   cs_tile_scores` event to debug a compute thread. The demo
trace, target log and preview cache are temporary.

## Live GPU timings on macOS

Click **Live** and choose an NS source file, a project's `ns.mod`, or a
native Mac app that uses the NS GPU library. To launch from the checkout,
pass the target directly.

```sh
nsc run nscode/ns_frame --live sample/ns/frame_capture.ns
nsc run nscode/ns_frame --live /path/to/target.app
```

Live starts a new target with a private loopback connection. It needs a
current Metal backend and a GPU with stage-boundary timestamps. From the
SDK checkout, native targets use the local library directory through
`DYLD_LIBRARY_PATH` when available. Relink statically linked apps with
the updated GPU library. A hardened app can ignore the library override.

The backend samples up to ten frames per second. It keeps one sample in
flight and skips sampling when the previous result is still pending.
After all sampled command buffers complete, a worker resolves the counters
and sends labels and times. Live leaves submission boundaries intact,
does not request a Metal capture and does not invoke gpudebug. Sampling
and updating the profiler window still have a cost.

* **Latest**, **Mean** and **Peak** show measured pass durations. The
  statistics follow a pass by stage, label and occurrence order across
  consecutive samples. A missing pass starts fresh when it returns.
  **Reset stats** clears the accumulated measurements.
* Click a row or a timeline bar to inspect a pass. Render passes show
  vertex and fragment times. **Clock**, **GPU time**, **Equal** and
  **1 ms/div** work as described under GPU timestamps below.
* A dash means there is no valid timestamp. In particular, MetalFX
  controls its internal encoders. Live keeps the group visible in the
  table and **Equal** view and excludes it from measured sums.
* **Pause** freezes the display and statistics while the target continues.
  **Close** disconnects the profiler and leaves the target running.

## Capture a macOS program

Run `bin/ns frame` and click **Capture NS**. Select a standalone `.ns`
file or a project's `ns.mod`. You can also pass a path directly.

```sh
bin/ns frame --capture sample/ns/gradient.ns
bin/ns frame --capture /path/to/your/project
bin/ns frame /path/to/metal-frame.gputrace
```

1. In the **target window**, press **F12** (Fn+F12 on some keyboards).
   A program can also call `view_capture_require(v)` before the desired frame.
2. Keep the target running while the trace finishes writing. NS Frame watches
   the target's capture messages and waits for the package to settle before
   asking gpudebug to open it. An early exit can leave an unreadable package.
3. Inspect the draw list in NS Frame. Press F12 again in the target for
   another frame. Closing the viewer does not terminate your target.

The launcher sets `MTL_CAPTURE_ENABLED=1` and `NS_FRAME_CAPTURE_DIR` in the
child process. From the SDK checkout root the launcher prefers a locally
built `bin/nsc` and `bin/gpu.dylib`. Source captures and live launches
use the SDK's `nsc` when available. Set `NS_BIN` to override the launcher.
With the current Metal library, normal captures go to
`~/Library/Application Support/NS Frame/Captures/`. Use the folder button by
the trace name to open the actual location. Standalone captures retain the
target's working directory by default. Rebuild the GPU library if a target
using an older SDK writes inside its app bundle. Captures can contain the
app's textures, buffers and shader code. Keep them local unless intended
for sharing.

### Capture storage

After gpudebug opens a new capture in the viewer's Captures directory,
NS Frame compresses large Metal buffers and textures in the background.
It uses transparent filesystem compression on supported Mac volumes,
stages one resource at a time, compares its bytes and only replaces the
file when the copy takes fewer disk blocks. The package remains directly
readable in Xcode. The logical file size stays the same. Use the size on
disk in Finder or `du -sh` to check the savings. Copying the package to
a different filesystem may expand it.

Opening an existing trace leaves it unchanged. To compact one in place,
close any writer and run the following from the repository root.

```sh
bin/nsc run nscode/ns_frame --compact /path/to/metal-frame.gputrace
```

## Capture and replay on an iPhone or iPad

Physical-device support is experimental. The iOS target has been built
unsigned. Capture and pixel checks have run in Simulator. The remote
connection and replay still need verification on physical hardware.

1. Keep Xcode open with the paired, unlocked device available. Run your
   development build from Xcode with Metal GPU Frame Capture enabled.
   The NS Xcode generator sets `MetalCaptureEnabled`. Set
   `MTL_CAPTURE_ENABLED=1` in the launch environment if necessary.
2. Run `bin/ns frame --ios` or click **iOS** in the Mac viewer. Click
   **Refresh**, choose the device and process with the arrows, then click
   **Capture frame**. For an on-demand renderer, keep interacting with the
   app so it presents at least two frames.
3. The Mac saves a trace and an adjacent `.nsdevice` record in
   `~/Library/Application Support/NS Frame/Captures/`. Keep these together.
   NS Frame looks up the original device in the replay tool's device list
   and passes its current ID to `gpudebug --device`. Step through the draws
   on the Mac to request previews and pipeline state from this session.

The two tools can number devices differently. NS Frame matches the model
and OS version plus the device identifier when reported. Otherwise, it
requires a unique match by name, model and OS version. This cannot distinguish
two identical devices swapped between connections. Use distinct device names.
An absent or ambiguous match stops replay. Reconnect the device and retry.
If discovery fails, compare the output of `xcrun gpucapture --list-devices`,
`xcrun gpucapture list` and `xcrun gpudebug --list-devices`.

You can also tap with four fingers in an NS app or call
`view_capture_require(v)` and request a frame. With file capture support,
the app writes `Documents/NSFrame/ios-metal-frame-*.gputrace` in its container.
Copy the package out with Xcode's **Download Container**, then select the
original device in **iOS** and click **Open device trace**. If Metal cannot
write a file, the runtime tries the Developer Tools destination.
Use **Open device trace** for all manually imported iOS captures. Regular
**Open trace** recognizes a device record or the `ios-metal-frame-` prefix
and otherwise assumes a local trace.

## Test with Simulator

On an Apple silicon Mac, run the following from the checkout root. The first
command generates `.bin/frame_device/.bin/ns-frame-device.xcodeproj` from the
two-draw demo. For the second command, supply a booted simulator's UUID.

```sh
bin/nsc run --cpu scripts/frame_ios_demo.ns
bin/nsc run --cpu scripts/frame_ios_demo.ns --simulator <simulator-uuid>
```

The simulator command regenerates the project, builds without signing,
installs the sample in Simulator, captures one frame, stops the sample and
checks both draws and the dispatch. Open the printed `.bin/frame_build/simulator-metal-frame-*.gputrace`
path with `bin/ns frame`. The toolbar shows **Simulator / Mac** because the
host GPU handles replay. These results cannot establish physical-device
rendering fidelity or performance.

## Inspect a frame

| Control | Action |
| --- | --- |
| Open trace or O | Open a local `.gputrace` package |
| Pass chevron | Expand or collapse its events |
| Pass name | Toggle the pass and select its last draw or dispatch |
| Timeline or T | Show or hide the pass timeline |
| Click or drag across timeline columns | Replay the last event of each selected pass |
| Timeline arrows | Step between passes with replayable events |
| Scroll vertically / horizontally over timeline | Zoom at the pointer / pan across passes |
| Event list, arrow keys, or scrubber | Select a draw or dispatch |
| Home / End | Jump to the first or last event |
| Dispatch → Debug thread, D or Enter | Inspect a compute thread at the selected group and local coordinates |
| M or Output & pipeline → Mesh | Inspect vertex inputs, indices and recorded VS positions |
| Click the draw output | Inspect the pixel across draws on this target |
| P or Pixel History | Toggle the pixel inspector |
| D in Pixel History or Mesh Viewer | Debug the selected pixel or vertex |
| Scroll over the event list | Browse render passes |
| Scroll over the image, then drag | Zoom and pan |
| Fit or F | Reset the image view |
| Click a binding, then press Left or Right | Follow the same stage and slot across draws |
| Info icon | Toggle texture or buffer properties |
| Save icon | Export the selected PNG, binary buffer or shader source |
| Esc or the viewer's close icon | Return to the draw output |

The event tree opens with passes collapsed. Command buffers and nested
Metal debug groups preserve submission order, including groups within
encoders. Use the chevrons to inspect individual draws and dispatches.

### GPU timestamps and timeline

On Metal devices with stage-boundary timestamp sampling, the NS GPU
library records timings during file capture. Keep `name.gputrace.nstiming`
beside `name.gputrace` when moving a trace. The version 1 JSON file maps
gpudebug paths to nanosecond offsets from a common origin. Render passes
store vertex and fragment start/end pairs. Compute and blit passes store
one pair. The runtime resolves samples after submission and calibrates
the GPU clock against CPU timestamps at both ends of the capture.

* **GPU time** packs passes in submission order with widths proportional
  to their measured durations. Each render pass counts the union of its
  two stage intervals. The sum counts concurrent passes separately.
* **Clock** plots the actual intervals on vertex, fragment, compute and
  blit/FX tracks. The span includes gaps between command buffers. Capture
  can delay submission, and NS GPU submits each opaque MetalFX group in
  its own command buffer during sampling to measure the group's GPU interval.
  Neither the span nor the sum predicts uncaptured frame rate.
* **1 ms/div** fixes the scale at 120 pixels per millisecond in either
  timed view. **Fit** restores the full range. Hover a bar for its event
  range and stage times.
* **Equal** shows all passes in order at equal width, including outlined
  markers for blits and opaque groups. Use it to inspect passes with
  missing samples. The viewer selects it automatically for older traces,
  external captures without timing data and unsupported devices.

The timeline hides in small windows to keep the inspector usable.

Draws and dispatches are numbered separately
from one, while the scrubber counts all events. The inspector shows
the original command buffer, encoder and draw IDs, shader entry points,
geometry, attachment format, API call and basic pipeline details. Replay
commands run in background processes against one session per trace.
NS Frame caches up to 12 exported images and keeps only the displayed image
on the GPU. Reopen the file if the session expires.

## Shader Debugger

Start with `bin/nsc run nscode/ns_frame --demo` from the checkout. The demo
and Simulator script enable shader tracing automatically. For another Mac
target, enable **Trace shaders** before **Capture NS**, then capture a new
frame. Old traces still open, but cannot supply missing intermediate values.

1. Choose a draw. Click the output pixel, select the draw in Pixel History
   and click **Debug pixel**. For vertex debugging, press **M**, select a
   row and instance in Mesh Viewer and click **Debug vertex**. **D** works
   in either panel.
2. **Right** moves forward and **Left** moves back through executed lines.
   **Home** and **End** jump to the first and last steps. **Last values**
   shows the latest recorded write per name through the highlighted line,
   including its type and source line. This includes names from exited scopes.
3. Click an executed source line to toggle a breakpoint. **Space** continues
   to its next visit, the next breakpoint or the end. Scroll each pane
   independently. Use horizontal scrolling for long source lines.
4. Use **H** or **Hit** to cycle through recorded fragment invocations at
   this pixel. GPU reservation order can differ from primitive order. The
   shader return value precedes blending and a hit may fail depth or stencil.
   Check Pixel History for changes to the output. **Esc** returns to your
   selection.

NS records values on the GPU during execution. Stepping navigates the
recorded path without pausing a running GPU. The viewer fetches the selected
event's log through its current replay session and reads the embedded NS
entry function as it was compiled, even if the file has since changed.
For an iOS device capture, use the original device replay session.
Simulator captures use the Mac GPU.

For separate builds set `NS_FRAME_DEBUG=1` during NS shader generation and
rebuild with the matching Metal runtime. This also enables mesh recording.
The trace includes source text and variable values. Use normal builds for
performance measurements and avoid shipping debug bundles.

### Compute Shader Debugger

Choose a **Dispatch** in the left event list. Pipeline State shows the
kernel, group count, group size and bindings. Each **Thread Group** coordinate
selects a group in the dispatch. Each **Thread ID** coordinate selects a
thread inside that group. Both use zero-based X, Y and Z. The global ID is
the group coordinate times the group size plus the local coordinate on
each axis.

- Click the XY grids or select a coordinate and type a number. Z selects
  the displayed plane. **Tab** cycles through the six fields. Use arrows
  to adjust the focused coordinate and **Esc** to leave the field.
- Press **D** or **Enter**, or click **Debug thread**. Step with Left and
  Right, click executed lines to set breakpoints and press Space to continue.
  **Esc** returns to the same selection. Other recorded threads in this
  dispatch can be read from the same log.
- In the demo choose group `(1, 1, 1)` and thread `(3, 4, 0)`. The global
  ID is `(11, 12, 1)`. Watch `score` change from 942 to 1042. The final
  `buffer.store` matches element 907 of **Tile scores**. Try group
  `(2, 1, 1)` with the same thread to see the other branch.
- The entry line shows the GPU's group, local and global IDs. Values
  include scalar and vector locals, branch results, range-loop counters
  and direct buffer or shared-memory stores. A standalone call such as a
  barrier is marked as an executed event. This is a single thread's path.
  It does not reconstruct the order of competing accesses across threads.

Compute tracing uses Metal compute buffer slot 2 and a separate budget of
16 MiB per dispatch and 64 MiB per frame. The log retains whole groups in a
rectangular region. If the selected group is missing, leave it selected,
enable **Trace shaders**, confirm **Trace CS N** and relaunch the same target
with **Capture NS**. Keep the dispatch order and dimensions stable. This
records just that group for compute debugging. On a separate launch set
`NS_FRAME_DEBUG_DISPATCH` to the one-based dispatch number together with
`NS_FRAME_DEBUG_GROUP_X`, `NS_FRAME_DEBUG_GROUP_Y` and `NS_FRAME_DEBUG_GROUP_Z`.
Indirect dispatches record only one group (default zero). The viewer reads
the grid from the captured indirect argument buffer at the command's byte
offset and the group size from the replay session.

### Recording limits and focused captures

- Graphics tracing covers direct Metal draws with NS vertex and fragment entry
  functions. Vertex tracing requires a position output and a free NS
  vertex buffer slot 1. Scene uniforms use that slot. Fragment tracing uses
  slot 2. Helpers step over as a single expression. Supported values include
  scalars, float vectors and direct structure fields, along with branch
  results and range-loop counters. Array contents, matrices, helper locals
  and arbitrary expressions are outside this view.
- The runtime budgets 192 MiB per frame for shader logs, with up to 8 MiB
  for vertices and 96 MiB for fragments per draw. Large draws may omit
  vertices, crop the recorded rectangle or exhaust the budget before later
  draws. Each invocation has up to 256 32-bit words. A truncated log is
  marked in the status bar. Early rejection may leave no invocation.
- To focus on a later draw, leave Mesh Viewer or Pixel History open with
  the desired selection. Close the previous target, enable tracing and
  check **Trace Draw N** before launching the same program with **Capture NS**.
  Reproduce the frame with the same draw order. Pixel focus records up to
  8 hits within a 64 × 64 region around the pixel, clipped to the scissor.
  Without focus, the limit is 2 hits per pixel. Exit both panels to return
  to general tracing.
- For a separate launch, set `NS_FRAME_DEBUG_DRAW` to the one-based draw
  number at runtime. Optionally set `NS_FRAME_DEBUG_X` and `NS_FRAME_DEBUG_Y`
  to zero-based attachment coordinates.

## Pixel History

Run `bin/nsc run nscode/ns_frame --demo` from the checkout to use the local
build even when a different NS Frame is installed. Select Draw 2, then click
the draw output halfway down the image. Try these distances from its left edge.

| Horizontal position | What to look for on Draw 2 |
| --- | --- |
| 25% | The scissor rectangle excludes the pixel. |
| 40% | Both cubes cover the pixel and the second changes its RGB and Z. |
| 49% | The second cube fails the depth test and leaves the first visible. |

The crosshair follows the selected texel as you zoom and pan. **All** lists
draws in submission order across the frame whose primary color attachment
matches the selected Metal texture. **Changed** keeps rows with a known
change in RGB, estimated depth or stencil. Click a row to replay that draw.
Click a new pixel to restart the scan, or press Esc to close it. The scan
uses the current replay session, including a remote device session.

**Before** and **After** show the exported 8-bit RGB, without alpha. At a
pass boundary the initial value comes from the recorded clear for linear
RGBA8 or BGRA8, or from a preceding draw on load when available. A missing
value appears as `--`. The debugger can convert HDR and other formats.

**Z and test results are estimates.** The debugger exports depth as a grayscale
preview, which cannot supply the original floating-point value. For new NS
captures, the viewer reconstructs coverage at the pixel center from recorded
GPU clip positions and indices. It applies the viewport, scissor, winding,
culling, stencil and depth state in primitive order. It shows the first failed
comparison even if other fragments of that draw passed. Subpixel rounding,
depth precision and clipping can differ from the GPU. A conflicting RGB
change overrides an estimated rejection.

Rebuild the target with the current Metal runtime and [vertex recording](#recording-positions)
to capture these states. Old traces can still show RGB history. This version
estimates single-sample triangle lists with complete vertex records, at most
16 instances and 262,144 submitted vertices across instances, subject to the
Mesh Viewer row limit. It does not trace compute or blit writes, individual
MSAA samples, shader-written depth or the actual execution of a discard.
Incomplete data and unsupported cases can leave the test or depth unknown.

## Mesh Viewer

Run `bin/ns frame --demo`, then press **M**. The demo submits 36 indices
for eight positions. Each table row corresponds to one element of the draw
in submission order. **Index** is the raw UInt16 or UInt32 index. **Vertex**
includes the base vertex, or the vertex start for non-indexed draws. Select
a row to mark the vertex on the model. Drag to orbit, scroll to zoom,
click **Wire** to see the edges, and press **F** to fit. Left and Right
step through draws with the mesh view open.

**VS Input** interprets a bound buffer as positions. NS shaders can pull
data from arbitrary buffers, so confirm the suggested layout. Click the
buffer slot to cycle through buffers, click the format to switch between
float2, float3 and float4, and adjust stride and offset in bytes. The default
is float3 with a 12-byte stride. With recorded binding offsets the layout
offset is relative to the binding. For older traces it starts at byte zero
of the exported buffer. Procedural vertices may have no position buffer.

**VS Output** shows the vertex shader's returned `position` as clip-space
XYZW. The preview divides XYZ by W and fits the model to the view. It shows
geometry before viewport and scissor operations. Use **Instance** for
instanced draws. Missing invocations appear as unavailable and their
primitives are omitted. The table does not reconstruct other shader varyings.

### Recording positions

**Capture NS** and **Demo** set `NS_FRAME_MESH=1` for the target build.
For a separate build, set this variable when NS compiles the Metal shaders.
The iOS simulator demo script sets it during project generation and build.
For a separate Xcode target, set it in the NS build environment and rebuild
the shaders before capturing. Use the matching Metal runtime. Precompiled
shader bundles also need regeneration. Existing traces without mesh records
can still show indices and input buffers.

With this option, the NS shader transpiler records vertex and instance IDs
and clip positions through Metal vertex buffer slot 2, reserved by NS. The
runtime binds a separate output buffer per direct draw during capture. The
viewer requests this buffer from the active replay session. Recording adds
GPU work and memory use, so use a normal build for performance measurements.

The viewer supports direct triangle and line lists and shows up to 131,070
submitted rows, with a 32 MiB span for position reads. Output recording is
bounded to 262,144 invocations per draw and 64 MiB per frame. Large draws can
have partial output. Indirect draw parameters, packed attribute formats and
arbitrary vertex-fetch expressions are outside this version.

## Inspect resources

Open **Demo** and click **Fragment shader → tex[1]**. Draw 1 binds
`Left tile` and draw 2 binds `Right tile`. Switching draws fetches the new
contents from the same replay session. If the next draw lacks that slot,
the viewer returns to the draw output. Scroll the right panel to reach
additional bindings. The resource list reflects what gpudebug exposes.

- **Pipeline State** shows the event and geometry. Open **Output & pipeline →
  Pipeline** to read the stage functions, attachment formats, blend factors,
  write masks and sample count. This group also lists color, depth and
  stencil attachments and the index buffer when available.
- **Textures** open in the center. Use RGB, R, G or B and point at the
  image to see coordinates and pixel values. These are bytes in the exported
  PNG. A capture may omit alpha or convert depth and HDR data. Pixel readout
  is available for decoded previews up to 128 MiB. The info button shows
  the original Metal format, dimensions, usage and other recorded properties.
- **Buffers** show byte offsets in hex. Choose Hex, U32 or F32 to interpret
  the data. The word views use little-endian order. Trailing incomplete
  words stay in hex. The demo's `buf[3]` contains 1, 0.5, 0.25 and 0.125.
  The debugger exports the buffer to disk and the viewer pages through it
  in 64 KiB windows.
- **Shader** opens the source saved with that stage. For NS this is usually
  Metal source generated by `ns_shader`. The viewer highlights the entry
  point when found. Use the arrows above the text to change source files
  and scroll horizontally for long lines. Source display requires a capture
  that includes source text and supports up to 16 MiB per file.

The default draw preview uses the first fetchable color attachment. You
can still inspect other bindings on a depth-only draw. This version does
not select mip levels or array slices, step shaders, or measure GPU time.

## Tests

```sh
bin/ns lint nscode/ns_frame
bin/ns lint nscode/ns_frame/test
bin/ns lint sample/ns/frame_capture.ns
bin/ns lint scripts/frame_ios_demo.ns
bin/nsc test --cpu nscode/ns_frame
NS_FRAME_TEST_CAPTURE=1 bin/nsc test --cpu nscode/ns_frame/test/replay_test.ns
NS_FRAME_REQUIRE_TIMES=1 NS_FRAME_TEST_CAPTURE=1 NS_BIN="$PWD/bin/nsc" bin/nsc test nscode/ns_frame/test/replay_test.ns
NS_FRAME_TEST_LIVE="$PWD/sample/ns/frame_capture.ns" bin/nsc test nscode/ns_frame/test/live_test.ns
```

Both replay and the captured program can run through `nsc`. Use a matching
SDK so the compiler can request Metal instrumentation from `ns_shader`.

The default suite checks event and binding pagination, stale selections,
binary windows, session parsing, fragmented capture log lines and device
routing with sample device and process tables. The opt-in test captures the
demo on a Metal display and checks both draws, texture pixels, buffer words,
shader sources, pipeline properties, indices, recorded VS positions and
pixel history for overlapping, depth-rejected and scissored fragments.
To reuse a local or simulator demo
trace, set `NS_FRAME_TEST_TRACE` to its absolute path. Also set
`NS_FRAME_TEST_RESOURCES=1` and `NS_FRAME_TEST_MESH=1` for the cube demo.
Use `NS_FRAME_TEST_HISTORY=1` for the overlapping cube demo and
`NS_FRAME_TEST_DEBUG=1` for NS line mapping, branches, fragment inputs
and stepping. Use `NS_FRAME_TEST_COMPUTE=1` with the dispatch demo for
coordinate input, both compute branch paths and a comparison with the
exported storage buffer. The simulator script enables all five checks.
To test focused recording on the 1024 × 768 Mac demo, run

```sh
NS_FRAME_TEST_CAPTURE=1 NS_FRAME_DEBUG_DRAW=2 NS_FRAME_DEBUG_X=520 NS_FRAME_DEBUG_Y=384 bin/nsc test --cpu nscode/ns_frame/test/replay_test.ns
```

To focus on threadgroup (1, 1, 1) of the first dispatch, run

```sh
NS_FRAME_TEST_CAPTURE=1 NS_FRAME_DEBUG_DISPATCH=1 NS_FRAME_DEBUG_GROUP_X=1 NS_FRAME_DEBUG_GROUP_Y=1 NS_FRAME_DEBUG_GROUP_Z=1 bin/nsc test --cpu nscode/ns_frame/test/replay_test.ns
```
