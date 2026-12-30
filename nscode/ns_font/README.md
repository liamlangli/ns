# ns_font

Pure Nanoscript BMFont signed distance field atlas generator with GPU compute
acceleration (Metal/Vulkan/DX12/WebGPU via `gpu`/`shader`) and automatic CPU
fallback. The generator and its parity checks use the Nanoscript SDK.

## Features

- Pure Nanoscript font parsing: TrueType (`glyf`/`loca`), OpenType CFF (`CFF `
  Type 2 CharStrings), and `WOFF1` (via `lib/compress` zlib inflate).
- Exact kerning extraction: OpenType `GPOS` (`PairPos` Format 1/2, `Extension`
  LookupType 9) and legacy `kern` Format 0.
- Full distance field modes: `msdf`, `sdf`, `psdf`, and `mtsdf` with shape
  normalization, `edgeColoringSimple`, pseudo-distance extension, scanline
  nonzero-fill sign correction, and MSDF error correction.
- GPU compute acceleration (`cs_msdf_eval`, `cs_msdf_correct`) transpiled and
  AOT-folded during `ns build`, with automatic CPU fallback (`--cpu` to force
  CPU, `--gpu` to require GPU).
- Exact `ShelfPacker` layout (`--smart-size`, `--pot`, `--square`, `--rot`,
  `--border`, `--texture-padding`).
- Pure Nanoscript lossless image encoders: RGBA8 PNG (`lib/compress`) and
  lossless WebP (`VP8L`, RFC 9649 with SubtractGreen, LZ77, and canonical
  Huffman coding).
- Metadata and debug outputs: compact zlib-compressed `.nsfont` (single file
  with embedded atlas image), BMFont JSON, XML (`.fnt`), text (`.fnt`), SVG
  vector debug (`--vector`), and reusable config files (`--reuse`).
- Built-in `zh_cn` charset preset (`charset/en_common.txt` +
  `charset/zh_cn_3500.txt`).

## Usage

```sh
ns font [options] <font-file>
```

Common examples:

```sh
# Default: JSON metadata + lossless WebP MSDF atlas using GPU compute
ns font ./Lato.ttf

# PNG output with custom path and font size
ns font -f json --image-type png -s 64 -o ./dist/Lato ./Lato.ttf

# Simplified Chinese preset (3,600 ASCII + CJK glyphs)
ns font -c zh_cn -o ./dist/zh ./ArialUnicode.ttf

# Choose field type: msdf | sdf | psdf | mtsdf
ns font -t mtsdf --image-type png -o ./dist/Lato ./Lato.ttf

# Force CPU evaluation or save reusable config + SVG debug
ns font --cpu -v -u ./lato.cfg -o ./dist/Lato ./Lato.ttf

# Compact single-file .nsfont (default: zlib metadata + lossless MSDF-RC image)
ns font -f nsfont -c zh_cn -o ./dist/zh ./ArialUnicode.ttf

# Pack existing .glyphs/.json/.nsfont + image into lossless MSDF-RC .nsfont
ns font --pack ./cjk.glyphs -o ./cjk.nsfont

# Embed PNG or WebP explicitly instead of MSDF-RC
ns font -f nsfont --image-type png -c zh_cn -o ./dist/zh ./ArialUnicode.ttf

# Pack multiple named faces into one combined atlas (e.g. latin_mono)
ns font \
  --face FONT_MAIN=./Lato.ttf \
  --face FONT_MONO=./GoogleSansCode-Regular.otf \
  -f nsfont --image-type png --pot --square -m 512,512 -p 2 -b 2 -s 42 -r 4 --gpu \
  -o lib/assets/latin_mono
```

## Testing

```sh
bin/ns lint nscode/ns_font/src nscode/ns_font/test
bin/ns test nscode/ns_font
bin/ns build nscode/ns_font
bin/ns test --cpu nscode/ns_font/test/parity.ns
```

The [parity test](test/parity.ns) runs the built `ns font` CLI with CPU and
GPU evaluation. It compares glyph metadata, distance errors and silhouette
overlap for MSDF, SDF and PSDF. It also checks that lossless WebP and PNG
decode to identical RGB values in every MSDF glyph. With Arial Unicode
installed on macOS it compares the `zh_cn` preset metadata as well.

Set `FONT_PARITY_FILE` to choose a local font. The test otherwise looks for
Lato in `$HOME/os/font/public/font`, then a system font. For comparison with
saved reference output, set `FONT_REF_DIR` to the directory containing matching
JSON and PNG pairs such as `Lato.json` and `Lato.png`. Use the suffixes `_sdf`
and `_psdf` for single-channel pairs. For the Chinese preset,
`Arial Unicode.json` replaces the CPU baseline.
