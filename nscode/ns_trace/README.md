# ns trace

An interactive, one-sample-per-pixel path tracer for Metal and WebGPU. The same
Nano Script compute kernels trace indexed mesh geometry and analytic spheres,
ellipsoids, boxes, cylinders, and capsules. The app and benchmark open on a tiled outdoor
colonnade lit by a gradient sky and a cool directional light. The sun has a 2° angular
radius. The main tracer casts four shadow rays on the first stationary frame,
then two per frame during motion and accumulation. Diffuse sky lighting and glossy reflections
still use stochastic samples. No scene downloads or cache preparation are required.

## Run

From `nscode/ns_trace` with the current SDK:

```sh
ns run ns_trace
ns run --port 9001 ns_trace_web
ns project
```

On macOS the default window fills the visible work area. Native windows request continuous drawing at 60 FPS. The browser drives
input and rendering through its animation loop.

Drag to look around. **W/S** or the up and down arrows fly along the view
direction, including up or down when tilted. **A/D** or the left and right
arrows strafe. **E** rises and **Q** descends vertically. On touch devices,
look up or down and pinch to fly along that direction. Press **B** to switch
between the default binary BVH and quantized BVH4.

## Traversal and denoising

`use trace` exposes primitive intersections, binary SAH construction, BVH4
packing, a CPU ray query, and a closest-point query for transformed triangle
meshes. BVH4 nodes pack four sets of conservatively quantized bounds into
64 bytes and store leaf ranges directly in the parent. Traversal sorts child
entries with a five-comparison network, uses a single stack word per active
node, and loads material data after the final hit. Alpha-masked surfaces still
check coverage before accepting a candidate. The GPU triangle records contain
an anchor and two precomputed edges. See the [BVH performance article](https://ben3d.ca/blog/how-i-doubled-three-mesh-bvh-performance).

For area lights, ReSTIR DI draws four uniform candidates on the area light per primary hit.
It combines these with the reprojected reservoir and a random neighbour from
the preceding frame, rejecting incompatible positions and normals. Each
selected sample gets one visibility ray. Reservoirs are double-buffered and
reset on a resize, traversal change, or mobile refinement restart. Indirect
diffuse and GGX visible-normal reflections use separate digitally shifted
Sobol sequences with local spatial ranking. Secondary radiance peaks are
limited to 8. The directional shadow is averaged separately and restored after
filtering. Stationary pixels with indirect luminance variance above 0.035
get a second diffuse bounce sample starting on frame five.

The NS implementation of the ReBLUR pipeline runs separate diffuse and
specular signals. It uses a guide-aware prepass, camera reprojection and
history rejection, fast history for anti-lag, disocclusion repair, and
hit-distance-guided adaptive spatial filtering before material remodulation.
While moving, the full renderer samples shadows, diffuse bounces and glossy
reflections with a 16×16×32 spatiotemporal blue noise tile. Regenerate it
with `python3 tools/make_stbn.py` (NumPy). Sun irradiance has separate
reprojected history and a bilateral filter. The two indirect lobes track
luminance variance for à-trous filtering at strides 1, 2 and 4. HDR TAA
clips reprojected colors in YCoCg before motion-weighted blending.
Primary rays use a shifted R2 subpixel sequence. Stationary pixels that hit
different primitives accumulate fully shaded linear RGB, including sky misses,
so silhouette coverage survives material remodulation.
The desktop renderer filters diffuse light at strides one and two during
the first 15 stationary frames, reducing strength as variance falls.
Desktop and native interactive rendering reuse the finished HDR image after 128 frames.
Camera movement, resizing, and traversal changes resume tracing.
See the [NVIDIA NRD signal contract](https://github.com/NVIDIA-RTX/NRD).

The native desktop renderer fits within 1600×1000 internal pixels. Desktop
WebGPU keeps a 1280×800 cap to limit storage buffer size. Native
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

## Verification

```sh
ns test
ns check ns_trace
ns check ns_trace_web
ns run ns_trace_bench
ns run ns_trace_bench --mobile
ns run ns_trace_bench --desktop
ns run ns_trace_bench --viewport
tools/deploy_web.sh --stage-only
```

The benchmark compares moving binary BVH and BVH4 traversal, then measures
stationary accumulation with both trees. Staging writes the standalone browser bundle
to `bin/ns_trace_site/`. Running the deployment script without `--stage-only`
publishes the bundle to the configured site.
