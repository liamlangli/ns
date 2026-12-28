# `lib/wasm/` — Modular Browser Middleware

`ns build` scans the compiled `.wasm` Import Section and concatenates only the
needed files below (in this exact order) into `<bundle>/ns-wasm.js`.

| File | Lines | Included when `.wasm` imports | Responsibility |
|---|---:|---|---|
| `abi.js` | ~283 | always | `NSBrowserRuntime` constructor, linear memory/string/array/struct ABI, `VIEW` offsets, handle table, `hasDevice()` |
| `view.js` | ~620 | `view`, `gpu`, `ui` | Canvas sizing/DPR, safe-area insets, pointer/key/wheel/pinch/gamepad events, clipboard, `viewImport()` |
| `xr_shaders.generated.js` | generated | `view_immersive_*`, `view_hand*` | WebGL2 fullscreen blit stages |
| `xr.js` | ~781 | `view_immersive_*`, `view_hand*` | WebXR `immersive-vr` session (`XRGPUBinding` + `XRWebGLLayer` fallback), stereo eye loop, spatial ray pointer, `XRHand` tracking |
| `assets.js` | ~239 | `os`, `io`, `ui`, `audio`, `compress` | Virtual FS, `preloadFiles()`, gzip inflate, GLB parsing, image predecode |
| `net.js` | ~230 | `net_rtc_*` | WebSocket signaling, WebRTC data channels and async Web Crypto for the Nanoscript mesh |
| `http.js` | ~45 | `http_fetch_*` | Asynchronous Fetch handles, response text, deadlines and cancellation |
| `web.js` | ~34 | `web` | Visibility, text downloads and declarative single-canvas WebGPU startup |
| `host.js` | ~426 | `std`, `wasm`, `os`, `io`, `net`, `compress` | `wasm`, `net`, `compress`, `io`, `std`, `os` imports |
| `audio.js` | ~104 | `audio` | Web Audio unlock, decode, playback (`audio()`) |
| `gpu_wgsl.js` | ~103 | `gpu`, `shader` | `specializeComputeSource()`, pixel-format math, GPU constants, WGSL workgroup parser |
| `gpu_pipeline.js` | ~966 | `gpu`, `shader` | `shader()`, buffers, textures, frame ring, pipelines, bind-group caches, `bindShaderResources()` |
| `gpu_shaders.generated.js` | generated | `gpu`, `shader` | WebGPU mipmap stages |
| `gpu.js` | ~747 | `gpu`, `shader` | `gpu()` import dispatch |
| `ui_canvas.js` | ~628 | `ui` | UI struct constants, overlay canvas, Canvas 2D renderer, fonts/atlas metrics, panel/world transforms, `uiWrapText()` |
| `ui_shaders.generated.js` | generated | `ui` | WebGPU UI stages |
| `ui_webgpu.js` | ~551 | `ui` | `NSWebGPUUI` MSDF renderer, `initializeWebGPUUI()` |
| `ui_commands.js` | ~632 | `ui` | `ui()` dispatch for lifecycle, fonts, layout, panels, atlases, shapes, clipping, batches, text, colors |
| `ui_widgets.js` | ~290 | `ui` | Immediate-mode widgets (`ui_button`, `ui_slider`, `ui_color_picker`, `ui_hit_region`) and `ui_text_sel_*` |
| `core.js` | ~269 | always | `initializeGPU()`, `importsFor()`, `loadShaders()`, `invoke()`, reload socket, `boot()`, exports |

Build and assembly rules

- Keep shaders in `lib/shaders/src`. Run `make sdk-shaders` at the repository root to regenerate the three JavaScript modules with `ns_shader`.
- Keep the assembly order in `src/ns.c` (`ns_wasm_assemble_runtime`) and `test/ns_wasm_loader.mjs` (`ALL_WASM_PARTS`) in sync with this table.
- Optional cross-module calls from always-included or lower-layer files must use optional chaining or presence checks (`this.unlockAudio?.()`, `this.syncUIOverlay?.()`, `this.clearBindGroupCaches?.()`, `this.resizeCanvas?.()`, `runtime.preloadFiles`, `runtime.gpu`).

### Browser pages

See the [Wasm API](../../doc/wasm.md#browser-pages) and the
[relay dashboard](../../nscode/ns_relay/dashboard/src/main.ns). The browser
host supplies Fetch, Blob downloads, visibility and raw view events. The
`ui_controls` functions in [ui.ns](../ui.ns) handle focus, selection, menus,
scrolling and hit testing. They compile directly into Wasm alongside the
application and `json`. A UI-only WebGPU app shares the main canvas. A
separate GPU scene retains its independent UI overlay.

### HDR canvas

A WebGPU app can export `fn set_hdr_output(enabled: i32)` to opt in.
Start in SDR. On each canvas resize or frame, the runtime checks the display
and calls the setter on transitions. A value of 1 means the canvas confirmed
an extended sRGB `rgba16float` configuration. Use floating-point scene targets
and output sRGB-encoded highlights above 1.0. Leave ordinary UI whites at 1.0.
Zero means use the original SDR path. The setter should only store the mode.
Rebuild affected targets before the next draw, even if the size is unchanged.
Custom shells must call `runtime.resizeCanvas()` before drawing frames.
XR uses its own target format. The built-in WebGPU UI renderer stays SDR.
