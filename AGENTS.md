# AGENTS.md

## Language design

- Keep Nano Script small, explicitly typed and data-oriented. Prefer plain
  structs, concrete types and small functions. Reserve `any` for dynamic or
  FFI boundaries where a concrete type cannot describe the value.
- Preserve value semantics. Copying a plain value creates an independent
  copy. References and reference-backed containers share storage.
- Keep `lit` strictly compile-time and immutable. Reject initialisers that
  require runtime evaluation.
- Keep the interpreter language-only. Write reusable logic in `.ns` modules
  and expose platform services through dynamically loaded libraries. Keep
  `lib/<module>.ns` declarations consistent with the native FFI ABI.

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
- Run `ns lint` on changed Nano Script sources. Use `ns lint_fix` for
  mechanical fixes.
