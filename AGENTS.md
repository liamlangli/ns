# AGENTS.md

## Nano Script at a glance

Nano Script (`ns`) is a small, explicitly typed, data-oriented functional
programming language. The same `ns` tool can interpret source directly, build
applications or static libraries, run tests, emit selected native/WebAssembly
formats, transpile shader functions, and generate a host IDE project.

The language deliberately favors a compact syntax, concrete types, values and
plain data over class hierarchies or a large generic type system. Source files
use the `.ns` extension. A project is described by a TOML `ns.mod` manifest.

## Project shape and commands

A conventional application has this shape:

```text
project/
|-- AGENTS.md
|-- ns.mod
|-- README.md
|-- .gitignore
`-- src/
    `-- main.ns
```

Script files live under `src/`; the manifest `source` field names that
directory and `entry` is relative to it.

The common commands are:

- `ns init [path]`: scaffold a project in an existing directory, keeping files
  that are already present.
- `ns create <name>`: create a new directory and scaffold a project in it.
- `ns update [path]`: find the nearest project and migrate its manifest and
  support files to the format bundled with the current `ns` executable.
- `ns upgrade [--version <v>] [--force] [--full]`: download, SHA-256 verify, and
  cleanly replace the installed `ns` SDK (`bin`, `lib`, `ref`, `share`) with the
  latest published ns-core release, then print the installed version. `--full`
  also installs the ns-tool apps (lens, profiler, trace, vision, tex). A core
  upgrade does not keep those apps.
- `ns run [file.ns | target] [args...]`: interpret an explicit native file;
  without an argument, use the current project's manifest entry and otherwise
  fall back to `main.ns`. A bare word naming a `[[targets]]` table of the
  nearest `ns.mod` runs that target. How it runs is the target's `target`
  mode: `eval` (the default) interprets, `exec` uses the incremental native
  build and launches the linked artifact, `emu` runs on the ns_cpu interpreter
  and `wasm` serves the browser bundle. An `exec` target built for another
  machine (`target_os` / `target_arch`) is interpreted here. Arguments after the file or target are
  published as `NS_ARGC` and `NS_ARG0`, `NS_ARG1`, ... for the program to read
  through `os_env`. `ns` options such as `--port` belong before the file or
  target. A Wasm project builds and starts its loopback live-reload server.
  `ns run --cpu [file | target]` runs any target the way `emu` does: the
  program lowers to ns_cpu register bytecode with the semantics of a native
  build, many times faster than the AST interpreter, without generating
  machine code. `ns run file.nsc` runs a prebuilt ns_cpu image. See `doc/cpu.md`.
- `ns profile [path]`: same as `ns run`, but collect a whole-run profile and
  write `bin/ns.profile`, then print a colored CLI hot-path summary of VM scopes
  and FFI calls. The report always lands in a `bin/` directory - the project's
  own `bin/` when the run resolves a project, otherwise `bin/` beside the
  working directory - never at the project root. The GUI viewer then opens on
  the report; set `NS_PROFILE_NO_VIEW=1` (for example in CI) to skip it.
  `ns build --profile` writes the
  same `bin/ns.profile` and
  records nested compiler phases, including cache validation, source linking,
  parsing, SSA lowering, emission,
  system linking, and packaging; add `--force` to measure a full compilation.
  `--live-port <n>` (with optional `--live-host <address>`, default
  `127.0.0.1`) streams the run to a listening viewer instead of only writing a
  report at exit; the run still writes `bin/ns.profile` on the way out, and a
  port nobody is listening on degrades to an ordinary local profile.
- `ns profiler [file]`: open the compiled native GUI viewer for
  `bin/ns.profile`, falling back to `ns.profile`, or open an explicit file.
  `make` / `make install` build that viewer
  with `ns build nscode/ns_profiler`.
- `ns profiler --live [path | target]`: open the same viewer in live mode and
  run the project under it. The viewer owns a loopback TCP listener, starts
  `ns profile --live-port <n>` itself, and receives one message per frame, so
  Run, Restart, Stop, Pause and Replay stay in the viewer window. Live capture
  keeps a ring of the last 128 frames on both ends rather than a whole-run
  timeline, so a program can be measured for as long as it runs: the frame
  strip scrubs that window, `Frame` inspects one frame, and `Window` merges
  every retained frame into one view. A frame ends when the outermost native
  callback returns (`view` `on_frame`, ui events); a run without callbacks
  publishes one frame when it exits. See `doc/profile.md`.
- `ns profiler --device [usb | wifi | name | host:port]`: profile a Debug build
  of an `ns project` app running on a phone. The app waits on port 9640 and
  advertises `_nsprofile._tcp`; the viewer reaches it over USB (usbmuxd) or
  the local network and relays it like a live session. Collection runs only
  while a viewer is connected. `ns profiler --devices` lists reachable devices.
- `ns <app> [args...]`: a first word that is no command and names no file
  opens the installed app `ns_<app>`, else `<app>`, before it would fail as a
  script. `make` builds every `nscode/` project with an `ns.mod` beside
  `bin/ns` and `make install` installs each one into the SDK `bin/` with its
  source in `share/nscode/<project>`. A compiled app is preferred: a Darwin
  `.app` opens detached, an executable or AppImage takes over the terminal;
  without one the source project runs as `ns run` would. The arguments follow
  as the app's argv and as `NS_ARGC` / `NS_ARG0`...; one naming an existing
  path travels absolute. Only when nothing matches does the script error
  appear.
- `ns lens [path]`: open ns_lens (an installed app, as above), a zoomable code
  map of a project directory (default: the current directory): folders as
  frames, files as leaves whose syntax-highlighted code scales with the
  camera, editable up close.
- `ns test [path]`: without a path, run every `*_test.ns` in the `test/`
  directory beside the nearest `ns.mod`; a project-directory path does the
  same. An explicit test file or non-project directory is also supported. In a
  multi-target project, tests use the default target's source exclusions;
  `<target>_test.ns` uses the exclusions of the matching named target.
  `ns test --cpu` runs the same entries on the ns_cpu interpreter, as a project
  whose default target is `emu` always does.
- `ns check [file.ns | project | target]`: type-check a file or the selected
  project entry without running it or producing an artifact. The project
  target selects the default mode. Use `--target eval|native|cpu|wasm` to
  override the mode. The native check lowers to host SSA and transpiles
  statically referenced shaders. The Wasm check applies the browser
  restrictions and checks WGSL generation. The browser validates the generated
  shader against the active device when the program runs. Checks reject
  workgroup barriers in control flow that cannot be proved uniform.
  Use `--json` for a result with `target`, `ok`, and `diagnostics`. A compiler
  error includes its numeric code, message and available source location
  (1-based line, 0-based byte column).
- `ns build [path | target]`: compile a script or module to native machine
  code. With no target name it builds every `[[targets]]` table the manifest
  declares; a bare word builds that one target independently, as with `ns run`.
  Manifest type `app` produces a host app bundle (Darwin) or AppImage (Linux),
  type `cli` a plain executable, type `library` a static library, and an app
  with `target = "wasm"` produces its browser bundle and `.wasm.map` source
  map. `-o` applies to a single target only. `--exe` forces a
  linked native executable. An `emu` target, or `--cpu`, writes a verified,
  portable ns_cpu image `bin/<name>.nsc` instead, for hot update or hosts
  without JIT (`doc/cpu.md`). `ns build` does not fall back to `ns run`. Native
  code generation covers Darwin arm64 (AArch64 mach-o) and Linux x86_64 (AMD64
  ELF); both link the emitted object with the host C toolchain.
  Linux app packaging needs no external tool: `ns` writes the AppImage's
  squashfs image itself behind its own `ns-appimage-runtime`, which extracts
  the app once into `~/.cache/ns-appimage/` and runs it from there. A PNG or
  SVG `icon` is embedded in the AppImage; omitting it uses the installed Nano
  Script icon. `ns run` of an `exec` target uses a direct
  executable for interactive launches.
  `ns build --target x86_64-linux-gnu` (also `linux`, `x86_64-linux`, or
  `linux-x86_64`) cross-compiles that ELF from another host. A target may set
  `target_os = "linux"` and `target_arch = "x86_64"` (os: `linux`, `darwin`,
  `windows`; arch: `x86_64`, `arm64`; either alone keeps the host's value for
  the other); `ns build` with no name skips a machine that is not this host,
  and `ns build <name>` builds it. The link
  uses that machine's gcc, which drives its GNU ld. Set `NS_LINUX_HOST` to
  the Linux machine (run `scripts/bootstrap_linux_gcc.sh` there once; SteamOS
  ships ld and libc but not the gcc driver). `x86_64-linux-gnu-gcc` on PATH
  or `NS_CROSS_CC` also works. `make cross-linux` builds the feature modules
  with that same gcc. On a host
  without a native executable backend, an `eval` target runs interpreted, and
  `ns build` packages a launcher that
  enters the project and runs the program through `ns run` instead of failing
  to emit machine code.
  Builds are incremental: every input a build reads is recorded with its last
  modify time, size, and content hash in `.ns-build/` beside the artifact, and a later build
  that finds the artifact in place and every recorded input unchanged keeps the
  artifact instead of recompiling. A touched file with unchanged contents does
  not trigger a rebuild; an added, edited, or removed source, a changed
  manifest, asset, or installed module declaration, a different artifact kind
  or output path, and a rebuilt `ns` all do. A browser bundle records the files
  it packages - assets, the page shell, the icon, the installed middleware -
  apart from the ones it compiles, so a change confined to those re-packages
  the bundle without recompiling the module. `--force` compiles unconditionally.
  Independent manifest targets build concurrently up to the logical CPU count.
  Colliding outputs and profiled builds stay serial.
- `ns patch [path | target]`: write an `eval` or `emu` target's over-the-air
  patch to `bin/<name>_patch/`: a `<name>.nsapp` index whose fixed 64-byte
  header carries the patch version, and the content-addressed `.nsbundle`
  files it lists with their SHA-256 digests (the program alone in the first,
  the `assets` cut into 4 MiB bundles). Publish the directory at the target's
  `patch` URL. The version counts on from the last index in that directory,
  stays put for an identical patch, or is pinned by `patch_version`. Hosts
  check the URL before the program starts: `ns run --patch`, the launcher
  `ns build` writes for an interpreted target, and eval/emu apps from
  `ns project`. They read the header, download only the bundles holding files
  they do not already have, in parallel, verify every digest, install a
  snapshot and run from it; any failure keeps what they ran before. The
  program reads the running patch with `os_patch_version()` (`use os`), 0 when
  unpatched. Each patch also carries a label, `<version>.<YYYYMMDDHHMMSS>.debug`
  by default (`--release` ends it in `release`, `--label <text>` replaces it).
  The same files published again with only that clock moved, at the same
  precision and channel, keep the label and the version. The program reads the
  label with `os_patch_label()`. See `doc/patch.md`.
- `ns cook [path]`: cook an app's textures for one platform into
  `--output <dir>` (`--platform ios|macos|windows|linux|android|visionos`),
  with the installed `ns_tex` beside `ns` on Apple ios/macos, else `ns_cook`.
- `ns clean [path]`: remove what `ns` generates for the nearest project: the
  `bin/` output directory, which also holds generated IDE projects and the
  build cache and build profile, plus legacy `ns.profile` beside the manifest.
  `bin/ns_lens` is kept: it holds the open project's ns_lens state (panel
  layout, ignore rules, outline and caches), which a running Lens rewrites;
  remove it by hand for a full reset. Source and other user files are never
  removed.
- `ns project [path]`: generate the supported host-native IDE project below
  `bin/` from `ns.mod`. An `exec` app compiles the program into the generated
  Apple targets (arm64 Mach-O). An `eval` or `emu` app whose manifest sets
  `patch` ships the program from the last patch `ns patch` wrote and checks
  at launch for a higher one. With no patch written, an `emu` app ships the
  ns_cpu image built from source and an `eval` app interprets `LinkedProject.ns`.
- `ns lint [path]`: report style findings for a file, a directory, or the
  project below the current directory. Exits non-zero when an `error` severity
  finding remains.
- `ns lint_fix [path]`: rewrite the fixable findings in place. `ns lint --fix`
  is the same command.
- `ns --help`: show compiler targets and all current flags.

The manifest schema is `ns.mod/v2`. Important fields are `name`, `version`,
`type`, optional `display_name` (the label under a generated app's icon, which
may contain spaces; `name` still sets identifiers and paths), `target`, `target_os`, `target_arch`, `source`, `entry` (or
`entries`), `exclude`, `assets`, `orientation`, and `patch` / `patch_version`
(where an eval or emu target's over-the-air patches are published). `target` is how the program
runs:

| `target` | `ns run` | `ns build` / `ns project` |
| --- | --- | --- |
| `eval` (default) | interprets the source | native code; the Apple app interprets `LinkedProject.ns` |
| `exec` | builds native code and launches it | native code for the host or `target_os` / `target_arch` |
| `emu` | runs on the ns_cpu interpreter | `bin/<name>.nsc`; the Apple app runs that image on ns_cpu |
| `wasm` | builds and serves the browser bundle | the browser bundle |

`ns.mod/v1` spelled these as `link = true|false`, `platform = "<triple>"` and
`target = "<triple>"`; they still read, and `ns update` rewrites them.
`assets = ["res"]` names the files and directories a bundle packages, as
project-relative paths; a manifest that declares none packages the conventional
`assets` directory beside it and below `source`. Each path keeps the name it has
in the project, and a launched app bundle enters its resource directory before
the program runs, so one relative path such as `res/house.vox` reads the same
file interpreted and bundled.
`orientation = ["portrait", "landscape_left", "landscape_right"]` names the
mobile orientations a generated project enables, out of `portrait`,
`portrait_upside_down`, `landscape_left`, and `landscape_right`. `ns project`
disables every orientation the manifest leaves out; a manifest that declares
none keeps all four, and an unknown name is a manifest error.
`target = "wasm"` keeps `type = "app"` and makes `ns build` emit a browser
bundle; its HTML title uses `name`, and its favicon uses `icon` or the installed
default `ns.svg`. A browser project may set `shell` to a custom HTML file using
the `{{wasm}}`, `{{title}}`, and `{{favicon}}` placeholders. `ns run --port <n>`
serves the bundle on loopback with WebSocket live reload.
Project compilation
recursively includes every `.ns` file under `source`; local files do not need a
`use` declaration. Paths removed by `exclude` are not compiled. The built-in
runtime modules (`std`, `view`, `gpu`, `ui`, `os`, `io`, `storage`, `compress`,
and the rest shipped with the toolchain) resolve from the installed SDK, so a
`use` declaration in the source is all they need; the manifest never declares
them.

```toml
schema = "ns.mod/v2"
name = "example"
version = "0.1.0"
type = "app"
source = "src"
entry = "main.ns"
```

A project that ships more than one program declares a `[[targets]]` table per
entry instead of a single top-level `entry`. `ns run <name>` and
`ns build <name>` select one; with no name `ns run` uses the target marked
`default = true`, otherwise the first declared one, and `ns build` builds every
declared target. A target may override `type` (`app` for a host app bundle,
`cli` for a plain executable, `library` for a static library),
`target`, `target_os`, `target_arch`, `icon`, `shell`, `output`, `orientation`,
`patch`, `patch_version` and add its own `exclude` list; anything it omits is inherited from the
top-level key. Each target compiles the
whole project source set minus the entries owned by the other targets, so every
target defines its own `main` and shares every other module. Each target owns
the directory `bin/<target name>` and writes everything it produces there - the
artifact, the files a bundle packages, and its build cache - so sibling targets
never overwrite each other; the artifact inside is named after the target, or
after `output` when the table sets it. A manifest without `[[targets]]` keeps
`bin/` itself.

```toml
[[targets]]
name = "example"
entry = "main.ns"
default = true

[[targets]]
name = "example-cli"
entry = "cli_main.ns"
type = "cli"

[[targets]]
name = "example-web"
entry = "web_main.ns"
target = "wasm"

[[targets]]
name = "example-linux"
entry = "main.ns"
target = "exec"
target_os = "linux"
target_arch = "x86_64"
```

An optional `[lint]` table customizes the linter for the project. Each rule
takes `"error"`, `"warn"` or `"off"`, and the two scalar options set the
indentation width and the nested-name budget. Omitted keys keep the defaults,
so only the changed lines are needed. See `doc/lint.md` for every rule.

Identifiers default to `snake_case` (`fn compute_answer`, `let origin_x`).
`ns lint_fix` rewrites camelCase and PascalCase names. A project that needs
another style disables the rule:

```toml
[lint]
indent = 4
nested_name_max = 8
struct_label = "warn"
nested_name = "off"
snake_case = "off"
```

Build output, generated IDE projects, profiles, and other generated artifacts
belong in `bin/` and should not be treated as source.

`ns update` preserves application source and custom manifest fields. It
upgrades a missing, `ns.mod/v0` or `ns.mod/v1` schema marker to `ns.mod/v2`,
rewrites v1 `link` / `platform` keys into `target` / `target_os` /
`target_arch`, refreshes the
canonical `AGENTS.md`, and additively merges current `.gitignore` rules.
Changed originals are retained in `bin/ns-update-backup/`, with numbered names
for distinct later revisions. Unknown newer schemas are rejected instead of
being downgraded. Re-running without intervening edits makes no further changes.

## Language guide

### Modules and entry points

- Declare a module with `mod name` and import an external or built-in module
  with `use name`.
- In a manifest project, all non-excluded `.ns` files under `source` are linked
  recursively. A `use` for a project-local module is accepted but unnecessary.
- Test sources under `test/` and files named `*_test.ns` are excluded from
  normal project builds automatically; `ns test` adds the selected test entry
  to the default target's source set, or the matching target's source set when
  the file is named `<target>_test.ns`.
- The entries of the `[[targets]]` a run or build did not select are excluded
  the same way, so sibling targets may each declare `fn main`.
- Applications normally define `fn main() { ... }`.
- `//` starts a line comment.
- Statements are newline-terminated; semicolons are not required. A line
  ending in a binary operator continues the expression on the next line.

```ns
use std

fn main() {
    print("hello from ns\n")
}
```

### Naming

Identifiers use `snake_case`: functions, bindings, fields, types, enum
members, and filenames (`compute_answer`, `os_platform`, `origin_x`).
`SCREAMING_SNAKE_CASE` is allowed for `lit` constants (`OS_PLATFORM_IOS`).
`ns lint` reports other spellings as errors and `ns lint_fix` rewrites them
(`fooBar` becomes `foo_bar`, `XMLParser` becomes `xml_parser`). A `use`/`mod`
module name and a `ref fn` FFI symbol are left alone. Set
`snake_case = "off"` in the `[lint]` table of `ns.mod` to allow camelCase or
PascalCase.

### Values and types

- Bind values with `let name = expression`; add `: type` when an explicit label
  is useful or required.
- Declare a global or local compile-time literal constant with
  `lit name = constant_expression`. `lit` uses the same optional type label and
  inference rules as `let`, but always requires an initializer and cannot be
  reassigned or mutated through a member/index expression.
- A `lit` initializer may contain literal values, preceding `lit` bindings,
  enum members, parentheses, casts, and pure unary or binary operators. Calls,
  ordinary `let`/`ref` values, containers, structs, blocks, and other runtime
  expressions are not allowed. Supported result types include numbers, `fp4`,
  `bool`, `str`, and enums.
- Scalar `lit` bindings remain immediate values in the interpreter rather than
  occupying writable stack slots. Native compilation evaluates global numeric,
  boolean, and enum `lit` expressions and seeds functions with the resulting
  SSA constants. Local `lit` bindings also lower to SSA constants.
- Integer literals default to `i32`; floating-point literals default to `f32`.
- Scalar types are `i8`, `i16`, `i32`, `i64`, `u8`, `u16`, `u32`, `u64`,
  `fp4`, `f32`, `f64`, `bool`, `str`, `any`, and `void`.
- `fp4` uses E2M1 in the interpreter, native code, ns_cpu, Wasm, and GPU
  shaders. Use `value as fp4` to quantize an `f32` and `value as f32` to widen
  exactly for arithmetic, comparisons, and `%.2f` format-string interpolation.
  Quantization rounds to nearest with ties to even, preserves signed zero,
  saturates overflow and infinities to ±6, and maps NaN to +6.
  A scalar, struct field, or ordinary array element occupies one byte on the
  host (or one 32-bit word in transpiled shaders).
  With `use std`, `fp4_bits` and `fp4_from_bits` access the low four bits.
  `fp4_pack([fp4])` returns a `[u8]` with even indices in the low nibble
  and zero padding at an odd tail; `fp4_pack_u32([fp4])` packs 8 elements per
  `u32` word in little-endian nibble order for GPU buffers. `fp4_unpack(bytes,
  count)` and `fp4_unpack_u32(words, count)` restore the requested number of
  elements and assert that the packed array holds them. In shaders,
  `shader_buffer_fp4` loads packed `fp4` elements from `[u32]` storage buffers
  and widens them to `f32`.
- `str` is UTF-8. Standard substring offsets are byte offsets; use `utf8_len`
  when code-point count is required. String literals decode escape sequences
  (`\n`, `\t`, `\"`, `\\`, `\u{...}`) when they become values, and `s[i]`
  reads byte `i` as an i32 code.
- Arrays use `[T]`, dictionaries use `[K: V]`, and sets use `set[T]`.
  Constructors take a capacity/count hint, for example `[u8](1024)`,
  `[str: i32](64)`, and `set[str](64)`.
- Dictionaries currently use fixed-capacity open addressing. Reading a missing
  key is an error; assigning a missing key inserts it. Membership operations
  are the builtins `has(c, k)`, `insert(s, v)` (sets), and `remove(c, k)`,
  shared by dicts and sets; each returns a bool.
- Define plain aggregate data with `struct`, aliases or unions with `type`, and
  function types with `(Args) -> Result`.
- Define a nominal integer-backed type with `enum`. Its underlying type defaults
  to `i32` and may be any builtin signed or unsigned integer type. Access members
  as `Enum.member`; enums implicitly lower to their underlying integer, while an
  integer requires an explicit `as Enum` cast.
- A union such as `type number = i32 | f64` accepts any member. Narrow or
  convert explicitly with `as`; there is no match-based union destructuring.
- `ref value` creates a mutable reference to mutable data. A copied plain value
  is independent, while refs and reference-backed containers share storage.
- `nil` is the empty reference value. Use `any` only at dynamic or FFI
  boundaries when a concrete type cannot describe the value.

```ns
struct point {
    x: f32,
    y: f32
}

enum os_platform: u8 {
    unknown = 0,
    macos,
}

type number = i32 | f64
type transform = (point) -> point

let origin = point(0, 0)
let samples = [f32](128)
let counts = [str: i32](32)
let n: number = 42
let exact = n as i32
let platform = os_platform.macos
let raw: u8 = platform

lit base = 40
lit answer: i64 = (base + 2) as i64
```

Struct literals may initialize fields either entirely by name
(`point { x: 0, y: 0 }`) or entirely by declaration order (`point { 0, 0 }`).
A single literal cannot mix named and positional fields.

### Functions, blocks, and operators

- Define functions with `fn name(args): result { ... }`. The colon before the
  result is accepted; declarations also commonly spell it as
  `fn name(args) result`.
- Functions are values and may be passed where a compatible function type is
  expected.
- Several `fn` definitions may share a name when their first parameter types
  differ. The first keeps the bare name; later ones are stored as
  `name_FirstArgType` (`length(v: float2)` becomes `length_float2`). A call
  tries the bare name, then the mangled label if the argument type does not
  match. `ref fn` FFI symbols keep their exported name.
- Blocks/closures use `{ arg, ... in ... }`, capture referenced outer values,
  and can be stored in an explicitly typed binding.
- Define external/native functions with `ref fn`; these are resolved as VM
  intrinsics or through FFI rather than implemented by an ns body.
- Overload an operator for a user type with `fn ops(operator)(...)` and provide
  `fn to_str(value) str` for formatted string conversion.
- Backtick strings interpolate expressions, for example
  `` `result = {value}` ``. A value with no built-in representation (a struct,
  and so a struct element iterated from a container) formats through a
  `fn to_str(value) str` declared for its type; resolution is by parameter
  type, so each type declares its own. Without one, such a value renders as
  `nil`.
- Supported operator families include arithmetic (`+ - * / %`), comparison,
  equality, logical (`! && ||`; `&&` and `||` short-circuit), bitwise
  (`~ & | ^ << >>`), assignment, and explicit `as` casts. Parenthesize mixed
  expressions when intent is not obvious.

```ns
type binary_op = (i32, i32) -> i32

let add: binary_op = { a, b in
    return a + b
}

fn apply(a: i32, b: i32, op: binary_op): i32 {
    return op(a, b)
}
```

### Control flow and validation

- Conditions are explicit boolean expressions: `if condition { ... } else
  { ... }`.
- Iterate ranges/generators with `for value in start to end { ... }`.
- `for v in subject { ... }` also iterates an array's elements, a string's
  bytes (as i32 codes, like `s[i]`), a set's elements, a dict's keys (read the
  value inside the body with `subject[v]`), or any struct implementing the
  iterator protocol: a `fn next(it: T) bool` that advances the struct and
  publishes the current element in its `value` field, returning false when
  drained. `next` is resolved by the subject's type, so each iterator struct
  declares its own; the subject advances in place. Dict/set iteration order
  follows the open-addressed slots and is unspecified.
- Use `loop condition { ... }` for a pre-test loop and `do { ... } loop
  condition` for a post-test loop.
- `break`, `continue`, and `return` have their usual structured-control roles.
- Use `assert condition` in tests and for executable invariants.

### Async work and tasks

Import `task` for language-level concurrency. Calling an `async fn` produces a
typed task handle; `await` suspends until it completes and yields its result.
`dispatch(queue, closure)` runs a zero-argument closure at `queue_main`,
`queue_worker`, or `queue_idle`. The module also supplies `wait`, `cancel`,
`done`, `cancelled`, and cooperative `sleep`.

Tasks are stackful and execution is coordinated by a cooperative interpreter
lock. Plain captured values are copied; refs, strings, arrays, dictionaries,
and sets share their backing storage. Shared mutable containers are not
automatically synchronized. Use await ordering or the lock/semaphore helpers in
`os`. Cancellation is cooperative, so long native calls can delay it.

```ns
use task

async fn compute(n: i32): i32 {
    sleep(1)
    return n * 2
}

fn main() {
    let pending = compute(21)
    let answer = await pending
    assert answer == 42
}
```

## Built-in library modules

Built-in declarations live in `lib/*.ns` (installed into the runtime reference
directory). Import them with `use <module>`. Read the relevant declaration file
before relying on exact signatures, constants, platform support, or ownership
rules.

| Module | Purpose and important constraints |
| --- | --- |
| `std` | Core libc/libm and string helpers: printing, basic file descriptors, math, numeric/string conversion, substring/unescape, and UTF-8 length. |
| `task` | VM-internal async task, dispatch, waiting, cancellation, status, queue, and sleep primitives. |
| `simd` | Pure-ns data types `float2`, `float3`, `float4`, `quatf`, and `mat4`, also used at shader boundaries. |
| `shader` | VM-internal transpilation of ordinary ns functions to MSL, GLSL 450, HLSL, or WGSL shader source and entry names. Shader code accepts only the supported numeric/struct subset, plus fixed-capacity local arrays (`let faces = [i32](72)`, constant length, no array parameters or returns). A `lit` folds into the generated source, and a fn a shader calls may live in a `use`d module. `shader_host_bind`/`_root`/`_invocation`/`_swap`/`_release` bind an image pair, the root words and an invocation coordinate so the interpreter can run a compute fn one invocation at a time, without a device. |
| `os` | Native time/date, file and directory operations, environment/app-data paths, recursive scans/watches, dialogs, child project launch (including a live-profiled child, with liveness and stop), device vibration, device motion (gyroscope attitude), locks, and semaphores. |
| `io` | Native image loading/saving plus GLB container read/write and decoded glTF triangle primitives (positions, normals, UVs, joints, weights, indices, and embedded base-colour images). |
| `net` | Blocking native TCP/UDP sockets, shared receive-buffer access, bulk buffer reads and raw byte sends for binary protocols, nonblocking `net_recv_try`, file sending, and socket lifecycle. File descriptors are integer handles. |
| `http` | Minimal blocking HTTP/1.1 request parsing, responses/files/status helpers, client GET, and a complete static-file server built on `net`. |
| `term` | Native raw-terminal input, dimensions, buffered byte output, file byte I/O, and startup filename access for terminal apps. |
| `audio` | Apple native music/SFX loading, playback, pause/resume/seek, volume, duration/position, and error reporting. Handles are opaque integers. Native desktop and generated Apple apps are supported. |
| `storage` | Application-local typed KV storage plus SQLite structured storage (doc/storage.md). Apple KV values use namespaced `NSUserDefaults`; Windows/Linux use an atomically replaced JSON file. Database files use the current platform SQLite library and stay in the app-data directory. |
| `view` | Application window/view lifecycle plus keyboard, pointer, gesture, clipboard, frame callback, size, scale, and GPU-device state. Wasm projects use the generated HTML canvas as the view backend; Linux uses an xdg-shell Wayland toplevel and a host without a compositor gets a no-op view. |
| `gpu` | Platform GPU access. The v2-only Nano Script surface (doc/gpu.md) treats the GPU as a processor with memory: 64-bit addresses from `gpu_malloc`, bindless u32 texture/sampler indices, one root pointer per draw/dispatch, and a triple-buffered frame ring for transient data. Per-frame CPU writes use `gpu_set_root_data` / `gpu_frame_write` or `GPU_MEM_FRAMES`; a single mapped buffer rewritten every frame races the in-flight GPU. It runs host-side headless. Apple uses Metal, Windows uses DirectX 12, Linux uses Vulkan with shaderc-compiled GLSL, and unsupported backends may return failure. |
| `ui` | Immediate-mode native UI rendering, layout, themes, input snapshots, widgets, scrolling, text editing/views, images, and renderer primitives on top of `view` and `gpu`. Wasm projects get every entry point the native library implements, drawn through a Canvas 2D backend in `ns-wasm.js` (doc/wasm.md); glyphs come from the page font stack there, so a face load fails the way a missing atlas does natively. |
| `compress` | Byte compression backed by pinned zlib 1.3.1 sources (doc/compress.md). Three framings, each with its own bound/encode/decode trio: raw deflate, zlib, and gzip. The surface is allocation-free — the caller owns both buffers and every call returns the bytes produced or a negative `COMPRESS_ERROR_*` status. Only gzip records a decoded size. Also exposes zlib's seeded `crc32`/`adler32`. Native desktop and generated Apple apps are supported. |
| `sono` | Scriptable music synthesizer (doc/sono.md). A song handle holds a tempo (bpm, swing, optional seamless loop length) and tracks; each track plays one built-in instrument — tones (`SONO_SINE` ... `SONO_LEAD`), drums (`SONO_KICK` ... `SONO_CRASH`) or game effects (`SONO_COIN` ... `SONO_BLIP`) — through its own envelope, low-pass, drive, ping-pong echo and reverb send. Notes are placed in beats with MIDI pitches through `sono_note`/`sono_slide`, a compact text notation (`sono_play(song, track, beat, "o5 c:0.5 d e [c e g]:2")`) or a step grid (`sono_steps(..., "x... x.x.")`). Rendering is offline and deterministic, into a caller-owned interleaved stereo `[f32]` or a 16-bit WAV for `audio` to play. Portable C; native desktop, Linux and generated Apple apps are supported, Wasm is not. |

`std`, `task`, and `shader` are backed by interpreter intrinsics, and `simd` is
pure Nano Script. The other feature modules are declarations backed by dynamically
loaded native libraries. Their APIs intentionally stay within the supported
FFI surface: scalars, strings, refs, arrays, small structs, and opaque numeric
or pointer handles.

Native module availability varies by host and by generated application target.
Do not assume that a module which is present in the source tree is linked into
every executable or IDE-generated app. Handle documented failure values and
check the implementation/declaration for the target platform.

## Guidance for changes

- For any Nano Script project with a graphical interface, including native
  and web apps, tools, editors, and games, build the UI with the built-in `ui`
  module (`use ui`) by default. Use it for layout, widgets, menus, HUDs,
  dialogs, and input controls. A web shell may host the canvas and start the
  runtime. Use platform-native toolkits, HTML/CSS/DOM interfaces, or external
  UI frameworks only when the project explicitly calls for them.
- Always position single-line UI text in buttons, pills, bars, badges, and
  table rows with `ui_text_v_center_y(r, y, h, font_px, font_type)` rather
  than `y + (h - font_px) * 0.5`. When placing different font faces on the
  same horizontal row (such as Chinese labels in `UI_FONT_ZH` beside numbers,
  clocks, or currency in `UI_FONT_MONO` or `UI_FONT_MAIN`), pass the same
  `(y, h)` to `ui_text_v_center_y` for each piece (or the same `y` when sharing
  `font_px`, since `ui` aligns all non-bitmap faces to a shared visual
  midline), instead of adding manual per-font Y offsets. When labels on the
  same row use different `font_px` sizes, compute `ui_text_v_center_y`
  separately for each `font_px`.

- Use reverse-Z throughout rendering: near depth 1, far/clear depth 0. Clear
  depth passes to `GPU_DEPTH_CLEAR` and test with `GPU_COMPARE_NEARER` /
  `GPU_COMPARE_NEARER_EQUAL` (`gpu`). Build clip positions and projections
  with `reverse_z_clip`, `reverse_z_clip_finite`, `reverse_z_depth` and
  `mat4_perspective_reverse_z` (`simd`; shader fns may call them) instead of
  hand-written depth math. Shadows use a positive receiver bias. Keep
  projection, depth-only passes, UI panel depth and PCSS consistent.
- Shadow blocker maps default to single-channel R16F; comparison maps use
  D16_UNORM. Keep the main perspective depth buffer floating point.
- Use `gpu_texture_create_msaa` + `gpu_pass_begin_msaa` (4× portable) for
  mobile/tile-GPU MSAA: keep MSAA color/depth attachments transient/memoryless
  with discard store actions and in-tile resolve into a single-sample texture so
  samples never spill to DRAM; pair half-resolution rendering with 4× MSAA for
  dense thin geometry on mobile; keep pixel-rate shading without steady-state
  `discard`; and clamp interpolated varyings to prevent pixel-center
  extrapolation artifacts on sub-pixel triangles.
- Preserve Nano Script's explicit, minimal, data-oriented design. Prefer a
  concrete type and a small function over hidden behavior or a generic
  abstraction.
- Give every GPU buffer allocation a stable, concrete, purpose-specific debug
  name; a slot, index, or generic placeholder such as `buffer` is not a
  sufficient name. The same rule covers the label every render pass and
  dispatch takes: it names the command encoder in a Metal or RenderDoc frame
  capture, so name the work (`"shadow depth"`, `"bloom downsample"`) rather
  than the call.
- Default per-frame GPU data to triple buffering. Small uniforms go through
  `gpu_set_root_data`; other CPU-written dynamic buffers use `gpu_frame_write`
  or `gpu_malloc(..., GPU_MEM_SHARED | GPU_MEM_FRAMES, ...)`. Do not
  `gpu_write` a single persistent buffer the GPU may still be reading. Static
  and GPU-owned storage stays one copy.
- In a visionOS immersive frame (`view_immersive_eye() >= 0`), write depth
  for every pixel that should be visible. The screen pass clears reverse-Z
  depth to 0, and the compositor treats a pixel still at 0 as empty and shows
  it black. A full-screen pass (raymarched scene, tonemap, sky) needs a
  fragment that returns a `depth: f32` field and a state with depth write on;
  sky and backgrounds write a small positive far depth, never 0. See
  `doc/gpu.md`, "Immersive frames".
- Use `lit` rather than `let` for module constants and local compile-time
  values that satisfy the literal-expression restrictions. Keep runtime or
  intentionally mutable bindings as `let`, and do not weaken `lit` validation
  merely to admit values that require evaluation at runtime.
- Follow nearby `.ns` syntax and naming; do not import syntax from Swift,
  JavaScript, Rust, or another language unless the parser already supports it.
  Use `snake_case` for identifiers. Run `ns lint` on changed sources, and
  `ns lint_fix` to settle the mechanical findings (including camelCase
  rewrites), rather than hand-formatting them. Set `snake_case = "off"` in
  `[lint]` when a project must keep another naming style.
- Put reusable pure-language code in `.ns` modules. Put platform services behind
  `lib/*.ns` declarations and FFI-loaded dynamic libraries.
- Keep the `ns` interpreter language-only. Do not link UI, terminal, view, GPU,
  network, HTTP, image, audio, or other non-language runtime features directly
  into `bin/ns`.
- When adding or changing a built-in module, update its `lib/<module>.ns`
  declaration and keep native ABI signatures FFI-safe and synchronized with the
  backend.
- Add focused `*_test.ns` or C tests for behavior changes and run `make test`.
  For an application project, at minimum run `ns test <path>` and/or `ns run`
  as appropriate.
- Never edit generated files in `bin/` as the source of a fix.
- For runtime appearance changes, ask the user to check the running app
  visually; automated tests cannot fully validate rendering and native UI.
