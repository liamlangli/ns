# Native startup on Apple Silicon

Build the compiler and install the SDK with `make install`. The macOS SDK includes
`lib/ns_dev_strtab.o` and the modules described here. For a source checkout,
`make bin/ns std` builds the loader beside the compiler and the feature libraries.
Use the same SDK for the driver, the app and the Metal runtime.

## Normal development runs

On Apple Silicon, `ns run` for a linked macOS app first uses the ordinary artifact
cache. When it must compile, it can reuse type checks, SSA, generated Metal
source and ARM64 function groups. The records live in `.ns-run` under the target
output directory, outside the signed app. The compiler and native runtime
digests and the build configuration isolate incompatible records. The process
also receives a Metal library cache directory. Debug sessions and special
compiler modes retain their existing paths. An explicit `NS_INCREMENTAL_DIR`
takes precedence. Set it to an empty value to disable automatic compiler
records. `NS_SHADER_CACHE=0` disables Metal library caching.

Existing `ns build` signing and packaging stay in effect. The separate link,
signature and resource reuse described below require a driver that owns a
disposable staging directory. No changes to the manifest format are required.

### Editing comments

The artifact and input digests still detect changes to the source files.
Within the compiler, the shared declaration key, checked function bodies and
ordinary Metal dependency keys use the NS lexer to ignore comments and blank
lines. Nonempty lines are framed individually to preserve statement boundaries.
String and format literals retain their original text. Shader debug captures
also depend on original source and mapped locations.

SSA instructions store source positions relative to the enclosing function.
Edits before a function shift its positions together. An edit inside a function
can shift just part of its body, so the IR key also checks that function's raw
text. A comment can also affect other inputs if a build driver embeds a digest
of the edited file.

### Reusing SSA for shaders and closures

Calls to ordinary shader intrinsics use the same SSA cache as other calls.
For a generated shader string, the SSA record stores its entry symbol, target
and stage. Restoring a caller resolves each shader through the same path as
a fresh build, including checks on transitive MSL dependencies. Multiple
entries can share a function's lexical digest within one compilation. Debug
captures still check the original source and mapped lines.

Checked bodies can introduce anonymous functions, captured blocks and
interned task, dictionary or set types. The type cache stores the order of
these declarations, argument and return types, and named capture types.
After validating the record, the VM uses the current AST to register the
blocks and recompute capture offsets. Source shifts therefore update block
locations even when type checking hits and SSA needs fresh lowering.
Unsupported declarations or incomplete records require a fresh check.
The type environment still incorporates the source digest of a body that
introduced symbols, so subsequent resolutions invalidate conservatively.

The SSA cache stores each function with its private block bodies and
replays their imports in order. A missing or invalid
group falls back to lowering its owner. Explicit async calls and named
function wrappers still use fresh lowering. The profiled SSA hit count covers
top-level functions eligible for native lowering. It excludes private block
bodies, shader-only entries and module-wide lifetime analysis. Even with zero
misses, `lower_functions` includes reading and restoring IR and resolving
shader references. The updated cache format requires a one-time rebuild.

### Cost of frontend hits

A hit skips checking or lowering a function body. The semantic pass still
loads imported modules and resolves declarations. During an incremental
parse, global lookups use a temporary name index with the same module and
declaration precedence as the linear search. Overload renaming invalidates
the index. The index is discarded when parsing finishes.

The v3 checked-body record also stores the input byte digest and the lexical
digest. Only identical bytes skip tokenization. Changed text goes through
the lexer, and the function key always includes the current type environment.
Large builds read and verify the independent type and IR groups concurrently.
Small projects and children forked from an active reader use the same checks
serially. Instructions, imports and shader references are restored in source
order. The first build following the format change repopulates type records.

In a native build, metadata collection uses the module ASTs from the semantic
pass. Ordinary functions are already native roots, so the reachability walk
only needs to follow calls to shader entries, including entry-to-entry calls.
Wasm still traces callers of stage intrinsics.

With `--profile`, the `front cache ms` line reports cumulative per-function
timings. `lexical_hits` counts reused lexical digests. `decode_with_shaders`
includes the nested shader lookups. In `ns.profile`, `interface_key` and
`read_types` are inside `semantic_analysis`, `read_ir` is inside
`lower_functions`, and `shader_reachability` is inside `collect_metadata`.
Use inclusive times for stage comparisons and avoid adding child scopes twice.

### Reusing instruction and block arrays

On Apple Silicon the v3 native SSA groups use aligned, host-layout arrays.
A verified group is read into private writable memory. Its records reserve
array headers and contain no persisted process addresses. The loader binds
array views directly to that storage, fixes string and control-flow references
and rebases source locations. MSL file reads can overlap. Binding still checks
each shader's transitive dependencies and uses the verified source buffer
until the module is released. If only part of a group changes, the cache
writer reloads pristine serialized neighbors before publishing the group.

The records describe SSA before lifetime analysis. A callee change may still
alter a cached caller's scope instructions. The pass keeps a block's execution
order until it inserts something and detaches an instruction array only if
it outgrows its reserved capacity. This layout spends more disk space to
avoid per-array allocations. Cache directories remain local to the compiler
build and the first run after an upgrade repopulates them.

The `ir profile` line splits the inclusive `decode_with_shaders` measurement
into block, instruction and shader binding times. These include location
fixups. `shader_bind_ms` includes prefetch and validation. Individual shader
scopes alone exclude prefetch. `bodies` includes private block functions,
`detached` counts arrays grown past their capacity, and `changed_orders`
counts blocks with inserted instructions. Group reading and `scope_reclaim`
are measured separately.

## Custom macOS package drivers

Import `native_build` from an NS build tool. Supply absolute paths, a dedicated
output directory, the app name from the staged manifest, and three lists.

- `inputs` covers the manifest, packaging scripts, icon, fonts, editable assets
  and every other input affecting package contents or options.
- `sources` covers all files that affect code only. Changing these can preserve
  the packaged resources. Put any input that also affects packaging in `inputs`.
- `resources` names top-level directories under `Contents/Resources` containing
  immutable packaged copies. Exclude executables, signing metadata and loose
  files managed by the compiler.

```ns
let inputs = [root + "/ns.mod", root + "/data"]
let p = native_project { root, output, "probe", inputs, [root + "/src"], ["data"], true, false }
let plan = native_begin(p)
if plan.stage != "" {
    tool_copy_tree(root + "/src", plan.stage + "/src")
    // This example's template uses assets = [] for the staged link.
    tool_copy(root + "/ns.mod", plan.stage + "/ns.mod")
    let pack = native_prepare_resources(p, plan)
    if pack != "" { tool_copy_tree(root + "/data", pack + "/data") }
    if native_compile(p, plan) {
        let linked = native_package(p, plan)
        // Validate package-specific rules in native_built_app(p, plan) here.
        native_install(p, plan, linked)
    }
}
```

Use `assets = []` only when `plan.staged_link` is true. On the normal build
path declare the packaged directories in the staged manifest. Pass
`dev = false` for distribution builds. Pass `force = true` to bypass reuse.
Run one driver at a time per output directory. Call `native_open_app` with
the resulting `plan.app`, project root, absolute Metal cache directory,
optional statistics path and any additional newline-delimited open arguments.

The driver checks the installed seal before reuse, separates package and code
digests and rechecks the inputs before publishing a stamp. It links only
packaged files. A missing spare triggers a new link pass or a full copy.
The development loader reads a sealed string table. An unchanged object can
reuse a verified executable. A changed string table requires a new signature.
The normal linker handles custom signing identities and unsupported configurations.

## Runtime and profiling

- `texture_cache` computes ordered source keys and verifies the cooked layout.
  A legacy stamp needs a one-time dimension check. Hits check headers, shape,
  format and file lengths without decoding source pixels.
- `native_startup` provides checked RGBA file caching and `native_request_device`.
  Give the latter the actual render dimensions and enable prewarming for an
  HDR temporal upscale. The backend checks the descriptor before consuming
  the result. Keep AppKit and GPU calls on the main thread. Dispatch independent
  CPU work before window creation and join it before the first consumer.
- `startup_trace` buffers app timestamps when `startup_recording` is enabled.
  Record `app.main`, `frame.submit` and `frame.idle`, then write `startup_log`
  atomically to the app report path.
- `startup_profile` supplies `startup_trace_begin`, `startup_build_mark` and
  `startup_report`. The report consumes the app path, build log, invocation
  and return times in epoch microseconds and an array of detail prefixes.
  CSV and trace files keep overlapping detail and command tracks separate.

Run `bin/ns run --cpu test/native_startup_test.ns "$PWD/bin/ns"` on an Apple
Silicon Mac to check the source SDK. The test uses a disposable application
and verifies cache hits, changed code and literals, damaged resources,
signature reuse and cooked texture validation.
