import assert from 'node:assert/strict';
import { readFile, readdir } from 'node:fs/promises';
import { brotliDecompressSync, gunzipSync } from 'node:zlib';

const html = await readFile('dist/index.html', 'utf8');
assert.match(html, /<link rel="icon" href="favicon\.png">/);
assert.deepEqual(await readFile('dist/favicon.png'), await readFile('assets/ns_vision.png'));
assert.match(html, /<div id="loading"[^>]*><\/div>/, 'Loading overlay must contain no visible text.');
assert.match(html, /#loading::after\{[^}]*background:#fff/);
assert.match(html, /#loading\[hidden\]\{display:none\}/);
assert.ok(!html.includes('id="status"'), 'No visible textual loading/error panel.');
assert.ok(html.includes('assets/app.js') && html.includes('rel="preload"'));

const expectedAssets = [
  'demo.nsc',
  'meadow.mp3',
  'north-of-home.mp3',
  'app.js',
  'app.js.gz',
  'icon_avp.webp',
  'icon_settings.webp',
  'oxanium.nsfont',
  'pingfang_sc.nsfont',
  'roboto.nsfont',
];
assert.deepEqual((await readdir('dist/assets')).sort(), expectedAssets.sort());

const demoNsc = await readFile('dist/assets/demo.nsc');
assert.deepEqual([...demoNsc.subarray(0, 6)], [0x4e, 0x53, 0x43, 0x50, 0x55, 0x00], 'dist/assets/demo.nsc must be a valid NSCPU image.');

for (const file of ['index.html', 'liamlangli.wasm', 'assets/app.js']) {
  assert.deepEqual(gunzipSync(await readFile('dist/' + file + '.gz')), await readFile('dist/' + file));
}
const wasmRaw = await readFile('dist/liamlangli.wasm');
const wasmGz = await readFile('dist/liamlangli.wasm.gz');
const wasmBr = await readFile('dist/liamlangli.wasm.br');
assert.deepEqual(brotliDecompressSync(wasmBr), wasmRaw);
assert.ok(wasmBr.length < wasmGz.length, `Expected brotli (${wasmBr.length}) < gzip (${wasmGz.length}).`);

const first = (await readFile('dist/assets/app.js.gz')).length
  + (await readFile('dist/liamlangli.wasm.gz')).length
  + (await readFile('dist/assets/oxanium.nsfont')).length;
assert.ok(first < 276 * 1024, `Critical scene payload must remain below 276 KiB, got ${first}.`);

const app = await readFile('dist/assets/app.js', 'utf8');
assert.ok(!/\bfrom\s*["']\.\.?\//.test(app), 'Production JS must be self-contained.');
assert.ok(!app.includes('warehouse_floor.webp') && !app.includes('warehouse_wall.webp'), 'Production JS must not reference removed Warehouse WebP atlases.');

// Verify WASM actually decodes and uploads the primary MSDF font atlas.
const { NSBrowserRuntime } = await import('../bin/wasm/ns-wasm.js');
const prevGPUTextureUsage = globalThis.GPUTextureUsage;
const prevGPUBufferUsage = globalThis.GPUBufferUsage;
const prevFetch = globalThis.fetch;
try {
  globalThis.GPUTextureUsage = { COPY_SRC: 1, COPY_DST: 2, TEXTURE_BINDING: 4, STORAGE_BINDING: 8, RENDER_ATTACHMENT: 16 };
  globalThis.GPUBufferUsage = { COPY_SRC: 4, COPY_DST: 8, INDEX: 16, VERTEX: 32, UNIFORM: 64, STORAGE: 128, INDIRECT: 256 };
  const oxaniumBytes = new Uint8Array(await readFile('dist/assets/oxanium.nsfont'));
  globalThis.fetch = async (url) => {
    if (url === 'assets/oxanium.nsfont') {
      return new Response(oxaniumBytes, { status: 200 });
    }
    return new Response('not found', { status: 404 });
  };
  const textures = new Map();
  const uploads = [];
  const meadowShaders = new Set();
  const meadowRenderShaders = new Set();
  const meadowRenderEntries = [
    'vs_storm_grass_near', 'fs_storm_grass_near', 'fs_storm_grass_near_fade',
    'vs_storm_grass_far', 'fs_storm_grass_far', 'fs_storm_grass_far_fade',
    'vs_storm_terrain', 'fs_storm_terrain',
  ];
  const canvas = { clientWidth: 1600, clientHeight: 900, width: 1600, height: 900, style: {}, addEventListener() {}, setAttribute() {} };
  const rt = new NSBrowserRuntime(canvas);
  let meadowDraws = 0;
  const passStub = {
    setPipeline() {},
    setBindGroup() {},
    setViewport() {},
    setScissorRect() {},
    setStencilReference() {},
    setIndexBuffer() {},
    draw() {},
    drawIndexed() {},
    drawIndirect() {},
    drawIndexedIndirect(commands, offset) {
      assert.ok(commands && offset % 4 === 0 && offset + 20 <= commands.size);
      meadowDraws++;
    },
    dispatchWorkgroups() {},
    end() {},
  };
  rt.context = {
    getCurrentTexture() {
      return { width: 1600, height: 900, format: 'rgba8unorm', createView() { return {}; } };
    },
    configure() {},
    getConfiguration() { return { format: 'rgba8unorm' }; },
  };
  rt.device = {
    limits: { maxStorageBuffersPerShaderStage: 8, maxBindingsPerBindGroup: 1000 },
    createTexture(desc) {
      const tex = { label: desc.label, width: desc.size[0], height: desc.size[1], destroy() {}, createView() { return {}; } };
      textures.set(desc.label, tex);
      return tex;
    },
    createBuffer(desc) { return { size: desc.size, destroy() {} }; },
    createShaderModule({code}) {
      for (const entry of ['cs_storm_seed_bake', 'cs_storm_grass_animate', 'vs_storm_grass_near', 'vs_storm_grass_far']) {
        if (!code.includes(`fn ${entry}(`)) continue;
        meadowShaders.add(entry);
        if (entry.startsWith('cs_')) {
          assert.match(code, /@workgroup_size\(8,\s*8,\s*1\)/);
          assert.match(code, /\bpack2x16float\(/);
        } else {
          assert.match(code, /\bunpack2x16float\(/);
        }
        for (const [, name] of code.matchAll(/\b(\w+_root_f32)\(/g)) {
          assert.ok(code.includes(`fn ${name}(`), `${entry} missing ${name}`);
        }
      }
      for (const entry of meadowRenderEntries) {
        if (!code.includes(`fn ${entry}(`)) continue;
        meadowRenderShaders.add(entry);
        assert.ok(code.includes('@interpolate(perspective, centroid)'), `${entry} missing centroid interpolation for mobile MSAA`);
        if (entry !== 'vs_storm_terrain' && !entry.startsWith('fs_storm_grass_far')) {
          assert.ok(code.includes('storm_safe_norm'), `${entry} missing storm_safe_norm helper`);
        }
        if (entry.startsWith('fs_')) {
          assert.ok(code.includes('fn storm_channel(') && /c\s*>=\s*0\.0/.test(code), `${entry} missing finite/clamped storm_grade guard`);
        }
      }
      return {};
    },
    createComputePipeline() { return { getBindGroupLayout() { return {}; } }; },
    async createComputePipelineAsync() { return { getBindGroupLayout() { return {}; } }; },
    createSampler() { return {}; },
    createRenderPipeline() { return { getBindGroupLayout() { return {}; } }; },
    async createRenderPipelineAsync() { return { getBindGroupLayout() { return {}; } }; },
    createBindGroup() { return {}; },
    createCommandEncoder() {
      return {
        beginRenderPass() { return passStub; },
        beginComputePass() { return passStub; },
        finish() { return {}; },
      };
    },
    queue: {
      writeBuffer() {},
      writeTexture(dst, data, layout, size) {
        let rgbAbove128 = 0;
        for (let i = 0; i < data.length; i += 4) {
          if (data[i] > 128 || data[i + 1] > 128 || data[i + 2] > 128) rgbAbove128++;
        }
        uploads.push({ label: dst.texture.label, size: [...size], byteLength: data.length, rgbAbove128 });
      },
      submit() {},
    },
  };
  await rt.preloadFiles(['assets/oxanium.nsfont']);
  const wasmModule = await WebAssembly.compile(await readFile('dist/liamlangli.wasm'));
  rt.loadShaders(wasmModule);
  const instance = await WebAssembly.instantiate(wasmModule, rt.importsFor(wasmModule));
  rt.instance = instance;
  rt.memory = instance.exports.memory;
  rt.usesGPU = true;
  assert.equal(typeof instance.exports.set_hdr_output, 'function');
  assert.ok(app.includes('dynamic-range: high') && app.includes('extended'),
    'Use ns with WebGPU HDR support (2561b4d or newer) to preserve automatic HDR output.');
  assert.ok(app.includes('rg11b10ufloat-renderable') && app.includes('rg11b10ufloat'),
    'Production JS must enable renderable RG11B10F HDR targets.');
  instance.exports.__ns_init();
  instance.exports.main();
  assert.equal(meadowShaders.size, 4);
  assert.equal(meadowRenderShaders.size, 8);

  const previewMeta = [...rt.shaders.values()].find(s => s.name === 'fs_env_preview');
  assert.ok(previewMeta && previewMeta.wgsl.length < 20000,
    `Expected compact fs_env_preview WGSL (<20000 bytes), got ${previewMeta?.wgsl?.length}.`);

  instance.exports.frame(0, 1600, 900);
  instance.exports.frame(16, 1600, 900);
  instance.exports.frame(32, 1600, 900);
  instance.exports.frame(48, 1600, 900);
  assert.ok(meadowDraws > 0, 'The meadow must issue indexed indirect draws through the SDK.');
  await rt.waitForPrewarm(2);
  assert.ok(rt.pipelineTasks.length > 0, 'Expected async pipeline prewarm tasks to be enqueued.');
  const taskLabels = new Set(rt.pipelineTasks.map(t => t.label));
  assert.ok(taskLabels.has('ns:render:vs_vision+fs_vision'), 'Expected vs_vision+fs_vision screen pipeline prewarm.');
  assert.ok(taskLabels.has('ns:render:vs_vision+fs_env_preview'), 'Expected vs_vision+fs_env_preview screen pipeline prewarm.');

  const beforeSync = rt.getPipelineProfile().syncFallbacks;
  rt.viewImport('view_on_key_action', [rt.activeView, 69, 0, 0]);
  instance.exports.frame(64, 1600, 900);
  instance.exports.frame(80, 1600, 900);
  assert.equal(rt.getPipelineProfile().syncFallbacks, beforeSync, 'Opening App launcher must not trigger sync pipeline fallbacks.');

  rt.viewImport('view_on_key_action', [rt.activeView, 83, 0, 0]);
  instance.exports.frame(96, 1600, 900);
  instance.exports.frame(112, 1600, 900);
  assert.equal(rt.getPipelineProfile().syncFallbacks, beforeSync, 'Opening Spaces launcher must not trigger sync pipeline fallbacks.');

  instance.exports.set_environment(2);
  instance.exports.frame(128, 1600, 900);
  instance.exports.frame(144, 1600, 900);
  instance.exports.set_environment(0);
  instance.exports.frame(160, 1600, 900);
  instance.exports.frame(176, 1600, 900);
  assert.equal(rt.getPipelineProfile().syncFallbacks, beforeSync, 'Switching spaces must not trigger sync pipeline fallbacks.');
  instance.exports.set_environment(3);
  instance.exports.advance_environment_blend(1.0);

  const {audio_volume, set_audio_volume} = instance.exports;
  assert.deepEqual([0, 1, 2].map(i => audio_volume(i)), [1, Math.fround(0.4), Math.fround(0.55)]);
  const settingsPath = 'liamlangli_vision/settings.txt';
  const {menu_option_count, menu_value_index, menu_apply, active_camera_d} = instance.exports;
  const cameraRow = 2;
  assert.equal(menu_option_count(cameraRow), 2);
  assert.equal(menu_value_index(cameraRow), 1, 'Panini should be the default camera.');
  assert.equal(active_camera_d(1, 16 / 9), 1);
  menu_apply(cameraRow, 0);
  assert.equal(active_camera_d(1, 16 / 9), 0, 'Perspective should disable the lens warp.');
  const perspective = rt.virtualFiles.get(settingsPath);
  assert.match(perspective, /^camera 0$/m);
  menu_apply(cameraRow, 1);
  assert.equal(active_camera_d(1, 16 / 9), 1);
  rt.virtualFiles.set(settingsPath, perspective);
  instance.exports.load_settings();
  assert.equal(menu_value_index(cameraRow), 0, 'Reload the saved camera mode.');
  rt.virtualFiles.set(settingsPath, 'fov 2.8\ncamera 1\n');
  instance.exports.load_settings();
  assert.ok(Math.abs(instance.exports.camera_fov() - 145 * Math.PI / 180) < 0.0001);
  menu_apply(cameraRow, 0);
  assert.equal(instance.exports.camera_fov(), Math.fround(2.1));
  rt.virtualFiles.set(settingsPath, 'camera 1\nfov 0.9\n');
  instance.exports.load_settings();
  menu_apply(cameraRow, 1);
  rt.virtualFiles.set(settingsPath, 'effects_volume 1.0\n');
  instance.exports.load_settings();
  assert.equal(audio_volume(2), Math.fround(0.55));
  rt.virtualFiles.set(settingsPath, 'effects_volume 0.25\n');
  instance.exports.load_settings();
  assert.equal(audio_volume(2), 0.25);
  set_audio_volume(2, 1);
  instance.exports.save_settings();
  set_audio_volume(2, 0);
  instance.exports.load_settings();
  assert.equal(audio_volume(2), 1);
  set_audio_volume(1, -0.1);
  set_audio_volume(2, 0.75);
  set_audio_volume(0, 1.5);
  assert.deepEqual([0, 1, 2].map(i => audio_volume(i)), [1, 0, 0.75]);

  const oxTex = textures.get('assets/oxanium.nsfont');
  assert.ok(oxTex, 'Expected assets/oxanium.nsfont texture to be created in WASM.');
  assert.equal(oxTex.width, 293);
  assert.equal(oxTex.height, 275);
  const oxUpload = uploads.find(u => u.label === 'assets/oxanium.nsfont');
  assert.ok(oxUpload, 'Expected assets/oxanium.nsfont MSDF atlas bytes to be uploaded.');
  assert.equal(oxUpload.byteLength, 293 * 275 * 4);
  assert.ok(oxUpload.rgbAbove128 > 0, 'Expected non-zero MSDF texel values (RGB > 128).');
} finally {
  if (prevGPUTextureUsage === undefined) delete globalThis.GPUTextureUsage;
  else globalThis.GPUTextureUsage = prevGPUTextureUsage;
  if (prevGPUBufferUsage === undefined) delete globalThis.GPUBufferUsage;
  else globalThis.GPUBufferUsage = prevGPUBufferUsage;
  if (prevFetch === undefined) delete globalThis.fetch;
  else globalThis.fetch = prevFetch;
}

console.log(`PASS: text-free CSS loader, self-contained bundle, gzip + brotli (q=11) round-trips, WASM MSDF font upload, and ${(first / 1024).toFixed(1)} KiB gzip / ${((first - wasmGz.length + wasmBr.length) / 1024).toFixed(1)} KiB br critical payload.`);
