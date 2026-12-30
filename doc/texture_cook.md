# Platform texture cooking

`ns build` app packaging and generated Apple Xcode targets can replace GPU
pictures with platform-specific compressed textures. Configure valid TOML tables
in `ns.mod` (use `[cook.ios]`, rather than `[[cook:ios]]`):

```toml
[cook.ios]
format = "astc_6x6"
max_size = 512
exclude = ["res/*_mesh.png", "res/*_vat.png", "res/fonts/*"]

[cook.macos]
format = "astc_4x4"
max_size = 0
exclude = ["res/*_mesh.png", "res/*_vat.png", "res/fonts/*"]

[cook.windows]
format = "bc3"
max_size = 0
```

Platforms: `ios`, `macos`, `windows`, `linux`, `android`, `visionos`, `wasm`,
`wasm_mobile`.
Formats: `astc_4x4`, `astc_6x6`, `bc1`, `bc3`. Omitted `format` defaults to
`astc_4x4` for Apple platforms, `android` and `wasm_mobile`. The other targets
default to `bc3`. Use BC for desktop GPUs with BC support and ASTC on
compatible mobile devices and Apple silicon.
For `wasm` and `wasm_mobile`, `whole_blocks` is enabled automatically so
cooked dimensions round down to whole block multiples as required by WebGPU
mip 0. macOS ASTC requires Apple silicon; use BC3 for Intel Mac targets. These
rules do not add new native packaging or GPU backends to platforms the toolchain
does not support yet.

`max_size` limits the longest edge while preserving aspect ratio. Zero means
unlimited; omitted means 512 for `ios`, `android`, `visionos`, and
`wasm_mobile`, unlimited elsewhere.
Optional `include` and `exclude` are arrays of case-sensitive project-relative
globs; `*` also matches `/`. All PNG/JPEG/WebP/TGA/BMP files in the manifest's
`assets` are selected by default. `exclude` wins. Optional `quality` is an
astcenc preset (`fastest`, `fast`, `medium`, `thorough`, `exhaustive`; default
`medium`). `srgb = true` selects sRGB encoding and sampling; default false
preserves linear sampling. BC1 sRGB is currently unsupported.

Only ordinary GPU pictures should be selected. Exclude mesh/VAT data images,
normal maps requiring special encoding, CPU-read images and font atlases.
16-bit grayscale data images are rejected. Embedded GLB pictures are not
rewritten. Font loaders and `io_load_image` still require original image files.

## Release policy

Prefer a single GPU-ready representation per native target. Keep authoring PNG,
JPG, JPEG and WebP files in the source tree. Generate any atlases before cooking.
The optional shared policy distinguishes inputs consumed offline from images
that still need exact bytes at runtime.

```toml
assets = ["assets"]
[cook.package]
strict = true
source_only = ["assets/planes/*.png"]
allow_raw = ["assets/data/bitfield.png"]

[cook.macos]
include = ["assets/packed/rooms.png", "assets/characters/*"]

[cook.wasm]
include = ["assets/packed/rooms.png", "assets/characters/*"]

[cook.wasm_mobile]
max_size = 0
include = ["assets/packed/rooms.png", "assets/characters/*"]
```

- `source_only` removes copied atlas inputs after a successful cook.
  `allow_raw` retains CPU-read or bit-exact images. Both override the platform
  filters. A match in both lists is an error. The policy applies only to image
  files, including mixed-case extensions, and leaves adjacent manifests intact.
- With `strict = true`, a missing platform table, an unclassified image or an
  include pattern with no selected texture fails packaging. Use literal include
  paths for mandatory outputs. A single glob only requires one match.
- Without strict mode, unselected images retain the legacy source path. Missing
  platform rules leave the staging directory unchanged. Start each release
  from a fresh staging directory to avoid shipping files from an older build.

### Multi-device WebGPU releases

For a Web app with a compressed texture loader, first copy its assets into a
separate staging directory. Then run `ns cook . --platform web --output .bin/site`.
The command requires both `[cook.wasm]` (BC) and `[cook.wasm_mobile]` (ASTC).
It checks that both select the same logical images, writes
`bc/assets/packed/rooms.png.nstex` and `astc/assets/packed/rooms.png.nstex`
in this example, and removes source copies only after both encoders succeed.
It leaves shared data, manifests and explicit exceptions at their original
paths. Use matching `max_size` values when sharing one dimension table.

At startup, select one available feature from the WebGPU adapter, request
it on the device, and use that directory for startup and lazy textures.
Handle adapters without either feature explicitly, for example by decoding
BC3 to RGBA8 at upload. The cooker supplies files. The web shell owns feature
negotiation, uploads, and any fallback. Plain Wasm builds keep their development
path so apps that use image decoding continue to work.

## Build dependencies

All platforms use the Nanoscript cooker
[`ns_cook`](../nscode/ns_cook/README.md): `make` places it beside `bin/ns`,
and `make install` installs its launcher and sources:

```sh
ns_cook /absolute/project ios /absolute/project/.bin/resources
```

On macOS, ASTC for `ios`, `macos`, and `visionos` uses Xcode's bundled
`textureconverter` (discovered with `xcrun --find textureconverter`, or
overridden with `NS_TEXTURECONVERTER`) and does not require Python, Pillow, or
astcenc.

For `wasm_mobile`, a configured `astcenc` takes precedence. On macOS,
`textureconverter` also works when `astcenc` is absent. Other targets without
an applicable converter require Arm's [astcenc](https://github.com/ARM-software/astc-encoder). Build a pinned
copy with `bin/ns run --cpu scripts/bootstrap_astcenc.ns`; it writes `bin/astcenc`, which
`make install` also installs. Alternatively put `astcenc` on PATH or set
`NS_ASTCENC` to its executable. BC1 and BC3 encode in `ns_cook` itself.

The app ships neither the cooker nor the encoder. The language-only `ns`
executable does not link image or GPU libraries. Encoded results are cached
under the project's `.bin/.ns-cook/`, keyed by source contents, settings,
cooker and encoder identity. Missing dependencies or failed encoding fail the
build. Source assets are never modified.

## Packaging and loading

Native macOS app builds select `cook.macos`, Linux packaging selects
`cook.linux`. Xcode's final `Cook Textures` phase runs after Copy Resources,
selects the actual SDK (iOS simulator and device both select `ios`), and runs
before code signing. Each selected packaged `res/picture.png` becomes
`res/picture.png.nstex`; the packaged original is removed after successful
encoding. There is one base mip; mipmap generation is not yet supported.

`ui_atlas_load` automatically prefers the cooked texture. Original atlas
width and height are retained for pixel-coordinate UVs even after resizing.
For custom GPU loading, try `gpu_texture_load_cooked(source_path)` before the
usual image decode/upload; it returns a texture ID, or 0 if absent, invalid,
or unsupported. It uploads compressed blocks directly and releases CPU staging
memory. For example:

```ns
let texture = gpu_texture_load_cooked("res/cloud.png")
if texture == 0u {
    // Existing source image loader for development runs.
}
```

A picture shrunk to `max_size` is resized one channel at a time, so the colour
under fully transparent texels survives: the GPU filters straight alpha, and
blackened transparent texels would draw a dark fringe round the opaque ones.

On Metal every block-compressed texture is created in private storage and
filled by a blit, on macOS as on iOS, so the path the device uses is the one
the desktop exercises. Metal samples ASTC (Apple2 GPUs and later), ETC2/EAC
(every Apple GPU) and BC (every Mac, and iPads that report it from iOS
16.4). A format the GPU cannot sample, and PVRTC, which Apple deprecated, is
refused when the texture is created, so `gpu_texture_load_cooked` returns 0.
`test/gpu_compressed_test.ns` checks every format texel by texel on the
local GPU.

Interpreted development runs read the source tree. Native app runs use the
same staging rules as native builds. The manual Web workflow above requires
a compatible shell and leaves the development assets untouched.

To cook an already copied resource directory manually:

```sh
ns cook . --platform ios --output .bin/ios-resources
```

This command writes selected compressed textures and removes matching copied
originals. It does not copy unrelated assets. Keep its output in `.bin/` or an
external generated directory.

## NSTX v1

The runtime sidecar is a fixed 32-byte little-endian header followed by one
mip's tightly packed GPU blocks. Header: magic `NSTX`, version `u32 = 1`, GPU
pixel-format enum `u32`, cooked width/height `u32`, original width/height `u32`,
payload size `u32`. The format determines the block footprint (4 or 6) and
block size (8 bytes for BC1, otherwise 16). Payload size must exactly match
`ceil(width / block) * ceil(height / block) * block_bytes`. Readers reject
unknown versions/formats, invalid dimensions, truncation and trailing data.
