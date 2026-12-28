// Only compiler emitters and the SDK's generated build products contain
// backend code. The typed project and SDK shader sources are checked too.
import { readdir, readFile } from 'node:fs/promises'
import { join, relative, sep } from 'node:path'
import { fileURLToPath } from 'node:url'

const root = fileURLToPath(new URL('../', import.meta.url))
const excluded = new Set(['.git', 'bin', 'build', 'dist', 'node_modules', 'third_party'])
const emitters = new Set([
  'src/ns_shader.c', 'include/ns_shader_dx.h', 'src/ns_wgsl.c',
  'nsc/shader_bundle.ns', 'nsc/shader_dx.ns', 'nsc/shader_ir.ns', 'nsc/shader_portable.ns', 'nsc/wgsl.ns',
])
// These test the language grammars themselves, including invalid input.
const compilerTests = new Set(['test/ns_wgsl_test.c', 'test/ns_shader_test.c'])
const sdkOutputs = new Set([
  'lib/include/ns_sdk_shaders.generated.h',
  'lib/wasm/gpu_shaders.generated.js',
  'lib/wasm/ui_shaders.generated.js',
  'lib/wasm/xr_shaders.generated.js',
])
const shaderFile = /\.(wgsl|msl|metal|glsl|gles|glslinc|hlsl|hlsli|shader|fx|vert|frag|comp|geom|tesc|tese|spv|metallib|dxil|dxbc)$/i
const sourceFile = /\.(ns|[cm]?[jt]sx?|html|[cm]|cc|cpp|cxx|mm|h|hpp|swift|txt|md|py|sh|ps1)$/i
const shaderCode = /@(?:vertex|fragment|compute)\s+(?=@|fn\b|\\n)|\b(?:kernel|fragment|vertex)\s+\w+\s+\w+\s*\(|@(?:group|workgroup_size)\s*\(|\[\s*numthreads\s*\(|\bSV_(?:Position|Target\d*|DispatchThreadID)\b|\bgl_(?:Position|FragColor|GlobalInvocationID)\b|#\s*(?:version\s+\d{3}|include\s*<metal_stdlib>)/
const violations = []
async function checkTree(dir) {
  for (const f of await readdir(dir, { withFileTypes: true })) {
    const path = join(dir, f.name)
    if (f.isDirectory() && !excluded.has(f.name) && !f.name.startsWith('.')) await checkTree(path)
    if (!f.isFile()) continue
    const name = relative(root, path).split(sep).join('/')
    if (shaderFile.test(f.name)) violations.push(name)
    if (!sourceFile.test(f.name) || emitters.has(name) || compilerTests.has(name)) continue
    let source = await readFile(path, 'utf8')
    if (sdkOutputs.has(name)) {
      if (!source.startsWith('// Generated from lib/shaders by ns_shader.')) violations.push(name)
      continue
    }
    // D3D12 diagnoses foreign sources by looking for individual language tokens.
    if (name === 'lib/src/gpu.dx12.c') source = source.replace(/strstr\(src, "[^"\n]+"\)/g, '')
    // Assertions check the generated entry point signatures.
    if (name === 'nsc/test/shader_compiler_test.ns') source = source.replace(/^assert !?sct_contains\(.*$/gm, '')
    if (name.startsWith('test/') && name.endsWith('.sh')) source = source.replace(/grep -a?q '[^'\n]+'/g, '')
    // Lexer tests use incomplete attribute lists without bodies.
    if (name === 'test/ns_wasm_runtime_test.mjs') source = source.replace(/@workgroup_size\([\d, ]+\) fn \w+\((?=\n|`)/g, '')
    if (name !== 'lib/shader.ns' && /\bshader_transpile_wgsl\s*\(/.test(source)) violations.push(name)
    const match = shaderCode.exec(source)
    if (match) violations.push(name + ':' + source.slice(0, match.index).split('\n').length)
  }
}

await checkTree(root)
if (violations.length) throw Error('Use ns_shader for project shaders in ' + violations.join(', '))
console.log('PASS: no backend shader files or embedded stage definitions in projects, samples or the SDK.')
