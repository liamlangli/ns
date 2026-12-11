# ns trace

An interactive, one-sample-per-pixel path tracer for Metal and WebGPU. The same
Nano Script compute kernels trace indexed mesh geometry and analytic spheres,
ellipsoids, boxes, cylinders, and capsules. The renderer estimates area-light
visibility, diffuse indirect lighting, and rough specular reflections. Sponza
is the default scene when its assets are present. The built-in gallery keeps
the same renderer runnable on a fresh checkout.

## Run

From `nscode/ns_trace` with the current SDK:

```sh
python3 tools/fetch_sponza.py
ns run ns_trace_bench --prepare
ns run ns_trace
ns run --port 9001 ns_trace_web
ns project
```

The fetch command pins the [Khronos Sponza revision](https://github.com/KhronosGroup/glTF-Sample-Assets/tree/e124e8d8d7330a5372bc2b4d00d39a4a9d7997ea/Models/Sponza)
and places the model's license notice with the generated asset. The preparation
command writes a versioned `assets/sponza.trace` cache. macOS and the browser
prefer the cache when present. It can also be bundled by the generated iOS
project, so mobile can skip parsing the GLB and rebuilding the BVH at launch.
Regenerate the cache after fetching a different source asset or changing the
packed layout. Run `ns project` from this folder to generate the Apple project
for the macOS and iOS builds.

Drag to look around. **W/S** or the up and down arrows fly along the view
direction, including up or down when tilted. **A/D** or the left and right
arrows strafe. **E** rises and **Q** descends vertically. On touch devices,
look up or down and pinch to fly along that direction. Press **B** to switch
between the binary BVH and the default quantized BVH4.

## Traversal and denoising

`use trace` exposes primitive intersections, binary SAH construction, BVH4
packing, a CPU ray query, and a closest-point query for transformed triangle
meshes. BVH4 nodes pack four sets of conservatively quantized bounds into
64 bytes and store leaf ranges directly in the parent. Traversal sorts child
entries with a five-comparison network, uses a single stack word per active
node, and loads material data after the final hit. Alpha-masked surfaces still
check coverage before accepting a candidate. The GPU triangle records contain
an anchor and two precomputed edges. See the [BVH performance article](https://ben3d.ca/blog/how-i-doubled-three-mesh-bvh-performance).

The NS implementation of the ReBLUR pipeline runs separate diffuse and
specular signals. It uses a guide-aware prepass, camera reprojection and
history rejection, fast history for anti-lag, disocclusion repair, and
hit-distance-guided adaptive spatial filtering before material remodulation.
With a stationary camera, the renderer reuses primary hits and material
properties, averages new lighting samples, and fades out the spatial filter.
The history-repair pass is skipped once every pixel has four samples.
Desktop and native interactive rendering reuse the finished HDR image after 64 samples.
Camera movement, resizing, and traversal changes resume tracing.
See the [NVIDIA NRD signal contract](https://github.com/NVIDIA-RTX/NRD).

The desktop interactive scale fits within 960×540 internal pixels. Native
iOS also caps the internal image at 230,400 pixels, maintaining the viewport
aspect ratio. The compute grid rounds up to 8×8
tiles to keep Metal threadgroups full at odd extents. The HDR output uses
R11G11B10F (4 bytes per pixel), with RGBA16F fallback when Metal or WebGPU
cannot write the packed format. HDR buffers carry linear RGB.

## Mobile WebGPU

On browsers with a coarse primary pointer, the canvas backing size caps at
one pixel per CSS pixel. During camera motion, primary rays record textured
surfaces at preview resolution. One sample per 2×2 block traces a diffuse
bounce and direct visibility, or a reflection on strongly metallic surfaces.
A screen-space resolve reconstructs colored
indirect light and shadows using surface normals and positions to reject
samples across edges. The browser keeps one GPU submission in flight and
adjusts the preview pixel budget from 6,144 to 65,536 based on queue
completion time.

After 140 ms without camera motion, full path tracing and ReBLUR refine a
separate HDR image of up to 98,304 pixels. Each frame submits one row strip.
The browser displays the last completed image until a full new sample is
ready. Refinement stops at 32 samples and restarts after camera motion or a
viewport change.

The upper-right FPS meter uses the most recent 30 intervals between scene
presentations. Compute-only refinement strips do not count as frames.

## Mobile performance compared with Inscale

- The bundled Sponza scene has about 262,000 textured triangles and two BVHs.
  Inscale uses an analytic room and furniture BVH. Sponza traversal fetches
  triangle data and checks alpha coverage for masked candidates. Accepted
  hits load the material and sample the base-colour atlas.
- In the full path tracer, each hit can launch a diffuse bounce, a specular bounce,
  and up to three shadow rays, in addition to the primary ray. Inscale
  usually samples indirect light at one eighth of the pixels, shares a
  sampled direction between both lobes, and reuses lighting through SHaRC.
  It also throttles cache updates and caps its settled accumulation.
- ReBLUR reprojects and filters the two lobes independently. In the full interactive path, motion invokes
  the prepass, temporal accumulation, disocclusion repair, and spatial
  resolve. The guides, histories, scratch, reflectance, and packed HDR
  output together allocate 320 bytes per internal pixel on the packed HDR
  path. Neighbor taps add reads on top of those allocations. Inscale packs
  several guide and radiance fields and uses SVGF with a different tap and
  history layout. Its native internal targets allocate 170 bytes per pixel
  before the optional 8-byte denoised output, the fixed SHaRC buffers, and
  the full-resolution upscale target.
- The fullscreen presentation still samples and tone maps at the drawable
  resolution. The packed HDR format halves the output image's storage
  and per-texel bandwidth compared with RGBA16F. Lowering the internal
  pixel budget reduces ray work and denoiser traffic as well.
- The prepared cache removes GLB parsing and BVH construction from warm
  startup. Fetching, reading, and uploading the roughly 42 MiB local
  Sponza cache, and compiling the shader pipelines, are separate from
  interactive GPU time.

## Check and benchmark

```sh
ns test
ns test --cpu
ns check ns_trace
ns check ns_trace_web
ns run ns_trace_bench
ns run ns_trace_bench --demo
ns run ns_trace_bench --mobile
ns run ns_trace_bench --viewport
```

The headless benchmark reports warm P50 and P95 submit-to-GPU-idle wall
times. It measures a fixed camera path for both traversal modes and stationary
accumulation for BVH4. The default is 320×180, `--mobile` uses 640×360, and
`--viewport` exercises an odd 913×431 grid. Timings include denoising.
The prepare mode reports Sponza import, BVH build and packing, and cache
write times separately.

## Publish on liamlangli.com

From this folder, run `tools/deploy_web.sh` to build and publish a versioned
release at [liamlangli.com/ns-trace/](https://liamlangli.com/ns-trace/). The
script uses the personal site's `lang` SSH alias and verifies the served
HTML, Wasm, JavaScript, favicon, and Sponza cache. Run
`tools/deploy_web.sh --stage-only` to build the files in `bin/ns_trace_site/`.
The public build opens the CC BY 3.0 Crytek Sponza from the McGuire Computer
Graphics Archive and links to its credits in the page metadata. It downloads
a lossless gzip cache (about 13 MiB for the current scene) and decodes it
while it streams. The filename includes the compressed file's SHA-256 so
the browser can reuse the download on refresh and fetch a new URL when
the scene changes. Local native builds use the ready-to-upload raw cache.
The first deployment prepares this cache with Blender. Run `sh tools/prepare_web_scene.sh`
to regenerate it, setting `BLENDER_BIN` if Blender is installed outside the
standard locations.
The Khronos Sponza cache in `assets/` is for local builds.
