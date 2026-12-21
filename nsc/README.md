# nsc: GPU-accelerated Nano Script compiler (written in Nano Script)

`nsc` is the self-hosted Nano Script compiler (formerly `ns/`), designed around
**ultra-fast, massively parallel GPU compilation**. In Iteration 1, `nsc` keeps
the full 4-stage self-hosted front-end/interpreter (`lexer` → `parser` →
`checker` → `interp`) and adds a **GPU function-block compiler** that compiles
and optimizes thousands of small function blocks in parallel — one GPU lane per
function block.

`nsc` is shipped as part of **`ns-core`** (alongside `ns` and the runtime):
- macOS / Linux: `bin/nsc` (launcher) + `bin/.nsc` (native AOT binary) + `share/nsc/` (source fallback)
- Windows: `bin/nsc.cmd` + `share/nsc/`

## Design: why short, cohesive function blocks?

Each GPU invocation runs `cs_compile_block` (Pass 1: direct byte-level parse,
iterative shunting-yard codegen, inline constant folding) followed by
`cs_optimize_block` (Pass 2: algebraic simplification, conservative liveness
DCE, NOP compaction and jump target remapping) over a single top-level `fn`
block.

Because GPU threads execute in lockstep warps/SIMD groups:
- **Short, cohesive functions** stay within per-block instruction (`BIR_MAX_INSTS = 128`) and local (`BIR_MAX_LOCALS = 32`) scratch limits without falling back to the CPU compiler.
- **Uniform block sizes** eliminate warp divergence so every lane finishes together instead of stalling on one oversized function.
- See the updated guideline in [AGENTS.md](../AGENTS.md) under `Coding style`.

Functions that use unsupported constructs (strings, floats, structs, arrays,
closures, member/index expressions) or exceed scratch capacity cleanly record
`BST_FALLBACK` in their header so the host compiler can handle them.

## Iteration 1: GPU vs CPU benchmark (Apple Silicon, Metal)

Measured with the native AOT binary (`bin/nsc bench`, `repeats: 5`, alternating
CPU vs Metal GPU passes, bit-for-bit header + instruction parity verified on
every block, plus VM execution spot-check):

| workload | blocks | stmts | cpu ms | gpu kernel ms | gpu e2e ms | kernel speedup | e2e speedup | gpu K blocks/s | folded | dce | fb | parity |
| --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | :---: |
| short-64 | 64 | 8 | 1.32 | 0.99 | 0.86 | 1.33x | 1.54x | 64.52 | 192 | 64 | 0 | PASS |
| short-512 | 512 | 8 | 9.44 | 0.84 | 1.00 | 11.24x | 9.40x | 609.52 | 1536 | 512 | 0 | PASS |
| short-4096 | 4096 | 8 | 75.25 | 1.02 | 1.70 | 73.78x | 44.32x | 4015.69 | 12288 | 4096 | 0 | PASS |
| short-16384 | 16384 | 8 | 300.64 | 2.30 | 2.70 | 130.60x | 111.18x | 7117.29 | 49152 | 16384 | 0 | PASS |
| shape-4096x8 | 4096 | 8 | 75.29 | 1.00 | 1.66 | 74.92x | 45.28x | 4075.62 | 12288 | 4096 | 0 | PASS |
| shape-512x64 | 512 | 64 | 20.50 | 1.94 | 2.28 | 10.59x | 9.01x | 264.46 | 0 | 0 | 512 | PASS |
| mixed-2048 | 2048 | 8 | 38.94 | 1.96 | 2.62 | 19.88x | 14.89x | 1045.43 | 5952 | 1984 | 64 | PASS |

Key takeaways:
- At `16384` short cohesive blocks, Metal reaches **130.60× kernel speedup** (**111.18× end-to-end**, **7.12M blocks/s**) with **bit-for-bit parity**.
- In `shape-512x64`, all `512` oversized 64-statement blocks hit `BIR_MAX_INSTS = 128` and fall back (`fb = 512`).
- In `mixed-2048`, having just 1 long function per 32-block warp (`fb = 64`) slows the GPU kernel from `1.00 ms` (`4096` uniform short blocks) to `1.96 ms` (`2048` mixed blocks) — nearly **2× slower for half the work**, directly demonstrating the value of keeping functions short and cohesive.

## Running and testing

```sh
# build host + native nsc binary (from repo root)
make bin/ns std nsc

# CLI
bin/nsc demo                           # 4-stage pipeline + GPU/CPU block showcase
bin/nsc bench                          # full CPU vs GPU benchmark + parity check
bin/nsc bench --quick --repeats 3      # quick benchmark
bin/nsc compile file.ns --verify       # compile with CPU==GPU parity check
bin/nsc compile file.ns --cpu|--gpu    # compile on one backend
bin/nsc check file.ns                  # 3-stage front-end check
bin/nsc run file.ns                    # 4-stage self-hosted interpreter

# tests & lint
bin/ns test nsc/                       # run all 5 test suites
bin/ns lint nsc/                       # verify style across all nsc/ sources
bin/ns check --target native nsc/      # verify native AOT compatibility
```

## Layout

```
nsc/
  ns.mod                    v2 cli manifest (name = nsc, entry = main.ns)
  main.ns                   CLI driver (demo/bench/compile/check/run)
  bench.ns                  CPU vs GPU benchmark + bit-for-bit parity verifier
  block_ir.ns               4-word register bytecode ISA, buffer ABI, key hashing
  block_index.ns            UTF-8 packer and single-pass top-level fn indexer
  block_kernel.ns           GPU compute shaders (cs_compile_block, cs_optimize_block)
  block_cpu.ns              exact CPU reference mirror of block_kernel.ns
  block_gpu.ns              headless Metal/DX12/Vulkan/WebGPU dispatch runtime
  block_vm.ns               compact register bytecode VM
  lexer.ns                  Stage 1: tokenizer
  parser.ns                 Stage 2: Pratt + recursive-descent parser
  checker.ns                Stage 3: multi-pass type checker
  interp.ns                 Stage 4: tree-walking interpreter
  harness.ns                soft-assert unit-test harness
  test/
    lexer_test.ns           140 assertions
    parser_test.ns          123 assertions
    checker_test.ns         52 assertions
    interp_test.ns          30 assertions
    block_compiler_test.ns  40 assertions (indexer, VM, opt, fallback, interp parity, 4 shader targets, live GPU parity)
```
