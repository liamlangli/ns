Nanoscript
----------
> A gpu-oriented programming language.

Built for high-performance program development by pairing simple, low-nesting
data structures (plain value structs, flat arrays, explicit concrete types)
with a compiler and shader transpiler (`MSL` / `GLSL` / `HLSL` / `WGSL`,
native AOT, Wasm, and GPU-parallel `nsc`) designed to unlock full GPU
performance. See [doc/README.md](doc/README.md) for the full documentation.

## Install

**macOS / Linux**

```sh
curl -fsSL https://liamlangli.com/ns/install.sh | sh
```

**Windows (PowerShell)**

```powershell
irm https://liamlangli.com/ns/install.ps1 | iex
```

The installers put the SDK in `~/.ns` and add `~/.ns/bin` to `PATH`. Prebuilt
releases cover macOS arm64, Linux x86_64 and Windows x86_64; other hosts [build
from source](doc/build.md). The bootstrap downloads and checks `ns-core`, then
runs the bundled [Nanoscript installer](scripts/install.ns) to install the full
SDK (`ns-core`, `ns-tool`, shared `ns-asset`, and `ns-rt`) plus post-install
font generation. On Linux, install `zstd` if your `tar` needs it to unpack the
archive. Set `NS_CORE=1` to install only `ns-core`. Once installed, `ns upgrade`
updates the full SDK (reusing unchanged `ns-asset` and `ns-rt`), and `ns upgrade
--core` updates only `ns-core`.

## Run and build

`ns run` and `ns build` follow the project's `ns.mod` settings.
By default, `ns` and `nsc` write project outputs to `.bin/`. Use `-o` to
choose a different output path. Lens skips `.bin/` when scanning a workspace.
[`nsc`](nsc/README.md) shares the `ns` REPL, installed apps, project
commands and Web development server. Its self-hosted compiler emits NSCPU
images for local execution and WGSL for Web builds.

```sh
nsc                       # interactive REPL
nsc lens                  # open the installed editor
nsc run                   # project default, including the Web server
nsc run --port 9002 web   # named Web target
nsc run main.ns
nsc run --cpu main.ns -- --size 256
nsc build main.ns
nsc run .bin/main.nsc
```

See the [sample guide](sample/README.md) for runnable language examples,
GPU shaders, networking and embedding Nanoscript in C.

## Multiplayer

Use `net_mesh` for 2–8 player games. Each pair tries a direct connection and
can fall back to the shared [ns_relay](nscode/ns_relay/README.md). The same
Nanoscript API runs on native UDP and browser WebRTC. A new game needs a
unique game ID. Share the invitation code only with the other players.

```ns
use net_mesh

let room = net_create("studio.my_game")
// On another machine use net_join("studio.my_game", code).
```

Call `net_poll(ref room)` every frame. See the [API](doc/net_mesh.md) and
[Gate Run](sample/mesh/README.md) for a complete playable example.
The [public relay dashboard](https://relay.liamlangli.com/) shows live
membership, forwarded traffic and [anonymous event history](nscode/ns_relay/activity.md).
Its [Nanoscript frontend](nscode/ns_relay/dashboard/src/main.ns) compiles
to WebAssembly. The controls, scrolling and charts use `ui` and `ui_icons`
on a single WebGPU canvas. The monitor starts in English. Select **中文**
in the upper right to switch languages. See the [build and release steps](nscode/ns_relay/README.md#dashboard-releases).

## Syntax
```swift
// this is a comment

// use modules
use std
use simd

// define a variable
let a = 1 // default int literal type is i32; default float literal type is f32
let pi: f64 = 3.141592653
let hello: str = "hello world" // string literal

// define compile-time literal constants (global or local)
lit answer = 6 * 7
lit precise: f64 = answer as f64

// operators (see doc/operators.md for the full set)
let ready = true
let blocked = !ready              // unary logical not
let go = ready && !(a == 0)       // negate a compound expression
let delta = -(a + 1)              // arithmetic negation of a group
let low = a & ~1                  // bitwise not: clear the low bit

// define a function
fn add(a: f64, b: f64): f64 {
    return a + b
}

// define a struct
struct point {
   x: f32,
   y: f32
}

// define a nominal enum; the underlying integer type defaults to i32
enum os_platform: u8 {
    unknown = 0,
    macos,
}

let platform = os_platform.macos
let raw: u8 = platform
let restored = raw as os_platform

// The last expression of a non-void function supplies its result.
// An explicit return still exits the function immediately.
fn twice(n: i32) i32 {
    n * 2
}

// A match evaluates its subject once and runs only the selected block.
// A comma groups constant patterns. Each arm has its own local scope.
enum direction: u8 { left, right, up, down }

fn axis(d: direction) i32 {
    match d {
        direction.left, direction.right { 1 }
        direction.up, direction.down { 2 }
    }
}

// In a value context the last expression of the arm supplies the value.
// A return inside the arm exits score, skipping the addition below.
fn score(n: i32) i32 {
    let points = match n {
        0 { return 0 }
        1 { 10 }
        else {
            let bonus = twice(n)
            10 + bonus
        }
    }
    points + 1
}

// Both for and match use .. for a closed range and ..< for a half-open range.
for i in 1 .. 3 { print(`{i}`) }   // 123
for i in 1 ..< 3 { print(`{i}`) }  // 12

// Match bounds must be integer constants. Empty and overlapping patterns
// are compile errors. A closed range may contain a single value.
fn grade(score: i32) str {
    match score {
        0 ..< 60 { "F" }
        60 ..< 70 { "D" }
        70 ..< 80 { "C" }
        80 ..< 90 { "B" }
        90 .. 100 { "A" }
        else { "invalid" }
    }
}

// A standalone match can perform actions without producing a value.
// Control continues after the match without a break.
let command = "forward"
let speed = 0
match command {
    "forward", "go" { speed = 1 }
    "back" { speed = -1 }
    else { speed = 0 }
}

// Enum matches must cover every member or include else. Integer and
// string matches need else in value contexts, including function tails.
// All arms that produce a value must agree on its type. Void functions
// discard the final expression. Shaders support integer and enum matches.

// operator override
fn ops(+)(lhs: point, rhs: point): point {
    return point(lhs.x + rhs.x, lhs.y + rhs.y)
}

// to string fn
fn to_str(p: point): str {
    return `{p.x}, {p.y}`  // str formatter
}

// same-name fns: later defs are stored as name_FirstArgType
fn length(v: float3) f32 { return sqrt((v.x * v.x + v.y * v.y + v.z * v.z) as f64) as f32 }
fn length(v: float2) f32 { return sqrt((v.x * v.x + v.y * v.y) as f64) as f32 }

let point_a = point(0, 0)
let point_b = point(1, 1)
print(`{point_a + point_b}\n`) // use the operator override, prints 1.00, 1.00

// typealias
type number = f32

// union type: a value may be any one of the member types
type num = i32 | f64
let some_num: num = 1       // holds an i32
let other_num: num = 3.14d  // holds an f64
let n = some_num as i32     // narrow to a member with `as`

// block[closure]
// define a block or fn type
type op_fn = (i32, i32) -> i32

fn sub(a: i32, b: i32): i32 {
    return a - b
}

fn do_op(a: i32, b: i32, op: op_fn): i32 {
    return op(a, b)
}

// define an asynchronous function
async fn twice(n: i32): i32 {
    return n * 2
}

fn main() {
    // define a block
    let add_op: op_fn = { a, b in
        return a + b
    }
    let ret_add = do_op(1, 2, add_op)
    let ret_sub = do_op(2, 1, sub)
    print(`1 + 2 = {ret_add}\n`)
    print(`2 - 1 = {ret_sub}\n`)

    let pending = twice(21)
    let value = await pending
    print(`answer = {value}\n`)
}
```
