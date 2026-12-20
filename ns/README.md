# ns-in-ns: a self-hosted Nano Script implementation

This directory contains a **clean-room reimplementation of Nano Script,
written in Nano Script itself** (self-hosting), plus a unit-test harness —
also written in Nano Script — that runs on the `ns` interpreter built from the
repository root.

All four stages are complete:

- [x] **Stage 1 — Lexer** (`lexer.ns`): **140 assertions passing** (`test/lexer_test.ns`).
- [x] **Stage 2 — Parser** (`parser.ns`): Pratt + recursive-descent parser
      producing a flat AST, **123 assertions passing** (`test/parser_test.ns`).
- [x] **Stage 3 — Type checker** (`checker.ns`): multi-pass semantic analyzer
      and type checker, **52 assertions passing** (`test/checker_test.ns`).
- [x] **Stage 4 — Tree-walking interpreter** (`interp.ns`): executes the typed
      AST including a metacircular self-hosting test, **30 assertions passing**
      (`test/interp_test.ns`).

## Running and testing

When you `ns run` or `ns build` a manifest project, every non-excluded `.ns`
file below its `source` directory is compiled recursively. Test directories
and `*_test.ns` files are skipped automatically during normal builds, while
`ns test` adds each selected test entry to the shared project sources (and
excludes the `cli` manifest entry `demo_main.ns`).

```sh
# from the repository root, after `make` has produced bin/ns:
bin/ns run  ns/demo_main.ns         # run the 4-stage self-hosted pipeline demo
bin/ns test ns/                     # discover & run all 4 suites in ns/test/
bin/ns test ns/test/interp_test.ns  # run one suite (exit code = failures)
bin/ns lint ns/                     # verify style across all ns/ sources
bin/ns check ns/                    # validate project types & target checks

# from inside ns/:
cd ns && ../bin/ns run              # runs demo_main.ns via ns.mod
../bin/ns test                      # runs every test/*_test.ns
```

## Layout

```
ns/
  ns.mod              v2 cli manifest (entry = demo_main.ns)
  lexer.ns            Stage 1: tokenizer (struct tok, TK_*/c_* helpers)
  parser.ns           Stage 2: Pratt + recursive-descent parser (struct node, NK_*/TL_*)
  checker.ns          Stage 3: multi-pass type checker (tc_* tables, TY_*/TKND_*)
  interp.ns           Stage 4: tree-walking interpreter (ev_* pools, VK_*/FLOW_*)
  harness.ns          soft-assert unit-test harness (expect/expect_eq/expect_i64/...)
  demo_main.ns        4-stage pipeline demo driver
  test/
    lexer_test.ns     140 assertions for Stage 1
    parser_test.ns    123 assertions for Stage 2
    checker_test.ns   52 assertions for Stage 3
    interp_test.ns    30 assertions for Stage 4 (including metacircular test)
```

## Stage overview

**Lexer (`lexer.ns`)** — keywords (`use`, `let`, `lit`, `fn`, `struct`, `enum`,
`type`, `return`, `if`, `else`, `for`, `in`, `to`, `loop`, `do`, `break`,
`continue`, `assert`, `as`, `ops`, `async`, `await`, `true`, `false`, `nil`,
`ref`, `mod`, `match`), primitive types (`i8`..`u64`, `f32`, `f64`, `fp4`,
`bool`, `str`, `void`, `any`), ASCII and UTF-8 identifiers, UTF-8 BOM skipping,
decimal/hex/binary/octal/leading-dot float literals with width suffixes,
`'…'` / `"…"` strings and `` `…` `` format strings, `//` and `/* */` comments,
newline and `;` `EOL` tokens, full operator set including `<<=`, `>>=`, and
`?`, bounds-safe scanning, and capacity guards.

**Parser (`parser.ns`)** — iterative Pratt precedence climbing for expressions
(`=`/`+=`..`>>=` < `||` < `&&` < `==/!=/===/!==` < `</>/<=/>=` < `&/|/^` <
`<</>>` < `+/-` < `*//%` < `as` cast < unary `! ~ - ref await` < postfix call /
index / member / struct literal), trailing binary operator line continuation,
`print("...{expr}...")` and backtick format string interpolation (sub-tokens
preserved past `p_tok_end`), trailing blocks, array literals and container
constructors (`[T](n)`, `[K: V](n)`, `set[T](n)`), closures (`{ args -> ret in ... }`),
statements (`let`/`lit`/`ref`, `if`/`else if`/`else`, `loop`, `do..loop`, `for`
range/iterable, `return`, `break`, `continue`, `assert`), and top-level
declarations (`use`, `mod`, `fn`, `ref fn`, `fn ops(...)`, `struct`, `enum`,
`type` aliases and unions).

**Type checker (`checker.ns`)** — 6-pass semantic analysis: type registration,
enum evaluation with range and duplicate checks, alias and union resolution,
struct field and overloaded `fn`/`fn ops` signature resolution, topological
compile-time `lit` validation (rejecting runtime values and mutations), and
statement/body checking with bidirectional numeric literal adoption, `ref`
compatibility, container/iterator protocol checking, and per-node resolved type
recording (`tc_node_types`).

**Interpreter (`interp.ns`)** — flat value/environment/struct/array/dict/set/closure
pools with value-copy semantics for scalars and structs, shared handles for
containers and refs, `ref` rebinding vs write-through, width-aware casts,
short-circuit `&&`/`||`, compound assignment on nested lvalues (`o.mid.a`,
`pts[1].x`), format strings with custom `fn to_str(x: T) str` and enum member
formatting, `fn` overloading, `fn ops(...)` dispatch, closures with live cell
capture, all `for` iteration forms (including array write-back and struct
`next`/`value` iterators), clean `FLOW_ERROR` reporting, and a metacircular
mini lexer + expression evaluator test.

## Architecture notes

- **Flat pools and spans**: tokens (`struct tok`) are spans into `src`, AST
  nodes (`struct node`) reference children by array index, and runtime values
  (`struct rt_val`) index flat module pools.
- **Shallow host recursion**: Pratt precedence climbing and iterative `else if`
  walking keep host `vm->stack_depth` well within interpreter limits.
- **Distinct module prefixes**: `lx_`/`TK_`, `p_`/`NK_`/`TL_`, `tc_`/`TY_`, and
  `ev_`/`VK_`/`FLOW_` avoid collisions in the project's shared namespace.
- **Lint clean**: all `.ns` files pass `ns lint` with zero errors and warnings.
