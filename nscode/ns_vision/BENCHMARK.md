# NS Vision benchmark

Run either command with the installed native app.

```sh
ns vision --benchmark
ns vision --profile
```

Both flags run the same 18 cases. Plain `ns vision` starts Vision normally.
The compiler command `ns profile` is unchanged. Benchmark mode uses simulated
panels and skips desktop capture, Scope and audio.

Keep the window visible at its original size. The window closes automatically.
Each run replaces the previous report. Check that `status` is `complete`
and `cases` has 18 entries. An interrupted run retains the completed cases.

On macOS the report is written to
`~/Library/Application Support/ns_vision/ns_vision_benchmark.json`.
Presentation follows the display cadence. Metal currently returns no
per-frame GPU counters, so those fields are null.

## Windows x64

Extract the whole ZIP to a writable directory. Open PowerShell in that
directory and run either command.

```powershell
.\ns.exe vision --benchmark
.\ns.exe vision --profile
```

In Command Prompt use `ns vision --profile`. The report is saved as
`ns_vision_benchmark.json` in the working directory.

The portable package includes a Vision-only launcher (`ns.exe`), the renderer
(`ns_vision.exe`) and `assets/oxanium.nsfont`. Without a flag it opens the
interactive demo. Press 1–6 to switch views and Esc to close it. The portable
build omits the compiler SDK, desktop capture, Scope and audio.

## Building the Windows package on a Mac

Run `bin/nsc run nscode/ns_vision/scripts/build_windows_benchmark.ns` at the repository
root. It uses the Windows release builder image with Apple's `container`,
MSVC, Wine and Windows SDK FXC. It builds a private SDK and publishes nothing.
The output is `bin/vision-benchmark/ns_vision_windows_x64.zip`. Set
`NS_STAGE_ONLY=1` to assemble just the portable renderer sources for inspection.

The build compiles generated shader stages to stripped DXBC, relinks Vision
with shader keys, checks both executables and the packed font for source
content, and tests both flags under Wine. A builder without a DX12 device
can verify startup through the `gpu_unavailable` report. Actual timings
require a DX12 device. The binaries and shader bytecode can be disassembled.

## Measurements

Each of 1920×1080, 2560×1440 and 3840×2160 is an internal scene target.
The window and postprocessing output stay fixed at the reported output size.
Cases cover Void, Light, Warehouse and Storm Meadow, plus the meadow facing
the sun and looking down into the grass with wide FOV. Each case discards
30 warmup frames, then measures 180 frame intervals. Animation advances by
a fixed 1/90 s per rendered frame. On Windows, benchmark mode disables DX12
VSync and enables timestamp queries.

- `fps` uses elapsed frame intervals. `over_90hz_budget` counts frames longer
  than 1000/90 ms.
- `frame_ms` measures callback-to-callback intervals including presentation.
  `cpu_render_ms` measures host time spent recording the render work, including
  any blocking inside it.
- `gpu_ms` measures GPU command execution. Results arrive a few frames later
  when a frame slot is reused. `present_ms` and `fence_wait_ms` measure host
  waits. These measurements can overlap. Do not add them.
- A missing GPU timestamp is excluded and reduces `gpu_samples`. All three
  device-related fields are null if no timestamp is available.
