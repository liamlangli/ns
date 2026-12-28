import fs from 'node:fs';

export const ALL_WASM_PARTS = [
  'abi.js',
  'view.js',
  'xr_shaders.generated.js',
  'xr.js',
  'assets.js',
  'net.js',
  'http.js',
  'web.js',
  'host.js',
  'audio.js',
  'gpu_wgsl.js',
  'gpu_pipeline.js',
  'gpu_shaders.generated.js',
  'gpu.js',
  'ui_canvas.js',
  'ui_shaders.generated.js',
  'ui_webgpu.js',
  'ui_commands.js',
  'ui_widgets.js',
  'core.js',
];

export async function loadWasmRuntime(parts = ALL_WASM_PARTS) {
  const source = parts
    .map(part => `// --- wasm/${part} ---\n` + fs.readFileSync(new URL(`../lib/wasm/${part}`, import.meta.url), 'utf8'))
    .join('\n');
  return import(`data:text/javascript;base64,${Buffer.from(source).toString('base64')}`);
}
