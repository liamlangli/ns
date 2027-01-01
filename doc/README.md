# Nanoscript Documentation

## Design Goal

Nanoscript is built for high-performance program development by pairing
simple, low-nesting data structures with a compiler and shader transpiler
designed to unlock full GPU performance:

- **Simple, low-nesting data structures.** Explicit concrete types (no
  generics), plain value structs, and flat arrays keep memory layouts
  predictable and avoid deep nesting or indirection across CPU and GPU
  memory.
- **GPU-first shader transpiler.** Ordinary Nanoscript functions transpile
  directly to MSL, GLSL, HLSL, and WGSL (AOT-folded at build time or at
  runtime) over a memory-addressed, bindless `gpu` surface; see
  [gpu.md](gpu.md).
- **High-throughput compiler and runtimes.** Native AOT (AArch64/AMD64),
  WebAssembly, the `ns_cpu` register bytecode interpreter (`ns run --cpu`,
  `.nsc` images for platforms without JIT and for hot updates; see
  [cpu.md](cpu.md)), and GPU-parallel compilation (`nsc` function-block
  compiler; see [nsc](../nsc/README.md)).
- **Small, direct syntax.** Minimal keywords and short, cohesive function
  blocks that compile cleanly and in parallel on both CPU and GPU.

## Documentation

### Build & Tooling

- [build.md](build.md) — Building from source (macOS, Linux, Windows MSVC) and publishing releases
- [nsm.md](nsm.md) — `ns.mod` project manifest and CLI build/run/project workflows
- [lint.md](lint.md) — `ns lint` and `ns lint_fix` rules and configuration
- [ns_style_dark.md](ns_style_dark.md) — Compact dark parameter panels and controls
- [ns_style_high_contrast.md](ns_style_high_contrast.md) — High-contrast monochrome GUI style
- [profile.md](profile.md) — Whole-run CLI profiling
- [texture_cook.md](texture_cook.md) — Platform-specific GPU texture compression and size limits in `ns.mod`

### Language

- [token.md](token.md) — Keywords, UTF-8 source/strings, and numeric literal suffixes
- [operators.md](operators.md) — Expression operators and precedence
- [lit.md](lit.md) — Compile-time `lit` constants
- [enum.md](enum.md) — Nominal `enum` types
- [union.md](union.md) — Union types
- [container.md](container.md) — Arrays, dicts, and sets
- [ref.md](ref.md) — Reference bindings and semantics
- [block.md](block.md) — Block (closure) expressions
- [async_and_task.md](async_and_task.md) — `async`/`await`, cooperative tasks, and GPU compute dispatch

### Compiler & Targets

- [ssa.md](ssa.md) — SSA IR and native backend lowering
- [memory.md](memory.md) — Two-tier linear memory, escape analysis, and value promotion (no GC/RC)
- [cpu.md](cpu.md) — `ns_cpu` register bytecode interpreter and `.nsc` format
- [wasm.md](wasm.md) — WebAssembly browser target and `ns-wasm.js` runtime
- [native_string_table.md](native_string_table.md) — Native object string table invariants
- [native_startup.md](native_startup.md) — Apple Silicon app startup, incremental builds and profiling
- [nsc](../nsc/README.md) — Self-hosted GPU-accelerated function-block compiler (`nsc`)

### Standard Modules

- [gpu.md](gpu.md) — GPU rendering and compute module
- [hands.md](hands.md) — Hand skeleton input (`use view`)
- [audio.md](audio.md) — Audio playback module
- [net.md](net.md) — Networking (`net` and `http`)
- [net_mesh.md](net_mesh.md) — Full mesh multiplayer and the shared [ns_relay service](../nscode/ns_relay/README.md)
- [compress.md](compress.md) — Compression module (`zlib`)
