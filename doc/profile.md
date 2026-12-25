# Profiling

`ns` records whole-run profiles from `src/ns_profile.c` when invoked with
`ns profile [path]` or `--profile` on another command (such as
`ns build --profile`).

At exit, the recorder writes:

- `bin/ns.profile` — text aggregates (`ns-profile-v6`: per-symbol inclusive and
  exclusive timings, thread table, and folded flamechart stacks), and
- `bin/ns.profile.tl` (or zlib-compressed `bin/ns.profile.tl.z` when `compress`
  is available) — a compact binary timeline blob.

It also prints a colored hot-path summary to stdout.

## Commands

```sh
ns profile [path]          # run like `ns run` with profiling enabled
ns --profile hot.ns        # profile a standalone script
ns build --profile --force # profile compiler phases (compiler::* scopes)
```

Scopes shorter than `0.05 ms` remain in the function and flame aggregates but
are omitted from the binary timeline so hot leaf helpers cannot balloon the
report on disk.

## Timeline record format

Each event in the `.tl` blob is a 20-byte little-endian record:

```text
u8 kind, u8 depth, u16 thread, u16 sym, u16 pad,
i32 start_us, i32 elapsed_us, i32 self_us
```

## Tests

- `test/ns_profile_test.c` — recorder aggregates, timeline retention, id-based
  scopes, and per-thread stack parking/restoration.
- `test/ns_cpu_test.c` — `ns_cpu` records balanced scopes only while profiling.
- `test/ns_profile_test.sh` — CLI behavior and `ns-profile-v6` report contents.
