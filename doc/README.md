# Nano Script Documentation

## Design Goal

- Minimal syntax and keywords for ease of learning and use.
- Supports both interpretation and compilation, plus a register bytecode
  interpreter (`ns run --cpu`, `.nsc` images) for platforms without JIT and for
  hot updates; see [cpu.md](cpu.md).
- Utilizes an explicit type system, avoiding generic types.
- Follows a data-oriented programming approach.

## Documentation

### Build & Tooling

- [build.md](build.md) — Building from source (macOS, Linux, Windows MSVC) and publishing releases
- [nsm.md](nsm.md) — `ns.mod` project manifest and CLI build/run/project workflows
- [lint.md](lint.md) — `ns lint` and `ns lint_fix` rules and configuration
- [profile.md](profile.md) — Whole-run, live, and device profiling
- [patch.md](patch.md) — OTA patching (`ns patch`, `.nsapp`, `.nsbundle`)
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
- [cpu.md](cpu.md) — `ns_cpu` register bytecode interpreter and `.nsc` format
- [wasm.md](wasm.md) — WebAssembly browser target and `ns-wasm.js` runtime
- [native_string_table.md](native_string_table.md) — Native object string table invariants
- [compiler_gpu.md](compiler_gpu.md) — Optional Metal GPU-assisted SSA last-use analysis
- [nsc](../nsc/README.md) — Self-hosted GPU-accelerated function-block compiler (`nsc`)

### Standard Modules

- [gpu.md](gpu.md) — GPU rendering and compute module
- [hands.md](hands.md) — Hand skeleton input (`use view`)
- [audio.md](audio.md) — Audio playback module
- [sono.md](sono.md) — Offline music and SFX synthesizer
- [net.md](net.md) — Networking (`net` and `http`)
- [storage.md](storage.md) — KV store, blob cache, and SQLite
- [compress.md](compress.md) — Compression module (`zlib`)
