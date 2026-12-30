# WebAssembly browser projects

Nanoscript browser applications use the normal `app` module type plus the
orthogonal Wasm target:

```toml
schema = "ns.mod/v2"
name = "example"
version = "0.1.0"
type = "app"
target = "wasm"
source = "."
entry = "main.ns"
# Optional custom browser page:
# shell = "index.html"
```

`ns build` writes `<bundle>/<safe-name>.wasm`, `<bundle>/<safe-name>.wasm.map`,
`<bundle>/ns-wasm.js`, and `<bundle>/index.html`, where `<bundle>` is `.bin/` for
the manifest above and `.bin/<target name>` for a browser `[[targets]]` table,
which keeps two browser targets of one project apart. The generated page title is the manifest
`name`. Its favicon is copied from the manifest `icon`; without one, the
official `ns.svg` installed with Nanoscript is copied into the bundle and
used instead. A canvas `view_create` title is retained as its accessibility
label and does not replace the page title. If `<source>/assets` exists, its tree is synchronized into
`<bundle>/assets` without removing unrelated output. `-o path/app.wasm` puts all
browser artifacts and the selected favicon beside that path. Wasm replacement is atomic: a failed
compile leaves the previous runnable artifact intact. The bundle is also
incremental: `ns build` keeps it when the module is in place and every recorded
input — sources, manifest, assets, shell, icon, the installed `lib/wasm/`
middleware modules assembled into `<bundle>/ns-wasm.js`, and
the `ns` executable — is unchanged since the recorded build. A change confined
to the files the bundle copies rather than compiles — an asset, the page shell,
the icon, or an included `lib/wasm/` module — re-packages the bundle and leaves the
module in place, so editing a browser script or a model does not recompile the
program. `--force` rebuilds it anyway, and `ns clean` removes the build output
under `.bin/` (keeping the `.bin/ns_lens` state directory `ns` never builds).

For a custom browser UI, set `shell` to an HTML file relative to the manifest.
The builder copies it to `<bundle>/index.html` after expanding the shell markers.
`{{wasm}}` is the generated module filename, `{{title}}` is the HTML-escaped
manifest name, and `{{favicon}}` is the copied favicon filename. Including
`{{ui_fonts}}` copies the SDK fonts into the bundle and expands to their
directory. A WebGPU UI shell can load `{{ui_fonts}}/pingfang_sc.nsfont` and
`{{ui_fonts}}/latin_mono.nsfont` from there. The standard
`ns-wasm.js` module remains available beside the page, and a project `assets/`
tree is still synchronized into the bundle. Omitting `shell` retains the
generated full-page canvas shell.

A custom shell can call `boot(wasmURL, { prepare, wasmCache })` from
`ns-wasm.js`. The optional `prepare` callback can load host resources while
the module and its browser backends initialize. A promise returned by
`prepare` must resolve before `__ns_init` and `main` run. `wasmCache` is the
Fetch request cache mode for the module and defaults to `"no-store"`. A shell
with versioned URLs can pass `"default"` to use ordinary HTTP caching. Pass
`env` as a map of string values to expose configuration to the program via
`os_env`.

Entries in `assets` can be URL strings or gzip descriptors of the form
`{ url, path, gzipBytes }`. A descriptor streams a gzip file from `url`,
checks that the decoded size matches `gzipBytes`, and exposes the decoded
file at `path`. Asset progress counts bytes transferred from the URL. Use
`assetCache: "force-cache"` for URLs that change with the file contents.

`maxPixelRatio` caps the canvas backing size relative to its CSS size.
For a GPU-bound app, `paceGPU: true` waits for submitted GPU work to finish
before running another frame. If the module exports
`fn gpu_frame_time(ms: f64)`, it receives elapsed time from the start of
the submitted frame through GPU queue completion.

### Async pipeline prewarming, caching, and profiling

The browser middleware (`lib/wasm/gpu_pipeline.js`) optimizes WebGPU shader and
pipeline compilation across startup and runtime:

- **Async parallel compilation:** Prewarmed pipelines compile via
  `createRenderPipelineAsync` / `createComputePipelineAsync` through a
  priority queue (`HIGH` / `NORMAL` / `LOW`) with bounded concurrency.
- **Deduplication & caching:** `GPUShaderModule`, render-state handles
  (`gpu_state_create` / `gpu_state_stencil`), `GPURenderPipeline`, and
  `GPUComputePipeline` are cached by canonical descriptor keys. Concurrent
  requests for the same pipeline share a single in-flight `Promise`, and
  deterministic labels (`ns:vertex:<entry>`, `ns:render:<vs>+<fs>`,
  `ns:compute:<entry>`) support browser-native cache hits. Render passes also
  cache a fast lookup map keyed by `(stateHandle, activePassFormatKey)` per
  shader.
- **Automatic overlap in `boot()`:** Immediately after `initializeGPU()`
  succeeds, `boot()` prewarms embedded `ns.shaders` modules and compute
  pipelines in parallel with `preloadFiles()` and `prepare()`.
- **UI pipeline overlap:** The WebGPU UI backend (`lib/wasm/ui_webgpu.js`)
  compiles its render pipeline asynchronously in parallel with `loadFonts()`,
  falling back synchronously only if `flush()` runs before compilation resolves.
- **WASM `memory.grow` safety:** Browser middleware helpers (`view.js`,
  `gpu.js`) allocate WASM memory and write string payloads *before* acquiring
  `this.view()`, preventing stale `DataView` exceptions when `memory.grow`
  detaches the backing `ArrayBuffer`.
- **WGSL codegen & validation:** When emitting WGSL, `ns_shader` emits `let`
  for immutable locals, drops `ns_arg_` copies for immutable parameters, uses
  inline struct constructors, lowers constant `shader_root_f32(K)` reads,
  eliminates dead prelude/math helpers, strips redundant parentheses and
  identity scalar casts, and enforces fragment-stage uniform control flow for
  `ddx`/`ddy`.

`boot()` accepts these optional pipeline controls:

| Option | Default | Description |
| --- | --- | --- |
| `pipelineConcurrency` | `clamp(floor(hwConc * 0.75), 2, 8)` | Maximum in-flight async pipeline compilations. |
| `onPipelineProgress` | `null` | Callback `{ total, completed, pending, failed, progress }`. |
| `autoPrewarmCompute` | `true` | Automatically enqueue compute pipelines at `NORMAL` priority on creation. |
| `prewarmShaders` | `true` | Pre-create `GPUShaderModule`s for `ns.shaders` during `boot()`. |
| `prewarmCompute` | `true` | Prewarm embedded compute pipelines during `boot()`. |

`NSBrowserRuntime` also exposes `prewarmEmbeddedShaders()`,
`prewarmEmbeddedComputePipelines(priority = 1)`, `waitForPrewarm(minPriority = 2)`,
and `getPipelineProfile()`, which returns:
`{ backend, concurrency, total, completed, pending, failed, shaderModuleHits, shaderModuleMisses, pipelineHits, pipelineMisses, promiseReuses, syncFallbacks, totalCompileMs, wallCompileMs, firstUseWaitMs, firstFrameReadyMs, firstFrameQueueMs, cacheHitRate, entries }`.

Example custom `index.html`:

```js
import { boot } from "./ns-wasm.js";

const game = await boot("./app.wasm", {
  assets: preloadAssets,
  pipelineConcurrency: 6,
  prewarmShaders: true,
  prewarmCompute: true,
  onPipelineProgress({ completed, total, progress }) {
    loadStatus.textContent = `SHADERS ${completed}/${total} · ${Math.round(progress * 100)}%`;
  },
});
window.__pipelineProfile = () => game.runtime.getPipelineProfile();
```

The Wasm module carries the standard `sourceMappingURL` custom section pointing
to its sibling Source Map v3 file. Generated columns are absolute byte offsets
in the Wasm binary, as required by the WebAssembly debugging convention. The
map preserves original project filenames and line/column locations across the
merged translation unit and embeds `sourcesContent`, so Chrome DevTools can
display and debug `.ns` sources without exposing the project source tree as
ordinary static files.

The application must export `fn main()` or `fn main() i32`. The middleware
initializes its full-page canvas and WebGPU device first, calls `__ns_init`, and
then calls `main` once. A project may also declare:

```ns
fn frame(time_ms: f64, width: i32, height: i32) {
    // width and height are framebuffer pixels, including device pixel ratio.
}
```

The middleware invokes `frame` from `requestAnimationFrame`. WebGPU is the only
GPU backend; there is no WebGL fallback. `view_create` returns a `ref view`
backed by the generated HTML canvas. Its logical/framebuffer dimensions,
display ratio, pointer/buttons/scroll, keyboard edges, standard gamepads,
gesture state, and clipboard cache are maintained by the browser middleware.
Wheel travel is normalized to the sign and the pixel unit the native backends
publish, and both kinds of browser pinch - a two-finger touch and the ctrl-held
wheel a trackpad sends - fill the gesture zoom factor. The shell suppresses
the canvas focus outline and context menu; pointer drags retain capture until
release, including when the pointer moves outside the canvas. Pass that view to
the normal typed `gpu_request_device(v: ref view)` API; it reports whether the
automatically requested adapter/device is available. GPU calls return failure
values or safely do nothing when it is not. In a browser, device loss calls
`location.reload()` (falling back to requesting a new adapter/device when
`location.reload` is unavailable). The Wasm module exports `memory`, `__ns_alloc`,
`__ns_init`, `main`, and optional `frame`. Shader functions named `vs_*`,
`fs_*`, `ps_*`, or `cs_*` are transpiled to WGSL during the build and stored
with vertex reflection in the `ns.shaders` custom section.

`ns run [path] --port <n>` builds first, binds only to localhost, and serves the
bundle without opening a browser. The default port is 9001; port 0 asks the OS
for a free port and prints the selected URL. On an interactive terminal, the
server captures rebuild output and clears and refreshes its status view in place
(showing the URL, target, build status and timing, connected clients, paths, and
recent diagnostics on build failure) instead of appending continuous build logs.
Responses use `Cache-Control: no-store`; `.wasm` is served as `application/wasm`,
`.wasm.map` as `application/json`; GET, HEAD, and traversal rejection are
handled explicitly.

The installed `wasm_dev.ns` module owns the accept loop, project fingerprint,
100 ms change debounce, rebuild scheduling, WebSocket client list, and reload
broadcast. Its narrow native companion provides loopback/nonblocking sockets,
bounded HTTP header input, static-file transfer, RFC 6455 SHA-1/Base64 upgrade,
SIGPIPE-safe frames, stable path/size/nanosecond-mtime fingerprints, and a
synchronous `ns build`. `/__ns/reload` sends `{"type":"reload"}` after a good
build or `{"type":"build-error"}` after a failed one. The browser keeps the
last good app running and shows an error overlay until the next successful
reload. The middleware opens this development socket only on loopback pages;
deployed static bundles do not reconnect to a nonexistent endpoint.

The browser ABI supports typed scalar and enum computation, mutable globals,
functions/control flow, UTF-8 strings including runtime concatenation and
lexicographic comparison, checked arrays, plain structs, `ref` (lowered to
`i32`), portable `std`, `simd`, `nn`, `shader` (WGSL metadata),
browser `gpu`, canvas-backed `view` (including WebXR `view_immersive_*` and
`view_hand*`), `ui`, and browser subsets of `os` (portable subset), `io`
(preloaded images and GLB), `audio` (Web Audio), `compress` (gzip/zlib),
`net`, `http` (the four `http_fetch_*` calls), `web` and the pure Nanoscript
`json` module. See the [browser middleware](../lib/wasm/README.md).
Arrays use a wasm32 descriptor containing data, length,
and capacity; plain structs use compiler-resolved field offsets in linear
memory. Unsupported dynamic or host-only operations produce source-located
build diagnostics; in particular arbitrary `any`, unions, task/async, closures,
dicts/sets, HTTP listeners, `desktop` and `archive` are not browser features.
The browser event loop
remains owned by the generated shell, so `view_run` is nonblocking and the
exported `frame` function is the frame callback.

## Browser pages

`use http` exposes the [asynchronous text client](../lib/http.ns). Start
with `http_fetch_start("GET", "/v1/activity", "", "", 8000)`. Arguments
are method, URL, newline-separated header lines, body and timeout in
milliseconds. A positive result identifies a request. Poll
`http_fetch_status(handle)` from `frame`. Zero means pending, a positive
value is the HTTP status, -1 indicates a network error or timeout and -2
indicates an unknown handle. Read the UTF-8 text with
`http_fetch_body(handle)`. Always call `http_fetch_release(handle)` after
reading or when cancelling. Browser origin and content policies apply.

For a full-window WebGPU application, `use web` provides
[browser services](../lib/web.ns) and an optional declarative launch path.
The [relay shell](../nscode/ns_relay/dashboard/index.html) loads
`ns-wasm.js` as a module script and contains one canvas.

```html
<canvas id="ns-canvas" role="application" data-ns-wasm="./{{wasm}}"
        data-ns-ui-fonts="./{{ui_fonts}}" data-ns-reload="false"></canvas>
```

`{{ui_fonts}}` makes the packager copy the SDK MSDF atlases. This startup
path requires WebGPU. A shell can display a loading or failure message
using `body[data-loading]` and the canvas's `data-error` string.
`data-ns-reload="false"` disables the loopback reload socket. Custom shells
that call `boot()` themselves should omit `data-ns-wasm`.

Use one `ui_controls {}` value per scrollable view. The [implementation](../lib/ui.ns)
compiles into both native and Wasm programs. The [dashboard frame](../nscode/ns_relay/dashboard/src/main.ns)
shows the call order.

1. When the view and application are unchanged, `ui_controls_pending(ref c, v)`
   reports input, held navigation keys and ongoing scroll animation.
2. After `ui_begin_frame(r)`, call `ui_controls_begin(ref c, r, v, time_ms)`.
   Supply control rectangles in document points. Subtract `c.page.offset`
   when drawing document content. Register off-screen controls as well to
   preserve keyboard order and automatic focus scrolling.
3. `ui_control` accepts a stable string ID and an enabled flag. It activates
   on a matching press and release or on keyboard activation. Use
   `ui_button_face` for custom button content and `ui_checkbox` for a toggle.
   `ui_dropdown` returns a selected index or -1. The open menu consumes
   pointer and keyboard input before the document.
4. Call `ui_controls_end(ref c, r, v, content_height)`. If `c.open` matches
   `ui_control_id(id)`, pass that menu's labels to `ui_dropdown_draw` last.
   Flush the UI and call `view_input_reset(v)`. Labels are only needed during
   the draw. No hidden HTML controls are created.

`web_page_visible()` tracks tab visibility. `web_download_text(filename,
mime, text)` starts a browser download using application-provided bytes,
as in the dashboard's [CSV formatter](../nscode/ns_relay/dashboard/src/format.ns).

## WebXR

When a module imports `view_immersive_*` or `view_hand*`, `ns build` includes
`lib/wasm/xr.js` in `ns-wasm.js`. It manages `immersive-vr` WebXR sessions
using `XRGPUBinding` with an `XRWebGLLayer` fallback, runs the stereo eye loop,
exposes spatial ray pointers, and tracks `XRHand` joints when available (see
[hands.md](hands.md)).

Every struct is laid out the same compact wasm32 way, including the structs a
lib module such as `view` or `ui` declares: fields sit in declaration order,
each aligned to its own size capped at four bytes, so a `str`, array or fn
handle takes four bytes, an `any` handle eight, a bool a four-byte slot, and an
f64 keeps its eight-byte payload at four-byte alignment. A native build gives a
lib struct the C layout the module published, because the library itself may
have allocated it; nothing does in the browser, where the middleware allocates
every struct out of the module's own linear memory, so the browser target uses
the layout above and `ns-wasm.js` reads the fields at those offsets.

## The `ui` module in the browser

Applications can select the built-in WebGPU backend with
`boot(url, { webgpuUI: { fonts } })`. The flat UI renderer consumes the same
`ui` commands and draws them in a single pass. UI-only applications render
directly on the main WebGPU surface. The `fonts` object maps numeric
`UI_FONT_*` values to an `.nsfont` URL, a pair `[nsfontURL, faceName]`, or
`[metricsURL, atlasURL, optionalFaceName]` for split assets.
This backend supports flat rectangles, shapes, gradients, text, clipping and
image atlases. Use the default backend for 3D panels and text arcs.

Every `ui` entry point `lib/src/ui.c` implements is available on the Wasm
target's default Canvas 2D backend in `lib/wasm/` (assembled into `ns-wasm.js`): the batched renderer
(shapes, arcs, triangles, polylines, textured atlases, clipping, retained
rectangle batches), text (single line, wrapped, arced, vertical, measurement,
caret hit-testing), the safe-area and layout helpers, the immediate-mode widget
layer (buttons, sliders, colour pickers, hit regions), and the selectable
read-only label helpers.

A 3D panel (`ui_set_panel`) is drawn with the affine map through its three
projected corners, since Canvas 2D has no perspective, and without depth, so
scene geometry in front of it does not hide it. `ui_panel_touch_update` tracks
fingertips exactly as a native build does. Commands recorded between `ui_begin_overlay` and
`ui_end_overlay` are drawn flat, as they are natively.

An application that imports `gpu` and `ui` keeps the scene on its WebGPU
canvas. The middleware gives the UI a transparent overlay canvas that
tracks the scene canvas's box and backing-store size. Input reaches the
view underneath. Pass zero alpha to `ui_flush` to show the scene through
the uncovered areas.

The default Canvas 2D backend measures glyphs with the page's font stack
and aligns text using the shipped atlas ratios. Its font loading calls
report a missing atlas and leave text on the fallback face. WebGPU uses
the MSDF metrics and textures supplied to `boot()`.

## World-space UI recording

`ui_begin_world(renderer, view_proj, model)` snapshots two column-major
16-float matrices for a run of ordinary `ui_draw_*` calls. `model` transforms
local `(x, y, 0, 1)` into world space; `view_proj` outputs reverse-Z clip space.
`ui_end_world` returns to screen recording. Up to eight world/tilted scopes
share a frame; scopes cannot nest. Begin returns false without changing state
when it cannot record: only draw and end after a successful begin.

Each run keeps its own matrix snapshot, so one frame may draw many world
frames and later matrix mutations cannot move earlier geometry. The native
UI pipeline preserves clip depth and tests/writes reverse-Z for world runs;
fully uncovered font/image fragments do not write rectangular occluders.
No intermediate layer image or texture array is created by this API.

The browser command recorder also snapshots both matrices per run. A WebGPU
UI consumer can bind them with the run's VB/IB/UB and draw indexed geometry
directly into a shared scene, then apply whole-frame post-processing. The
legacy Canvas 2D UI fallback provides only an affine approximation; it does
not supply perspective-correct depth or full world rendering.

Standalone `ns --wasm file.ns -o file.wasm` uses the same validated emitter but
does not generate a browser shell.

The browser shell follows the [WebAssembly Web API](https://webassembly.github.io/spec/web-api/),
the reload channel uses [RFC 6455](https://www.rfc-editor.org/rfc/rfc6455.html),
and adapter/device setup and loss handling follow the current
[WebGPU specification](https://gpuweb.github.io/gpuweb/).
