// Generated sources are valid on the baseline WGSL profile. Only specialize
// the marked internal decoder when the device enabled native f16 types.
export function specializeComputeSource(source, nativeF16) {
  const portable = "unpack2x16float(word)[lane]; // ns optional shader-f16";
  if (!nativeF16 || !source.includes(portable)) return source;
  return "enable f16;\n" + source.replace(portable, "f32(bitcast<vec2<f16>>(word)[lane]);");
}

// Pixel-format layout, as lib/src/gpu.c lays it out (gpu_pixel_format, by
// its value): bytes per pixel, 0 for block-compressed formats; bytes in one
// 4x4 block of those; bytes in a row of `width` pixels; and rows of texel
// data in `height` pixel rows (one per block row). PVRTC keeps its own
// footprint. Without a device the wasm runtime has no depth-stencil format
// of its own and takes the Vulkan size.
function pixelFormatSize(format) {
  if (format >= 2 && format <= 5) return 1;
  if ((format >= 6 && format <= 14) || format === 72) return 2;
  if ((format >= 15 && format <= 31) || format === 43 || format === 44) return 4;
  if (format >= 32 && format <= 39) return 8;
  if (format >= 40 && format <= 42) return 16;
  return 0;
}
function pixelFormatBlockSize(format) {
  if (format === 45 || format === 49 || format === 50 || (format >= 61 && format <= 63)) return 8;
  if ((format >= 46 && format <= 48) || (format >= 51 && format <= 56) || (format >= 64 && format <= 71)) return 16;
  return 0;
}
function pixelFormatRowBytes(format, width) {
  const block = pixelFormatBlockSize(format);
  if (block > 0) {
    const footprint = format === 70 || format === 71 ? 6 : 4;
    return Math.max(Math.ceil(width / footprint) * block, block);
  }
  if (format === 58 || format === 60) return Math.floor(Math.max(width, 8) * 4 / 8);
  if (format === 57 || format === 59) return Math.floor(Math.max(width, 16) * 2 / 8);
  return pixelFormatSize(format) * width;
}
function pixelFormatRowCount(format, height) {
  if (format === 70 || format === 71) return Math.ceil(height / 6);
  if (pixelFormatBlockSize(format) > 0) return Math.floor((height + 3) / 4);
  if (format >= 57 && format <= 60) return Math.floor((Math.max(height, 8) + 7) / 8) * 8;
  return height;
}

// Bindings 0...6 are reserved by the portable shader prelude for textures,
// samplers and root uniforms. Storage slots start after that range.
const STORAGE_BINDING_BASE = 7;

// The root block src/ns_shader.c declares in generated WGSL, in bytes. WebGPU
// refuses a uniform binding smaller than the block the shader declares, and a
// pass may upload fewer words than that - the shader only reads the ones it
// wrote - so a root allocation is reserved and bound at the full block size and
// the upload fills its front. Keep this in step with
// NS_SHADER_ROOT_BLOCK_VEC4S.
const ROOT_BLOCK_BYTES = 256 * 16;
// gpu_compare_func order; COMPARE_AUTO (0) is always.
const COMPARE_FUNCTIONS = ["always", "never", "less", "equal", "less-equal", "greater", "not-equal", "greater-equal", "always"];
const SCREEN_DEPTH_STENCIL_FORMAT = "depth24plus-stencil8";
// Transient storage uses a fixed ring. Root uniforms use reusable pages so a
// frame can bind more roots as its draw count grows.
const FRAME_RING_BYTES = 4 * 1024 * 1024;
const ROOT_PAGE_BYTES = 128 * 1024;

// WebGPU dispatches whole workgroups. Resolve the literal size of the selected
// WGSL entry so the public API can take a logical invocation extent.
function computeWorkgroupSize(source, entry) {
  let uncommented = "", start = 0, depth = 0;
  for (let i = 0; i < source.length - 1; i++) {
    const a = source[i], b = source[i + 1];
    if (a === "/" && b === "*") {
      if (depth === 0) uncommented += source.slice(start, i) + " ";
      depth++;
      i++;
    } else if (depth > 0 && a === "*" && b === "/") {
      depth--;
      i++;
      if (depth === 0) start = i + 1;
    } else if (depth === 0 && a === "/" && b === "/") {
      uncommented += source.slice(start, i) + " ";
      i += 2;
      while (i < source.length && source[i] !== "\n" && source[i] !== "\r") i++;
      start = i;
    }
  }
  if (depth === 0) uncommented += source.slice(start);
  const declarations = /((?:@\w+(?:\s*\([^()]*\))?\s*)+)fn\s+([\p{ID_Start}_][\p{ID_Continue}]*)\s*\(/gu;
  for (const [, attributes, name] of uncommented.matchAll(declarations)) {
    if (name !== entry) continue;
    const size = attributes.match(/@workgroup_size\s*\(([^()]*)\)/)?.[1];
    if (!size) return null;
    const axes = size.trim().replace(/,$/, "").split(",").map(axis => axis.trim());
    if (axes.length > 3 || axes.some(axis => !/^(?:0[xX][\da-fA-F]+|\d+)[iu]?$/.test(axis))) return null;
    const values = axes.map(axis => Number(axis.replace(/[iu]$/, "")));
    if (values.some(value => value <= 0 || value > 0xffffffff)) return null;
    return [values[0], values[1] ?? 1, values[2] ?? 1];
  }
  return null;
}
