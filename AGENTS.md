# AGENTS.md

## Repository-wide tooling

- Never introduce Node.js or npm dependencies anywhere in this repository,
  including development tools, CI, SDKs, websites, samples and tests. Do
  not invoke `node`, `npm` or `npx`, install npm packages, or add
  `package.json`, npm lockfiles or `node_modules`.
- Write all build, packaging, release, deployment, test and benchmark
  scripts in Nanoscript (`.ns`). Prefer `nsc build`, `nsc run` and `nsc test`
  for internal tools, builds and tests. Keep `ns` as the reference implementation
  for compiler parity tests and regression diagnosis. Use it for bootstrapping,
  explicit host coverage and steps that `nsc` does not support. Keep the
  repository's Wasm build flow. Keep browser-specific JavaScript in the browser and
  drive browser tests from Nanoscript. Only the initial SDK download
  entry points (`scripts/install.sh`, `scripts/install.ps1` and
  `scripts/install.bat`) may use the platform shell to fetch, verify and
  unpack the core SDK. Run installation logic in `scripts/install.ns`.
- Use NS for container provisioning too. Keep the Windows builder on
  `scripts/release/msvc_setup.ns` and `lib/msvc.ns`. Do not download or
  invoke Python installers or shell wrappers for the Microsoft tools.
- Run headless X11 tests through `lib/xvfb.ns`. Manage Xvfb and its
  per-test authorization directly. Do not use shell launchers for X11
  or Wine, or depend on a shell to compile keyboard maps.
- When changing these workflows, verify that the affected commands run
  without Node.js or npm on `PATH`.

## Language design

- Keep Nanoscript small, explicitly typed, and gpu-oriented for
  high-performance program development: pair simple, low-nesting data
  structures with a compiler and shader transpiler that maximize GPU
  performance. Prefer plain structs, flat arrays, concrete types, and small
  functions; avoid deep nesting and reserve `any` for dynamic or FFI
  boundaries where a concrete type cannot describe the value.
- Preserve value semantics. Copying a plain value creates an independent
  copy. References and reference-backed containers share storage.
- Keep `lit` strictly compile-time and immutable. Reject initialisers that
  require runtime evaluation.
- Keep the interpreter language-only. Write reusable logic in `.ns` modules
  and expose platform services through dynamically loaded libraries. Keep
  `lib/<module>.ns` declarations consistent with the native FFI ABI.
- Write all graphics and compute shaders as typed Nanoscript functions.
  Generate target code through `ns_shader` in every project, sample and SDK
  component, including native and browser renderers. Never embed, concatenate,
  load or maintain handwritten WGSL, MSL, GLSL, HLSL or other backend shader
  source. Extend the shared shader API and transpiler when a feature is
  missing. Regenerate outputs from `.ns` and verify each affected backend.
- Keep the AST interpreter (`src/ns_vm_*.c`) permanently and never propose
  removing it. It is the author's first hand-written interpreter, kept for
  its commemorative value regardless of performance or newer runtimes.

## Coding style

- Follow nearby `.ns` syntax. Use only constructs supported by the parser.
  End statements with a newline and leave a trailing binary operator when
  continuing an expression on the next line.
- Use `snake_case` for identifiers and filenames. `SCREAMING_SNAKE_CASE` is
  also valid for `lit` constants. Preserve external FFI symbol names and
  respect project-specific `[lint]` settings.
- Use `lit` for compile-time constants and `let` for runtime or mutable values.
- Give each function one job. Keep bodies that run in the same GPU batch
  similar in work, including branch depth, loop bounds and temporary storage.
  A useful starting range for a substantial helper is 0.5–1.5 KiB or about
  32–128 NSCPU instructions. Leave simple accessors small. Split at real
  boundaries such as input, layout and emission. Avoid padding, artificial
  call chains and extra passes just to equalize sizes.
- Keep types and buffers close to their owner. Read shared inputs once per
  batch. Pass scalars or small values to helpers and narrow `ref` parameters
  to the fields they need to update. Give parallel workers disjoint output
  ranges and private scratch. Merge in source order when order matters.
  A local alias of an array still shares storage. Account for writes through
  that alias during review.
- For Lens and both Vision targets, run `make check-nsc-functions`
  after changing app sources. Review and split functions reaching 4 KiB of
  linked body text, 256 NSCPU instructions or 48 direct global loads and
  stores combined.
  Compare p95 and the largest bodies with the previous build. These are
  project review thresholds. Shader-only code needs separate GPU timings
  because an NSCPU instruction count cannot measure device work.
- Run `ns lint` on changed Nanoscript sources. Use `ns lint_fix` for
  mechanical fixes.

## Release audio

- Prefer AAC-LC in an M4A container (`.m4a`) for music and sound effects
  when the target supports it. Encode from the lossless master when
  available. Check packaged size, playback quality, loop boundaries and
  cue timing on the target. Serve M4A as `audio/mp4` on the web.

## Release textures

- Prefer GPU block compression for packaged textures. Keep PNG, JPG, JPEG
  and atlas source planes in the authoring tree. Use `[cook.package]` for
  build-only inputs and explicit exceptions such as CPU-read or bit-exact
  data. Validate outputs before stripping staged copies. Preserve source
  assets and the development loading path.
- Select a format the target supports, typically ASTC on mobile and Apple
  silicon or BC on desktop. For WebGPU targeting both, build matching BC
  and ASTC variants and load one by adapter capabilities. Verify lazy loads
  and the fallback on devices without either feature. See
  [texture cooking](doc/texture_cook.md).

## UI style

- For GUI work, read the guide matching the application. Use
  [ns_style_dark](doc/ns_style_dark.md) for compact parameter panels and
  [ns_style_high_contrast](doc/ns_style_high_contrast.md) for high-contrast
  monochrome interfaces. Skip both guides for non-UI work.

## Performance

- Keep small, branch-heavy work on the CPU when launch and transfer costs
  dominate. Batch independent, regular work on the GPU, keep reusable data
  resident and overlap unrelated host work with it. Move frame-uniform math
  out of per-pixel loops. Measure full builds and resident edits separately,
  check CPU/GPU output parity and time the resulting application.
- `ns_vision` requires a baseline frame rate of at least 90 FPS across all
  scenes and view angles; see [nscode/ns_vision/AGENTS.md](nscode/ns_vision/AGENTS.md)
  for shader and rendering budgets.
