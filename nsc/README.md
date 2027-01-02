# nsc: GPU-accelerated Nanoscript compiler (written in Nanoscript)

`nsc` is the self-hosted Nanoscript compiler (formerly `ns/`), designed around
**ultra-fast, massively parallel GPU compilation**.

- **Iteration 1** kept the full 4-stage self-hosted front-end/interpreter
  (`lexer` → `parser` → `checker` → `interp`) and added a **GPU function-block
  compiler** (`cs_compile_block`, `cs_optimize_block`) — one GPU lane per
  function block.
- **Iteration 2** added GPU-friendly **size-bucketed lane dispatch** and a
  GPU-resident **`Count → Parallel Prefix Sum (Scan) → Emit`** codegen pipeline
  with `.nsc` (`ns_cpu` v1) and **AArch64 AOT** (Mach-O arm64 `.o` + native
  link) backends.
- **Iteration 3** adds:
  - **GPU-native `f32` floating-point compilation** (literals, params, locals,
    returns, `lit`s, arithmetic, comparisons, explicit `as f32`/`as i32` casts,
    constant folding, and full **AAPCS64 `w0..w7` / `s0..s7`** ABI).
  - **Top-level `lit` & `enum` constant table** (`BIR_BUF_CONSTS`, slot 10)
    resolved on the GPU in O(1) without fallback.
  - **Third GPU-parallel backend: WebAssembly 1.0 (`.wasm`)** (`cs_count_wasm` /
    `cs_emit_wasm`), verified end-to-end on Chromium V8.

- **Iteration 4** adds:
  - **Flat `struct` GPU SROA (Scalar Replacement of Aggregates)**: top-level
    scalar structs (`1..8` fields, `BIR_BUF_STRUCTS` slot 11) expand directly
    into virtual registers (struct params flattened, value-copy `BOP_MOV` per
    field, field reads/writes/compound ops, automatic constant folding &
    unused-field DCE).
  - **Fourth GPU-parallel binary backend: x86_64 ELF64 & Mach-O**
    (`cs_count_x86_64` / `cs_emit_x86_64`, System V AMD64 ABI, NaN-safe
    `ucomiss` comparisons, GPU-parallel `CALL rel32` patching), verified via
    `objdump -d -t` and live **macOS Rosetta** execution.
  - **Heterogeneous CPU+GPU overlapped fallback** (`block_hetero.ns`):
    pre-classifies oversized / unsupported blocks for immediate
    extended-capacity CPU compilation (`512` insts / `64` locals / `256` regs)
    in parallel with non-blocking async Metal `gpu_commit()`, plus a post-GPU
    rescue pass for unexpected `BST_FALLBACK` blocks.

`nsc` is shipped as part of **`ns-core`** (alongside `ns` and the runtime):
- macOS / Linux: `bin/nsc` (launcher) + `bin/.nsc` (native AOT binary)
- Windows: `bin/nsc.exe` (launcher) + `bin/.nsc.exe` (native AOT binary).

## Running scripts and projects

Run `nsc` without arguments for the same interactive REPL as `ns`.
A bare app name such as `nsc lens` resolves the installed SDK application.
The launcher passes through terminal input, arguments and exit status.
Use `nsc --help` for the command list. Project setup, lint, cleanup,
installation and platform packaging use the sibling `ns` tools.

`nsc run` and `nsc build` follow the selected entry in `ns.mod`.
For local execution the self-hosted compiler produces a standalone NSCPU
image. The runtime executes the temporary image and the launcher removes
it on exit. Passing an existing `.nsc` file skips compilation.

For a `target = "wasm"` entry, `nsc build` produces the browser bundle.
`nsc run` starts the development server at `http://localhost:9001/`.
Pass `--port 0` to choose a free port. The compiler checks the original
browser entry and generates WGSL from its typed shader functions under
`.bin/.nsc-web/`. The SDK's shared Wasm compiler and packager embed those
modules, copy the project shell and assets, and serve the result. Editing
source rebuilds with `nsc`. A failed build keeps the last working page.

CLI tools, loose scripts and tests keep the caller's working directory.
An `app` with a declared asset list or an `assets/` directory in the project
or source directory runs from the project root. This also applies to its default image under `.bin/`. An image
copied elsewhere carries no absolute source path. Run it from the directory
containing its resources.

```sh
nsc                              # interactive REPL
nsc lens                         # installed app
nsc run                          # current ns.mod, otherwise ./main.ns
nsc run --port 9002 web          # select a Web target and port
nsc run -- --verbose             # arguments for the implicit entry
nsc run --cpu script.ns a "b c"
nsc run tool -- --size 256       # named target in the nearest project
nsc run --target tool ./project
nsc check ./project              # check the default entry without running it
nsc profile ./project            # run with a report in project/.bin/ns.profile
nsc build ./project              # all targets
nsc build ./project --target tool --output .bin/tool.nsc
nsc run .bin/tool.nsc
```

Put compiler options before the input for `run` and `profile`. Arguments
after the input belong to the program, including flags. An optional `--`
separates the input from its arguments. The runtime publishes `NS_ARGC`
and `NS_ARG0`, `NS_ARG1` and so on. Ordinary runs fail on a compiler or
runtime error. Tests also fail on a nonzero `main` result.

`--cpu` and `--gpu` select the device that compiles the program. With
`--verify`, nsc checks that CPU and GPU compilation agree. Execution uses
the NSCPU runtime in all three cases. `shader_host_workgroup` runs a named
compute function on the host with 64 lanes, shared memory and barriers.
For example, run `nsc run --verify reduction_cpu` in `test/compute_parity`
to check both compilers against the same workload.

For NS Frame captures, set `NS_FRAME_MESH=1` when compiling to record
vertex positions. `NS_FRAME_DEBUG=1` also records shader steps and source
locations. In either mode, `nsc` uses the sibling SDK's `ns_shader` emitter
for instrumented Metal stages and builds the NSCPU program as usual.
Rebuild existing images with these flags before capturing them.

Projects use the target marked `default = true` or the first declared target
for `run` and `check`. An explicit entry file selects its owning target.
Generated files in `.bin/` run as loose scripts. Outside the source tree,
this also applies to helpers in `scripts/` and standalone drivers in `test/`
whose names do not end in `_test.ns`. A loose `.ns` script can import
sibling modules with `use`. Its default build
output is `.bin/<stem>.nsc` beside the script. Project builds use
`.bin/<name>.nsc` or `.bin/<target>/<output>.nsc` for named targets.
One-shot builds compile the selected sources and leave an identical
image in place. Use `--force` to replace it even when its bytes match.
Use `--session` for incremental builds that retain compiler state.

For a desktop preview of a Web app, select `--standalone`, `--cpu`,
`--gpu` or `--verify` explicitly. An output ending in `.nsc` also
selects a local image. The entry may call `view_run(canvas)` in `main`
or create one global view. When it defines `frame(f64, i32, i32)`,
the preview drives that callback with elapsed milliseconds and the
framebuffer size. An explicit `on_frame` handler takes precedence.

## Building complete projects

Run these commands from the repository root after `make nsc`.

```sh
bin/nsc build nscode/ns_vision                     # both targets
bin/nsc run --target ns_vision nscode/ns_vision
bin/nsc run --standalone --target wasm nscode/ns_vision  # desktop preview
bin/nsc run --target wasm nscode/ns_vision
bin/nsc build nscode/ns_lens -o bin/lens.nsc
bin/nsc build nscode/ns_vision --target ns_vision --gpu -o bin/vision.nsc
bin/nsc test nscode/ns_lens --gpu
bin/nsc build nscode/ns_vision --target ns_vision --manifest --verify
bin/nsc build nscode/ns_vision --target wasm
```

Select a single target when passing `-o`. Run the image with
`bin/nsc run bin/lens.nsc`. Use `--standalone` to build every target,
including browser previews, as an NSCPU v1 image. These builds can run with
`NS_EXECUTABLE=/usr/bin/false` for all projects under `nscode/` and for
the compiler itself. The `spliced` count reports emitted functions
over reachable functions in the image directory. Functions used only in
shaders need no NSCPU body. An ordinary call to a graphics entry also
links a callable host body for CPU shading tests.

`nsc test` builds each suite as an independent NSCPU image using the
standalone compiler. The test runner invokes `ns test` to execute those
images. Tests can still invoke other tools explicitly. To compile one
suite without executing it, run
`bin/nsc build nscode/ns_lens/test/editor_test.ns -o bin/editor-test.nsc`.
Use `bin/nsc test bin/editor-test.nsc` to run that image later.
For more than four suites the launcher runs a fresh nsc compiler per
image to bound memory held by the native arena. Windows runs the images
directly in sequence. On macOS or Linux, set `NS_TEST_JOBS=1` to execute
images serially during debugging. Use `--hybrid` with
`run`, `build` or `test` to opt into C checking and fallback bodies.

On macOS, `--manifest` passes the GPU-generated Metal shader bundle to
`ns build` for native targets. Pass `--force` to bypass the host build cache.
The host generates native code,
links it and packages assets according to the original manifest. For Web targets, use the default build to embed
`nsc`'s WGSL or `--manifest` to request the SDK host's entire build pipeline.

A one-shot standalone build chooses a backend automatically. On Windows
and macOS, DirectX 12 and Metal can compile without opening a window.
Cold builds below 320 KiB use the CPU. At 1 MiB and above the compiler
requests a GPU. In between it considers shader work and the distribution
of function sizes. On Linux, Vulkan still needs an application window,
so the CLI starts on the CPU. These choices do not affect rendering.
Use `--cpu` to run the Nanoscript CPU implementation or `--gpu` for GPU dispatch with
optional CPU workers. Sessions default to `--gpu`. For the stages run by nsc,
`--verify` checks CPU/GPU parity and fails when required GPU work cannot run. The GPU
dispatch-to-sync interval includes concurrent host work. It overlaps
shader indexing, so adding the stage durations overstates elapsed time.

In a terminal, `nsc build` shows the actual backend, output, work split
and stage timings on separate lines. Set `NO_COLOR=1` or `NS_COLOR=0`
to disable colour. Redirected output keeps plain key/value metrics.
Set `NS_COLOR=1` to request the coloured summary through a pipe.
Build sessions and `NSC_TIMINGS=1` keep one record per build.

`nsc build --verify` reads the application sources once and times two
complete builds in order. The serial CPU reference is the baseline.
The GPU pass runs the normal parallel host frontend and builds its own
lookup tables on the device. It compiles every function on the GPU,
including functions that a normal `--gpu` build can assign to CPU workers.
Both passes link an in-memory image. nsc compares index records, function
metadata, constants, instructions, shader dependencies, emitted shaders
and the final bytes before publishing one image. The heading includes all
verification and file I/O. Each **Overall** value covers only its own pass.

**Index** covers host tokenization, parsing, type checking, source rewriting
and packing the compiler tables. Ordinary `--cpu` and `--gpu` builds share
this parallel work. The GPU symbol and token lookup kernels run later,
during submission for code generation. The verification table reports any
remaining device startup wait separately. Use `NSC_TIMINGS=1` for individual
frontend phases and device setup times.

**Delta** is GPU time minus CPU time. **Delta %** divides that difference
by CPU time. A zero baseline gives `n/a`. Slower stages appear in red and
faster stages in green. A time change of 10% or more in either direction
makes the comparison figures bold. **Setup wait** measures only the part
of device setup that the frontend could not hide.

The **Overall** row shows **Speedup** as `(CPU time / GPU time - 1) × 100%`.
For example, a build that takes 100 ms on the CPU and 80 ms on the GPU
shows `-20.00%` under **Delta %** and `+25.00%` under **Speedup**.
A negative speedup means the GPU was slower. If either time is zero,
**Speedup** shows `n/a`. With `NSC_TIMINGS=1`, the build record includes
`cpu_*`, `gpu_*`, `delta_*`, `delta_*_pct` and `speedup_pct`.

## Building without a host compiler

```sh
bin/nsc check nscode/ns_lens
bin/nsc build nsc --standalone --verify -o bin/self.nsc
bin/nsc run --cpu scripts/check_nsc_bootstrap.ns
bin/nsc run --cpu test/nsc_cli_test.ns
bin/nsc run --cpu test/nsc_samples_test.ns
bin/nsc run --cpu test/nsc_projects_test.ns
bin/nsc run --cpu test/nsc_hlsl_test.ns
bin/nsc shaders nscode/ns_vision --target ns_vision --verify -o bin/vision.nsshdr
bin/nsc run --cpu scripts/check_nsc_metal.ns bin/vision.nsshdr
bin/nsc shaders nscode/ns_vision --target wasm --wgsl --verify -o bin/vision-wgsl
bin/nsc shaders nsc --glsl --verify -o bin/nsc-glsl
bin/nsc shaders nsc --hlsl --verify -o bin/nsc-hlsl
bin/nsc run --cpu scripts/check_nsc_spirv.ns bin/nsc-glsl bin/nsc-hlsl
bin/nsc build nscode/ns_vision/test/wasm_test.ns --verify -o bin/vision-test.nsc
NS_VISION_WGSL_OUT="$PWD/bin/vision-storm" bin/ns run bin/vision-test.nsc
NS_WEBGPU_CHROME="/Applications/Google Chrome.app/Contents/MacOS/Google Chrome" \
    bin/nsc run --cpu scripts/check_nsc_wgsl.ns bin/vision-wgsl bin/vision-storm
```

The Metal check calls the offline compiler from Xcode. On a Mac without
the Metal Toolchain component, run
`bin/nsc run --cpu scripts/check_nsc_metal.ns --device bin/vision.nsshdr`
to compile the same entries through the SDK on a Metal device.

The project test builds every `nscode` target with the host compiler disabled.
It runs the SDK shader generator from a standalone image and checks the
default `AGENTS.md` from `ns init`. Set `NS_WEBGPU_CHROME` to a Chrome
executable to enable browser readbacks. On a Vulkan-capable Wayland session,
set `NS_VULKAN_TESTS=1` to run the native compute readbacks on Linux.

The checker indexes named types, overloads and symbols. A declaration
blocked on a forward `lit` reference waits for that name. Resolving a name
requeues its dependents. The checker reports cycles and rejects runtime
initializers. The image indexer uses the same waiting queue, so chains
of forward references can span any number of passes.

Standalone builds check every application function, then follow references into SDK bodies.
The linker retains overload sets and skips unused SDK definitions before
GPU job allocation. Diagnostics refer to line numbers in the linked source.
The roots are a parameterless `main` returning `void`, `i32` or `bool` and the
global initializer. Relocation follows direct calls and callback addresses,
emits globals and FFI imports, and rejects incomplete images before writing.

Named functions can be assigned to a variable or passed to a typed
callback parameter. Typed local, inline and trailing blocks carry a
callable address and a capture environment. Changes to captured values persist across calls.
Standalone code can pass these blocks to function-typed parameters. An
`async fn` accepts up to four arguments. Its call or a worker dispatch
returns a task handle, and `await` retrieves the typed result. Nested
escaping closures remain outside this subset.

Named unions retain a member tag and payload through calls and struct
fields. Container aliases preserve shared storage. Dictionaries and sets
use `str` or `i32` keys. Iteration skips empty and deleted slots.

[The sample test](../test/nsc_samples_test.ns) builds every program in
[`sample/ns`](../sample/README.md) with the host compiler disabled. It runs
the noninteractive programs, compares the PNG from `ray_sphere.ns` with the
copy from `image_copy.ns` and checks shader generation for both windowed
programs. The windows and servers need a display or free ports to run.
Set `NSC` to the absolute path of an installed launcher to test its SDK
from the checkout.

The bootstrap check compiles the first image with native nsc and uses it
on NSCPU to compile the second. It compares the images byte for byte,
checks that both compilers emit identical HLSL and runs the same REPL
session through both. The initial native compiler build and application
packaging still use the C toolchain.

On a full GPU build, nsc packs declarations on the CPU. A GPU dispatch
then builds lookup tables for functions, structs, symbols and literals.
Each lane claims a slot with an atomic operation. A second kernel probes
token starts independently and caches token boundaries, identifier keys
and symbol and callable IDs on the device. Probes stop after 192 bytes.
Truncation, dense newline runs and uncached edits use the regular scanner.
The function parser consumes this index on the GPU without a round trip.
Same-width literal edits can keep the existing tables and update just the
affected record.

The `shaders` command emits a Metal bundle by default. Select `--wgsl`,
`--glsl` or `--hlsl` for one file per entry. Use `--gles` for the restricted
WebGL2 graphics profile with a sampled 2D texture. GPU kernels analyze dependencies.
Metal uses a count, scan and emit pass. The other backends parse only live
declarations for each entry. Up to four CPU workers lower control flow,
types and resources into private buffers. For WGSL, GPU lanes rewrite
identifiers and intrinsics, then emit packed lines across modules.
`--verify` compares the result with independent CPU analysis and emission.
The Metal validator reconstructs every entry in an NSSHDR v2 bundle,
including entries absent from the host image. It runs the Metal compiler
from `xcrun`. The other optional checks run Chrome WebGPU or compile
with glslang and check each SPIR-V module with `spirv-val`. Set `GLSLANG` and
`SPIRV_VAL` to select tools outside PATH. The Vision test exports ten complete
`ns_shader` modules for the meadow compute, grass and terrain stages.
The SDK generates the native and browser runtime shaders from `lib/shaders`
with `make sdk-shaders`. Run `bin/nsc run --cpu test/project_shaders_test.ns` to check
both projects and SDK sources for embedded backend shaders.

### Windows shader compilation

The Windows SDK build checks the compiler's compute shaders with both
FXC (SM 5.1) and DXC (SM 6.0) at `/O3`. In a Windows developer shell
with both tools on `PATH`, run `nsc run --cpu scripts/check_nsc_hlsl.ns bin/nsc-hlsl`
to check a directory of exported stages. Set `FXC` and `DXC` for custom
compiler paths. `NS_HLSL_TESTS=1 bin/nsc run --cpu test/nsc_hlsl_test.ns` also compares
the native and self-hosted emitters.

Both optimizers inline helper functions. A large graph with many branches
can exhaust compiler resources even on a tiny dispatch. For one-dimensional
scalar kernels with at least 256 reachable branches or loops, `ns_shader`
can preserve calls and short-circuit branches in a constant instruction
table. A thread executes the steps in a loop with a switch specialized
to the operations in that kernel. A comparison used as a branch consumes
its jump in the same step. For scalar stacks of 64 to 1024 words, the
eight threads in a group each use a disjoint slice of shared memory.
Kernels with local arrays keep private stacks. The instruction table
fits in 4096 `uint4` constants. Smaller
kernels, graphics stages, unsupported operations and programs above the
table limit use ordinary structured HLSL.

The Windows SDK includes an optional `bin/.nsc.exe.dx12` beside the
compiler. The build uses `ns --shader` and FXC to precompile the index,
lexer, function compiler and shader analysis kernels. The scan, Metal and WGSL
emission kernels are loaded only for builds that need them. The compact
instruction table is uploaded once and reused as a constant buffer.
The runtime checks the entry point, generated source and payload before
using a record. Missing or stale records fall back to ordinary shader
compilation. Driver pipeline caches are local to the adapter and root
signature.

Set `NS_GPU_SHADER_PERF=1` to inspect setup, cache activity and device
times for the first 16 dispatches per DirectX command list. When GPU
timestamps are available, the runtime reads them at the existing fence.
Look for `nsc symbol index`, `nsc token lookup` and `nsc ncpu compile`.
The build report's `to sync` measures elapsed time on the host through
the fence, including staged copies and any overlapping CPU work.
The subsequent host reads appear as `readback` with `NSC_TIMINGS=1`.

For ordinary full builds, run the Nanoscript benchmark from the project
directory. Set the paths and target name to match the local installation.

```text
C:\ns\bin\ns.exe run --cpu C:\ns\bin\bench_nsc_windows.ns -Target native -Repeats 7
```

The script reports the first CPU and GPU runs separately. It then
alternates the starting backend and reports medians of nsc's build times.
Each process writes a temporary image. The script checks every image
against the first CPU result and runs `--verify` last.

### Standalone shader linking

Standalone images can embed all four shader languages. For a named
shader, `shader_transpile` and `shader_transpile_stage` reserve literal
slots before function compilation. The linker fills them after shader
emission. Literal targets use one slot. An unchanged local initialized
directly from `gpu_shader_target()` uses the SDK's shader language, as do
`gpu_shader_graphics` and `gpu_shader_compute`. The desktop targets use
MSL on macOS, GLSL on Linux and HLSL on Windows. Other variable targets
get a runtime selector and all four variants.
They share one dependency analysis across the four backends.
If all the requested slots use portable shader languages, the standalone
linker skips Metal emission and keeps the reachable function spans for
incremental invalidation.
Use a literal `"gles"` target for WebGL2. This profile is selected explicitly
and excluded from the four-way runtime selector. `shader_entry` returns
`main` for both GLSL profiles and the function name otherwise.

## Incremental GPU sessions

```sh
bin/nsc build nscode/ns_lens --session -o bin/lens.nsc
```

The first build starts immediately. Wait for `nsc ready status=0`, edit
files and send a blank line on stdin to request a rebuild. A status of 1
reports failure and invalidates the generation. Send EOF to close. The
session serves one GPU bytecode target. The compiler tracks source spans
that survive SDK filtering, closure lifting and shader linking. A same-width
decimal edit in one such function can reuse semantic results. WGSL uses
its own scratch buffer to preserve the device copy of the linked source.
Edits to lifted code or to the set of shader slots require fresh checking.
The launcher starts a fresh worker on the next request if resident
memory exceeds 512 MiB. This bounds accumulation of pinned runtime slabs
across builds. That request pays full startup and compilation costs.

- Identical source membership, file contents and SDK declarations skip
  compilation. A missing or modified output is restored from the last image.
- Body edits retain per-function GPU slots, including across changes to
  size ordering. Changed source lines invalidate affected functions.
  Signature, SDK, shared string pool or global edits and slot overflow
  trigger a full dispatch.
- For a same-width decimal edit in a previously replaced function, nsc
  updates the packed source and literal record in place. When the function
  is outside the shader dependency graph and instructions and metadata
  match, only that lane is read back and its numeric payloads are updated.
  The log reports `readback=lane`. Host-only literal edits can reuse
  the embedded shader strings even when the image directory must be
  regenerated. A changed shader dependency regenerates the bundle and
  all required language variants.

## Checking function sizes and scope access

On macOS and Linux, `make test` includes `make check-nsc-functions`.
It checks Lens and both Vision targets on the CPU. Use the
standalone script to inspect a GPU build or to export measurements.

```sh
bin/nsc run --cpu scripts/nsc_function_stats.ns --check nscode/ns_vision:ns_vision nscode/ns_vision:wasm nscode/ns_lens
bin/nsc run --cpu scripts/nsc_function_stats.ns --cpu --json nsc
NSC_FUNCTION_STATS=1 bin/nsc build nscode/ns_lens --gpu -o bin/lens.nsc
```

The report covers application functions, including generated helpers and
unreachable bodies, before relocation. It excludes the SDK. The review
limits are 4,096 bytes of linked body text, 256 static NSCPU instructions
and 48 direct global loads plus stores. `--check` fails when a function
reaches any limit. The script reports body bytes even for shader-only
functions and omits missing host code from instruction statistics.
Global counts omit indirect accesses through arrays and references.
Use device timings to measure actual shader execution.

Compare p95 and maxima across changes. Keep branches and scratch use
similar within a GPU batch, move frame-invariant math out of pixel loops,
and give each worker its own write range. Preserve value semantics when
passing small records. Use references for intentional shared updates.

## Measuring complete builds

```sh
NSC_AUTO=1 NSC_TIMINGS=1 REPEATS=9 bin/nsc run --cpu scripts/bench_nsc.ns \
    nscode/ns_vision:ns_vision nscode/ns_lens nsc
NSC_STANDALONE=0 bin/nsc run --cpu scripts/bench_nsc.ns nsc  # optional hybrid comparison
REPEATS=7 bin/nsc run --cpu scripts/bench_nsc.ns --session nscode/ns_vision nscode/ns_lens nsc
```

The resident benchmark copies each project into a private directory. It
sends each rebuild request through a FIFO and checks for the compiler's
ready line at 1 ms intervals. The measured time includes that polling delay.

The full benchmark starts a new process with the output removed for each
run. It warms each mode once and rotates the starting tool each round.
It compares `ns build --cpu --force` with standalone `nsc build --gpu`,
`--cpu` and optionally automatic selection (`NSC_AUTO=1`). Set `NSC_BENCH_C`
to the absolute path of a reference `ns` binary. `OLD_NSC` adds a previous
launcher as a separate series. Each line of JSON includes samples, medians
and C/nsc ratios. A ratio above one means nsc finished sooner.

Both benchmarks disable the external compiler for standalone nsc. Each
timed nsc image must equal an untimed `--verify` image byte for byte.
The C backend generates different code. The benchmark checks the NSCPU
header and the test suites check execution. `NSC_TIMINGS=1` reports five
intervals per nsc mode from linking to the atomic write. The frontend
breakdown covers lexing, parsing, checking and lowering. A wait for
device setup after checking falls under packing. Process startup and
shutdown are included only in end-to-end wall time.

### Scheduling full builds

The one-shot policy counts application bytes before SDK expansion. With
a cold device it picks CPU below 320 KiB and GPU from 1 MiB. In between,
the import scan estimates function sizes. Shader work favors GPU. A host
with at least 400 KiB, 256 functions and half its functions in one size
bucket also uses GPU. An initialized device can be reused immediately.

* Linking filters imports in parallel from eight files and 64 KiB. The
  frontend uses up to four lanes for medium inputs and up to eight for
  large inputs, bounded by available CPUs. It tokenizes newline-aligned
  pieces and merges offsets and line numbers. A token crossing a split
  triggers a serial scan. From 16,384 tokens it can parse independent
  declarations into disjoint regions of the AST. A failed split retries
  serially.
* At 128 or more initial bodies the checker uses a private symbol stack
  per lane. It merges SDK references in source order, checking subsequent
  large waves in parallel. Workers defer new types and diagnostics to
  the serial checker. A concurrent scan records body boundaries and decodes
  numeric literals. Workers find possible rewrite sites, then one ordered
  pass prunes SDK bodies, lifts closures and links shaders. Only unchanged
  spans reuse literal payloads. Rewritten bodies get a fresh scan and
  strings receive their IDs in linked source order.
* Full GPU dispatch spreads the largest functions across 32-lane groups.
  Both `--verify` passes use this order so that function metadata and
  buffer offsets match. A session uses it for the initial build, then
  reuses the existing lanes for edits that fit their reserved space.
* One-shot standalone GPU builds with at least 256 functions can assign
  the largest size buckets down to 512 bytes to CPU workers. This suffix
  is limited to one third of jobs and three quarters of body bytes.
  The GPU spreads the remaining jobs across groups. CPU-only builds keep
  adjacent size ranks together so the four workers take turns compiling
  large functions. GPU setup and shader indexing overlap other work.
* The CPU reads UTF-8 bytes directly. During the allocation and reference
  scan, each worker stores token bounds and newline counts in its own
  source range. A short expression can end inside a recorded token. Such
  slices and oversized records use the bounded scanner. The serial CPU
  pass in `--verify` bypasses the cache.
* Standalone builds record relocations while tracing reachable functions,
  then assemble disjoint records in directory order. Sessions keep
  unmodified code for later edits. The CPU pass of `--verify` uses the
  serial frontend and scans the linked source again. Both passes compile
  every function and re-derive relocations.

### Measurements on Apple M3

These are medians in milliseconds over 9 full builds per mode. Both
compilers receive the same sources, including the new nsc sources for
self-compilation. The C reference is commit `b3bc57a` with its release
flags (`-Os`). A second run uses `-O3` on the same C sources. The table
includes startup and the complete NSCPU image write. It excludes the
first Metal pipeline warm-up, native linking and WebAssembly packaging.

| Project | C | nsc CPU | nsc GPU | Auto | Selected | C/auto | C (-O3) | Auto (rerun) | C (-O3)/auto |
| --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| Vision | 434.54 | 146.15 | 131.07 | 134.16 | GPU | 3.24× | 389.33 | 133.14 | 2.92× |
| Lens | 224.93 | 80.84 | 94.94 | 81.99 | CPU | 2.74× | 187.97 | 80.31 | 2.34× |
| nsc | 906.73 | 290.38 | 180.75 | 182.94 | GPU | 4.96× | 813.56 | 179.30 | 4.54× |

Automatic selection keeps Lens on the CPU. Its host code does enough
work in parallel to make device startup expensive relative to the savings.
Shader compilation and larger batches favor GPU dispatch for Vision and
nsc. Stage medians below come from the first automatic series with
`NSC_TIMINGS=1`. The frontend column includes the four phases shown
separately below it. Process launch and exit fall outside the stages.

| Project | Link | Frontend | Pack | Code and shaders | Image |
| --- | ---: | ---: | ---: | ---: | ---: |
| Vision | 4.14 | 29.95 | 18.22 | 61.95 | 8.82 |
| Lens | 4.65 | 26.65 | 13.40 | 19.38 | 7.69 |
| nsc | 6.12 | 61.59 | 17.89 | 70.58 | 15.70 |

| Project | Lex | Parse | Check | Lower | Linked bodies | Metal entries | Image bytes |
| --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| Vision | 5.55 | 6.14 | 13.81 | 4.48 | 657/657 | 37 | 667,874 |
| Lens | 6 | 6.29 | 9.99 | 4.16 | 1382/1382 | 0 | 617,383 |
| nsc | 13.40 | 15.47 | 23.72 | 9.21 | 1045/1045 | 20 | 1,503,391 |

The nsc row times the native nsc executable compiling the full nsc
source tree. Running that emitted image on NSCPU to compile itself again
took 1275.93 ms (median of 5 runs). The second image matched the first
byte for byte. The two host execution modes have different costs.

### Incremental measurements

The session benchmark alternates a same-width numeric edit in one
function. It compares each image with a fresh `--verify` build. The
session time includes IPC and the output write. C uses the same `-Os`
binary with its normal cache. Both no-op columns measure an immediate
repeat. These are medians in milliseconds over 7 runs after warm-up.

| Project | C edit | GPU session edit | C no-op | GPU session no-op |
| --- | ---: | ---: | ---: | ---: |
| Vision | 435 | 17.95 | 2.83 | 1.46 |
| Lens | 224.74 | 11.30 | 2.94 | 1.74 |
| nsc | 931.90 | 20.81 | 2.93 | 2.09 |

Each measured edit dispatches one function and reuses the shader
bundle. Edits that change types, shaders or function slots can require
more work.

### Application function budgets

The same compiler measured the application sources at `b3bc57a` and
after the refactor. CPU and GPU builds agreed on all rows. Each pair
below shows p95 and the maximum. Global accesses count direct NSCPU
loads and stores combined. The final column counts distinct functions
that reached one or more review limits.

| Project | Functions | Bytes | Instructions | Global accesses | To review |
| --- | ---: | ---: | ---: | ---: | ---: |
| Vision before | 504 | 2361 / 6710 | 184 / 508 | 28 / 151 | 17 |
| Vision after | 576 | 1819 / 3740 | 142 / 251 | 21 / 44 | 0 |
| Lens before | 1314 | 1774 / 17479 | 128 / 909 | 24 / 140 | 18 |
| Lens after | 1398 | 1616 / 3810 | 119 / 253 | 21 / 44 | 0 |
| Vision Web before | 501 | 2258 / 7044 | 163 / 504 | 32 / 152 | 19 |
| Vision Web after | 548 | 1585 / 3376 | 127 / 244 | 25 / 46 | 0 |

## Design: GPU-friendly compilation pipeline

```
Source UTF-8
  └─ CPU thin indexer (`block_index.ns`): pack UTF-8, parse top-level `lit`/`enum`
     into `const_table` (slot 10), flat scalar `struct` defs into `struct_table`
     (slot 11), parse `f32`/flattened-struct fn signatures (`fn_table[+3]`),
     O(N) 256-bucket counting sort → lane dispatch permutation (`meta[3]`)
  └─ Optional heterogeneous overlap (`block_hetero.ns`): preempt oversized/unsupported
     blocks to extended CPU while GPU runs async `gpu_commit()` + rescue unexpected fallbacks
  └─ GPU Pass 1: `cs_compile_block`   (parse + SROA + shunting-yard + i32/f32 fold)
  └─ GPU Pass 2: `cs_optimize_block`  (algebraic/f32 fold + liveness DCE + remap)
  └─ GPU Pass 3: `cs_count_nsc` | `cs_count_aarch64` | `cs_count_wasm` | `cs_count_x86_64`
  └─ GPU Pass 4: `cs_scan_local` → `cs_scan_chunks` → `cs_scan_add` (prefix sum)
  └─ GPU Pass 5: `cs_emit_nsc` | `cs_emit_aarch64` | `cs_emit_wasm` | `cs_emit_x86_64`
  └─ CPU thin packager (`block_emit.ns`, `block_emit_x64.ns`):
     `.nsc`, Mach-O arm64 `.o` (+ clang), `.wasm`, ELF64 x86_64 `.o`, Mach-O x86_64 `.o` (+ clang)
```

The block compiler’s **13** compute shaders transpile to **MSL, GLSL, HLSL, and WGSL**
(`52/52` target checks) and are folded into compile-time shader source constants
during native AOT builds (`make nsc`).

Functions that use unsupported constructs (strings, `f64`, nested/array structs,
`>8`-field structs, struct returns, closures, bracket indexing) or exceed
scratch capacity (`BIR_MAX_INSTS = 128`, `BIR_MAX_LOCALS = 32`) cleanly record
`BST_FALLBACK` in their header so the host compiler or `block_hetero.ns`
extended-capacity CPU path handles them.

## Iteration 4: GPU vs CPU benchmark (Apple Silicon, Metal)

These historical measurements used the native AOT binary with five
alternating CPU and Metal GPU passes. Each run checked parity for headers,
IR, scan offsets, metadata and emitted code.

### Function-block compile + optimize

| workload | blocks | stmts | cpu ms | gpu kernel ms | gpu e2e ms | kernel speedup | e2e speedup | gpu K blocks/s | folded | dce | fb | parity |
| --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | :---: |
| short-64 | 64 | 8 | 1.91 | 0.81 | 0.93 | 2.35x | 2.06x | 78.82 | 192 | 64 | 0 | PASS |
| short-512 | 512 | 8 | 15.12 | 0.75 | 0.80 | 20.11x | 18.83x | 680.85 | 1536 | 512 | 0 | PASS |
| short-4096 | 4096 | 8 | 121.81 | 1.14 | 1.44 | 107.23x | 84.35x | 3605.63 | 12288 | 4096 | 0 | PASS |
| short-16384 | 16384 | 8 | 488.68 | 1.66 | 2.92 | 294.39x | 167.53x | 9869.88 | 49152 | 16384 | 0 | PASS |
| shape-4096x8 | 4096 | 8 | 121.84 | 0.91 | 1.69 | 134.48x | 72.22x | 4520.97 | 12288 | 4096 | 0 | PASS |
| shape-512x64 | 512 | 64 | 28.79 | 2.27 | 2.19 | 12.68x | 13.13x | 225.55 | 0 | 0 | 512 | PASS |
| mixed-2048 | 2048 | 8 | 62.89 | 2.27 | 2.36 | 27.75x | 26.65x | 903.80 | 5952 | 1984 | 64 | PASS |

### Size-bucketing divergence comparison (`mixed-2048`)

| mode | blocks | gpu kernel ms | gpu e2e ms | gpu K blocks/s | parity |
| --- | ---: | ---: | ---: | ---: | :---: |
| mixed-unsorted | 2048 | 1.90 | 2.41 | 1076.76 | PASS |
| mixed-bucketed | 2048 | 1.67 | 2.20 | 1224.15 | PASS |

### End-to-end GPU codegen (`compile + opt + count + scan + emit`)

| target-workload | blocks | cpu ms | gpu kernel ms | gpu e2e ms | kernel speedup | e2e speedup | gpu K blocks/s | total words | parity |
| --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | :---: |
| nsc-512 | 512 | 16.93 | 0.88 | 1.78 | 19.22x | 9.54x | 581.16 | 31744 | PASS |
| nsc-16384 | 16384 | 544.76 | 1.54 | 3.29 | 354.20x | 165.68x | 10652.80 | 1015808 | PASS |
| a64-512 | 512 | 17.07 | 0.92 | 1.76 | 18.65x | 9.68x | 559.56 | 48128 | PASS |
| a64-16384 | 16384 | 551.01 | 2.45 | 3.79 | 224.81x | 145.46x | 6684.62 | 1540096 | PASS |
| wasm-512 | 512 | 19.58 | 0.97 | 1.75 | 20.10x | 11.18x | 525.67 | 28160 | PASS |
| wasm-16384 | 16384 | 641.23 | 1.81 | 3.49 | 354.86x | 183.52x | 9066.96 | 901120 | PASS |
| x64-512 | 512 | 19.25 | 0.98 | 1.89 | 19.71x | 10.20x | 524.05 | 55808 | PASS |
| x64-16384 | 16384 | 627.79 | 1.65 | 3.88 | 380.94x | 161.76x | 9941.75 | 1785856 | PASS |
| f32-nsc-2048 | 2048 | 27.47 | 0.59 | 1.38 | 46.88x | 19.86x | 3494.88 | 40960 | PASS |
| f32-a64-2048 | 2048 | 27.90 | 0.47 | 1.29 | 59.12x | 21.68x | 4338.98 | 75776 | PASS |
| f32-wasm-2048 | 2048 | 34.51 | 0.48 | 1.39 | 71.90x | 24.85x | 4266.67 | 43008 | PASS |
| f32-x64-2048 | 2048 | 31.93 | 0.88 | 1.89 | 36.28x | 16.87x | 2327.27 | 90112 | PASS |
| sroa-a64-1024 | 1024 | 19.04 | 0.54 | 1.51 | 35.38x | 12.60x | 1903.35 | 54272 | PASS |
| sroa-wasm-1024 | 1024 | 22.93 | 0.57 | 1.39 | 40.09x | 16.50x | 1790.21 | 32768 | PASS |
| sroa-x64-1024 | 1024 | 22.32 | 0.67 | 1.53 | 33.56x | 14.56x | 1539.85 | 70656 | PASS |

### Heterogeneous CPU+GPU overlapped fallback

| workload | blocks | ok | gpu | preempt | rescue | cpu-only ms | submit ms | overlap ms | wait ms | total ms | speedup | status |
| --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | :---: |
| hetero-1024 | 1024 | 1024 | 1008 | 16 | 0 | 57.01 | 0.05 | 3.42 | 0.03 | 27.29 | 2.09x | PASS |

At `16384` functions, the full GPU pipeline reaches:
- **`.nsc`**: **354.20× kernel speedup** (**165.68× e2e**, `10.65M blocks/s`, `1.02M` words)
- **AArch64**: **224.81× kernel speedup** (**145.46× e2e**, `6.68M blocks/s`, `1.54M` words)
- **WebAssembly**: **354.86× kernel speedup** (**183.52× e2e**, `9.07M blocks/s`, `901K` bytes)
- **x86_64**: **380.94× kernel speedup** (**161.76× e2e**, `9.94M blocks/s`, `1.79M` words)
- **SROA (`1024` blocks)**: **33–40× kernel speedup** across AArch64 / Wasm / x86_64
- **Hetero (`1024` blocks)**: **1024/1024 `BST_OK`**, GPU finished inside the `3.42 ms` CPU overlap window (`wait = 0.03 ms`)

## Running and testing

```sh
# build host + native nsc binary (from repo root)
make bin/ns std nsc

# CLI
bin/nsc
bin/nsc --help
bin/nsc check file.ns
bin/nsc run file.ns
bin/nsc build file.ns -o out.nsc --verify
bin/nsc --cpu-dis out.nsc
bin/nsc run sample/wasm

# tests & lint
bin/nsc test nsc/ --gpu                              # standalone test images
bin/ns test nsc/                                     # run the host test harness
bin/ns lint nsc/                                     # check compiler sources
bin/ns check --target native nsc/                    # verify native AOT compatibility
```

## Layout

```
nsc/
  ns.mod                    v2 cli manifest (name = nsc, entry = main.ns)
  main.ns                   compiler and SDK command dispatch
  cli.ns                    run, profile, build, check, shaders and test options
  project.ns                manifest loading, source linking, build scheduling and tests
  semantic.ns               parallel frontend, SDK pruning and global initializer groups
  frontend_workers.ns       bounded worker counts and joins for frontend passes
  ncpu_*.ns                 NSCPU image generation, lookup tables, CPU and GPU lanes
  incremental.ns            resident build sessions and patching
  shader_*.ns               dependency graph, MSL, GLSL and HLSL, bundling and linking
  wgsl*.ns                  WebGPU emission and GPU text processing
  function_stats.ns         per-function body, instruction and global access counts
  bench.ns                  CPU vs GPU compile, bucketing, codegen, f32, SROA & hetero benchmarks + parity
  block_ir.ns               Block IR (i32 + f32), buffer slots 0..11, scan/codegen/struct layouts, ns_cpu opcodes
  block_index.ns            UTF-8 packer, lit/enum const table, flat struct table, signatures, O(N) bucketing
  block_kernel.ns           GPU compute shaders (cs_compile_block with SROA, cs_optimize_block)
  block_codegen_kernel.ns   GPU scan + .nsc + AArch64 (AAPCS64) Count/Emit compute shaders
  block_wasm_kernel.ns      GPU WebAssembly 1.0 Count/Emit compute shaders
  block_x64_kernel.ns       GPU x86_64 System V AMD64 Count/Emit compute shaders
  block_cpu.ns              exact CPU reference mirror of block_kernel.ns
  block_codegen_cpu.ns      exact CPU reference mirror of block_codegen_kernel.ns
  block_wasm_cpu.ns         exact CPU reference mirror of block_wasm_kernel.ns
  block_x64_cpu.ns          exact CPU reference mirror of block_x64_kernel.ns
  block_gpu.ns              headless Metal/DX12/Vulkan/WebGPU 13-shader runtime + async submit/finish
  block_emit.ns             thin binary packagers (.nsc v1, Mach-O arm64 .o + clang, .wasm)
  block_emit_x64.ns         thin x86_64 packagers (ELF64 .o, Mach-O x86_64 .o + clang -arch x86_64)
  block_hetero.ns           heterogeneous CPU+GPU overlapped fallback + extended-capacity CPU compiler
  block_vm.ns               compact register bytecode VM (i32 + f32)
  lexer.ns                  Stage 1: tokenizer
  parser.ns                 Stage 2: Pratt + recursive-descent parser
  checker.ns                Stage 3: multi-pass type checker
  interp.ns                 Stage 4: tree-walking interpreter
  harness.ns                soft-assert unit-test harness
  test/
    frontend_test.ns        serial and parallel frontend parity
    ncpu_compiler_test.ns   CPU and GPU NSCPU code generation
    shader_compiler_test.ns shader analysis and Metal emission
    project_test.ns         standalone, hybrid, session and shader tests
    lexer_test.ns           140 assertions
    parser_test.ns          123 assertions
    checker_test.ns         52 assertions
    interp_test.ns          30 assertions
    block_compiler_test.ns  123 assertions (13x4 shaders, bucketing, multi-chunk .nsc/a64/wasm, f32+lit+enum, SROA+x64 Rosetta e2e)
    sroa_test.ns            63 assertions (flat struct SROA, value-copy, DCE, GPU parity, .nsc/a64/wasm e2e)
    x64_test.ns             30 assertions (4-target shaders, >6 int fallback, 150-fn parity, ELF64 objdump, Rosetta e2e)
    hetero_test.ns          221 assertions (pre-classifier, oversized CPU overlap, rescue, cross-calls, telemetry)
```
