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
    `cs_emit_wasm`), verified end-to-end on Node.js V8.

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
- macOS / Linux: `bin/nsc` (launcher) + `bin/.nsc` (native AOT binary) + `share/nsc/` (source fallback)
- Windows: `bin/nsc.cmd` + `share/nsc/`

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

All **13** compute shaders transpile cleanly to **MSL, GLSL, HLSL, and WGSL**
(`52/52` target checks) and are folded into compile-time shader source constants
during native AOT builds (`make nsc`).

Functions that use unsupported constructs (strings, `f64`, nested/array structs,
`>8`-field structs, struct returns, closures, bracket indexing) or exceed
scratch capacity (`BIR_MAX_INSTS = 128`, `BIR_MAX_LOCALS = 32`) cleanly record
`BST_FALLBACK` in their header so the host compiler or `block_hetero.ns`
extended-capacity CPU path handles them.

## Iteration 4: GPU vs CPU benchmark (Apple Silicon, Metal)

Measured with the native AOT binary (`bin/nsc bench --repeats 5`, alternating
CPU vs Metal GPU passes, bit-for-bit parity verified on every header, IR word,
scan offset, metadata word, and emitted code word):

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
bin/nsc demo                                         # 4-stage pipeline + GPU/CPU block showcase
bin/nsc bench [--quick] [--repeats N]                # CPU vs GPU compile, bucketing, codegen, SROA & hetero bench
bin/nsc build-nsc file.ns -o out.nsc [--verify]      # GPU-compile to .nsc (ns_cpu v1 image)
bin/nsc build-wasm file.ns -o out.wasm [--verify]    # GPU-compile to WebAssembly 1.0 (.wasm)
bin/nsc build-aot file.ns -o out [--obj] [--verify]  # GPU-compile to Mach-O arm64 .o or native binary
bin/nsc build-x64 file.ns -o out [--obj] [--elf] [--verify]  # GPU-compile to Mach-O x86_64, ELF64 .o, or executable
bin/nsc build-elf file.ns -o out.o [--verify]        # GPU-compile to Linux ELF64 x86_64 .o
bin/ns run out.nsc                                   # execute GPU-compiled .nsc on ns_cpu
bin/ns --cpu-dis out.nsc                             # disassemble GPU-compiled .nsc
bin/nsc compile file.ns [--cpu|--gpu|--verify] [--hetero] [--nsc out.nsc] [--wasm out.wasm] [--aot out] [--obj out.o] [--x64 out] [--elf out.o]
bin/nsc check file.ns                                # 3-stage front-end check
bin/nsc run file.ns                                  # 4-stage self-hosted interpreter

# tests & lint
bin/ns test nsc/                                     # run all 8 test suites
bin/ns lint nsc/                                     # verify style across all 30 nsc/ sources
bin/ns check --target native nsc/                    # verify native AOT compatibility
```

## Layout

```
nsc/
  ns.mod                    v2 cli manifest (name = nsc, entry = main.ns)
  main.ns                   CLI driver (demo/bench/compile/build-nsc/build-wasm/build-aot/build-x64/build-elf/check/run)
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
    lexer_test.ns           140 assertions
    parser_test.ns          123 assertions
    checker_test.ns         52 assertions
    interp_test.ns          30 assertions
    block_compiler_test.ns  123 assertions (13x4 shaders, bucketing, multi-chunk .nsc/a64/wasm, f32+lit+enum, SROA+x64 Rosetta e2e)
    sroa_test.ns            63 assertions (flat struct SROA, value-copy, DCE, GPU parity, .nsc/a64/wasm e2e)
    x64_test.ns             30 assertions (4-target shaders, >6 int fallback, 150-fn parity, ELF64 objdump, Rosetta e2e)
    hetero_test.ns          221 assertions (pre-classifier, oversized CPU overlap, rescue, cross-calls, telemetry)
```
