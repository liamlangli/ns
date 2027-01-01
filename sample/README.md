# Nanoscript samples

Start with [syntax.ns](ns/syntax.ns). Run it from the repository root.

```sh
make bin/ns shared
bin/ns run sample/ns/syntax.ns
```

Read `main` at the end of the file to follow the examples in order. The
first two calls show typed functions and recursion. The remaining functions
cover enum flags, structs and unions, dictionaries and sets, and blocks
that capture local values.

[tasks.ns](ns/tasks.ns) runs separately. It starts concurrent tasks, waits
for results with `await` and cancels a queued task.

```sh
bin/ns run sample/ns/tasks.ns
```

## Images and graphics

Run the image pair in order. [ray_sphere.ns](ns/ray_sphere.ns) maps surface
normals to RGB on the CPU. [image_copy.ns](ns/image_copy.ns) reads that PNG,
prints its dimensions and saves a copy.

```sh
bin/ns run sample/ns/ray_sphere.ns   # writes bin/sphere.png
bin/ns run sample/ns/image_copy.ns   # writes bin/copy.png
```

[gradient.ns](ns/gradient.ns) draws a fullscreen triangle with interpolated
colors. [hilbert.ns](ns/hilbert.ns) adds a fragment shader that computes
distance to the segments of a Hilbert curve. Both open a GPU window.

```sh
bin/ns run sample/ns/gradient.ns
bin/ns run sample/ns/hilbert.ns
# Generate shader code without a display.
bin/ns --shader wgsl sample/ns/gradient.ns -o bin/gradient.wgsl
```

On macOS, [frame_capture.ns](ns/frame_capture.ns) draws an indexed cube twice
and dispatches a tile scoring kernel. Run `bin/ns frame --demo`, click near the center
for [Pixel History](../nscode/ns_frame/README.md#pixel-history), or press M
to inspect the mesh. Select the last event to
[debug a compute thread](../nscode/ns_frame/README.md#compute-shader-debugger).
The same sample supports
[iPhone and iPad simulator capture tests](../nscode/ns_frame/README.md#test-with-simulator).

## Networking

Start a server from the repository root. Run its client command in a
second terminal and press Ctrl+C in the first terminal to stop the server.

[tcp_echo.ns](ns/tcp_echo.ns) listens on loopback and echoes one chunk per
client for up to 16 connections.

```sh
bin/ns run sample/ns/tcp_echo.ns
printf 'hello\n' | nc 127.0.0.1 17000
```

[http_server.ns](ns/http_server.ns) serves files under `sample/ns/` on
**all network interfaces**.

```sh
bin/ns run sample/ns/http_server.ns
curl http://127.0.0.1:18080/syntax.ns
```

## Embed Nanoscript in C

[eval.c](c/eval.c) registers a C function with the AST interpreter, evaluates
a script that calls it, then reads the returned integer in C.

```sh
make sample
bin/sample/eval                  # add(1, 2) = 3
```

## Projects

- [Gate Run](mesh/README.md) runs a multiplayer game on native and Web targets.
- [Wasm path tracer](wasm/README.md) renders a Cornell box with WebGPU compute shaders.
