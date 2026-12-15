# ns trace

A 120 FPS **Hybrid Ray-Traced Renderer** for Metal and WebGPU. Hardware triangle
rasterization handles all direct surface visibility, material texturing, and
analytical direct PBR lighting, while the GPU BVH ray tracer (`scene_raycast`)
runs strictly for **Ray-Traced Soft Shadows, Ray-Traced Ambient Occlusion (AO),
and Ray-Traced 1-Bounce Global Illumination (GI)**.

The app and benchmark open on an abandoned factory courtyard with overhead pipe
bridges, surrounding multi-story buildings, exterior metal staircases,
alpha-masked chain-link fences and grated catwalks, outdoor AC units, silos,
and a tall smokestack lit by a gradient sky and warm late-afternoon directional
sunlight.

## Pipeline modes

- **Deferred Hybrid (Desktop default)**:
  1. Full-resolution compact **2-RT G-Buffer** raster pass (`RGBA16F` octahedral
     normal + dual-`f16` linear depth, and `RGBA16F` linear albedo + packed
     roughness/metalness) with hardware reverse-Z depth testing and alpha-mask
     discard.
  2. Half-resolution **RT Shadow + RT AO + RT 1-Bounce GI** compute pass using a
     2×2 rotating frame anchor and `16×16×32` spatiotemporal blue noise (STBN).
  3. **Temporal reprojection** with neighborhood variance clamping + two-pass
     edge-stopping **bilateral spatial denoise**.
  4. Full-resolution **Deferred PBR Composite** with joint-bilateral RT upsampling
     and ACES filmic tonemapping directly into the screen framebuffer.
- **Forward Hybrid (Mobile default, `trace_mobile`, or press `F`)**:
  1. Low-resolution **1-RT Surface Pre-Pass** (`RGBA16F` normal + depth, ~96K RT
     pixels) with reverse-Z depth testing and alpha-mask discard.
  2. Low-resolution **RT Shadow + RT AO + RT GI** compute + temporal accumulation
     + bilateral denoise.
  3. Fullscreen **Forward PBR + Reverse-Z Sky Backdrop** raster pass directly into
     `gpu_screen_pass_begin_depth` with joint-bilateral RT lookup per fragment.

Press **F** at runtime to toggle between Deferred Hybrid and Forward Hybrid, and
press **B** to switch between Binary BVH and Quantized BVH4 traversal.

## Run

From `nscode/ns_trace` with the current SDK:

```sh
ns run ns_trace
ns run --port 9001 ns_trace_web
ns project
```

On macOS the default window fills the visible work area, native windows target
120 FPS, and native Apple builds enable the Metal Performance HUD in the
upper-right corner by default (`MTL_HUD_ENABLED=0` disables it). The browser
drives input and rendering through its animation loop.

Drag to look around. **W/S** or the up and down arrows fly along the view
direction, including up or down when tilted. **A/D** or the left and right
arrows strafe. **E** rises and **Q** descends vertically. On touch devices,
look up or down and pinch to fly along that direction.

## Traversal and tests

The underlying `use trace` BVH, ReSTIR DI, and ReBLUR modules remain intact and
tested alongside the new hybrid renderer kernels and tessellated scene raster
builder.

## Verification

```sh
ns lint
ns test
ns check ns_trace
ns check ns_trace_web
ns run ns_trace_bench --desktop
ns run ns_trace_bench --mobile
tools/deploy_web.sh --stage-only
```
