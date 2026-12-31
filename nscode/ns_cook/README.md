# ns_cook

Cross-platform GPU texture cooking written in Nanoscript. `ns_cook` reads the
project's `ns.mod`, selects its `[cook.<platform>]` rule, resizes and encodes
selected images, and packs NSTX v1 files for `gpu_texture_load_cooked` and UI
atlases.

```sh
make                         # bin/ns_cook, alongside bin/ns
make install                 # install launcher and .ns sources into the SDK
bin/ns_cook /absolute/project ios /absolute/project/.bin/resources
bin/ns_cook /absolute/project windows /absolute/project/.bin/win-resources
ns cook . --platform web --output .bin/site
```

`make` and `make install` include the tool. Installed sources live in
`share/nscode/ns_cook`; projects call the `ns_cook` executable beside their `ns`
executable. `NS_EXECUTABLE` may select the ns runtime explicitly. Build the native
launcher from [scripts/ns_launcher.ns](../../scripts/ns_launcher.ns) with
`make bin/ns_cook` to run it from the checkout.

On Windows, `ns upgrade` installs the full SDK including `ns_cook.exe`. Both `ns_cook.exe`
and `ns cook` accept drive-qualified paths with either separator, including
mixed separators and spaces. The same paths work with `nsc run` from a checkout.

```powershell
ns_cook "C:\Game Art" windows "C:\Game Art\.bin\resources"
ns cook "C:/Game Art" --platform windows --output "C:/Game Art/.bin/resources"
nsc run nscode/ns_cook -- "C:\Game Art" windows "D:/Staging/Game Art"
```

Use an output directory below the drive root. Drive-relative paths such as
`C:assets` and parent components (`..`) are rejected. Manifest assets are project-relative.
Use `/` in include and exclude globs.

The third argument is an already copied resource directory. The tool replaces
selected packaged images with `<original path>.nstex` only after successful
encoding, and never rewrites source assets. Outputs must be separate from
source directories; output symlink directories are rejected. Cached results
live in the input project's `.bin/.ns-cook/`, keyed by source content, manifest,
tool sources and encoder identity.

For release builds use the [shared package policy](../../doc/texture_cook.md#release-policy)
in `[cook.package]`. List offline atlas planes in `source_only` and exact
runtime data images in `allow_raw`. Enable `strict = true` to reject unmapped
images, missing platform rules and unmatched include patterns. The `web`
command uses the `wasm` and `wasm_mobile` rules together, verifies a matching
texture set and produces `bc/` and `astc/` subdirectories. It defers removing
copied inputs until both succeed. Configure the WebGPU loader to select one
variant according to device features.

Supported platforms: `ios`, `macos`, `windows`, `linux`, `android`, `visionos`,
`wasm`, `wasm_mobile` (plus Apple SDK aliases `iphoneos`, `iphonesimulator`,
`macosx`, `darwin`, `xros`, `xrsimulator`).
Supported formats: `astc_4x4`, `astc_6x6`, `bc1`, `bc3`, optionally
`srgb = true` (BC1 sRGB is unsupported). Omitted `format` defaults to `astc_4x4`
for Apple platforms, `android` and `wasm_mobile`, and `bc3` elsewhere.
The other rule keys are `max_size`, `include`, `exclude` and `quality`.
`max_size` defaults to 512 for `ios`, `android`, `visionos` and `wasm_mobile`,
and 0 (unlimited) elsewhere. Alpha stays straight and original atlas
dimensions are preserved in the NSTX header.

BC1 and BC3 are encoded inside `ns_cook`. For ASTC on Apple platforms (`ios`,
`macos`, `visionos`), `ns_cook` uses Xcode's `textureconverter` (discovered via
`xcrun --find textureconverter`, or overridden with `NS_TEXTURECONVERTER`) and
validates its single-mip KTX1 output. For `wasm_mobile`, Xcode can also be used
when `astcenc` is unavailable. Other ASTC targets use `astcenc` (from `NS_ASTCENC`, `NS_COOK_ASTCENC`, beside
`ns_cook`, or on `PATH`; build one with `bin/ns run --cpu scripts/bootstrap_astcenc.ns`).

The manifest reader supports one-line quoted string values and arrays with
`*`/`?` globs and trailing comments. It reads top-level `assets` and `source`;
without explicit assets it scans `assets` and `<source>/assets`. Missing
asset roots are skipped. Unknown cook options, unsupported formats, malformed
arrays, 16-bit data PNGs and invalid encoder output fail the build. Mesh/VAT
data and CPU-read images should be excluded from compression.

Tests:

```sh
bin/ns test nscode/ns_cook
NS_COOK_TEST_NS=$PWD/bin/ns NS_COOK_TEST_TOOL=$PWD/bin/ns_cook bin/ns run test/ns_cook_test.ns
bin/ns test --cpu nscode/ns_cook/test/integration.ns
```

The integration test uses Xcode's real `textureconverter` and skips when it is
unavailable. The Windows release also runs `scripts/release/check_windows_cook.ns`
under Wine with the staged SDK. `ns cook`, `ns run`, and `ns build`
all delegate to this tool.
