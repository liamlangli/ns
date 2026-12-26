# AGENTS.md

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
- Keep function blocks short, focused, and cohesive. `nsc` compiles small
  function blocks in parallel on the GPU (one GPU lane per function block);
  short, self-contained functions minimize warp divergence, keep per-block
  scratch within GPU limits, and maximize GPU compilation throughput. Split
  long or multi-responsibility functions into smaller cohesive helpers.
- Run `ns lint` on changed Nanoscript sources. Use `ns lint_fix` for
  mechanical fixes.

## UI style

- For GUI work, read the guide matching the application. Use
  [ns_style_dark](doc/ns_style_dark.md) for compact parameter panels and
  [ns_style_high_contrast](doc/ns_style_high_contrast.md) for high-contrast
  monochrome interfaces. Skip both guides for non-UI work.

## Performance

- `ns_vision` requires a baseline frame rate of at least 90 FPS across all
  scenes and view angles; see [nscode/ns_vision/AGENTS.md](nscode/ns_vision/AGENTS.md)
  for shader and rendering budgets.
