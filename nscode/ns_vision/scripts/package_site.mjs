import {build} from 'esbuild';
import {existsSync} from 'node:fs';
import {readFile,writeFile,copyFile,mkdir,rm,stat,utimes} from 'node:fs/promises';
import {resolve} from 'node:path';
import {brotliCompressSync,constants as zlibConstants,gzipSync} from 'node:zlib';
import {gzipAsync} from '@gfx/zopfli';

const out=resolve('dist'),assets=resolve(out,'assets');
await rm(out,{recursive:true,force:true});
await mkdir(assets,{recursive:true});

await build({
  entryPoints:['assets/site.js'],
  outfile:resolve(assets,'app.js'),
  bundle:true,
  minify:true,
  format:'esm',
  target:'es2022',
  legalComments:'none',
  define:{__DEV__:'false'},
  plugins:[{
    name:'resolve-ns-wasm',
    setup(builder){
      builder.onResolve({filter:/^\.\.\/ns-wasm\.js$/},()=>({path:resolve('bin/wasm/ns-wasm.js')}));
    }
  }]
});

await copyFile('bin/wasm/liamlangli.wasm',resolve(out,'liamlangli.wasm'));
await copyFile('bin/wasm/favicon.png',resolve(out,'favicon.png'));
await copyFile('bin/wasm/demo.nsc',resolve(assets,'demo.nsc'));
const assetFiles=['meadow.mp3','north-of-home.mp3','oxanium.nsfont','roboto.nsfont','icon_settings.webp','icon_avp.webp'];
for(const name of assetFiles){
  await copyFile(resolve('assets',name),resolve(assets,name));
}
const sharedFontDirs=[
  process.env.NS_UI_ASSET_ROOT,
  resolve('../../lib/assets'),
  process.env.NS_HOME && resolve(process.env.NS_HOME,'.ns/ref/assets'),
  process.env.HOME && resolve(process.env.HOME,'.ns/ref/assets'),
  resolve('../ns/lib/assets'),
].filter(Boolean);
const pingfangSrc=sharedFontDirs.map(dir=>resolve(dir,'pingfang_sc.nsfont')).find(p=>existsSync(p));
if(!pingfangSrc)throw Error('Shared pingfang_sc.nsfont not found in NS asset roots.');
await copyFile(pingfangSrc,resolve(assets,'pingfang_sc.nsfont'));

const html=(await readFile('bin/wasm/index.html','utf8')).replaceAll('assets/site.js','assets/app.js');
if(html.includes('{{wasm}}')||!html.includes('assets/app.js'))throw Error('Invalid production shell');
await writeFile(resolve(out,'index.html'),html);

for(const name of ['index.html','liamlangli.wasm','assets/app.js']){
  const path=resolve(out,name),bytes=await readFile(path);
  const standard=gzipSync(bytes,{level:9}),optimized=Buffer.from(await gzipAsync(bytes,{numiterations:25}));
  const compressed=optimized.length<standard.length?optimized:standard;
  await writeFile(path+'.gz',compressed);
  const {mtime}=await stat(path);
  await utimes(path+'.gz',mtime,mtime);
  console.log(`Gzip ${name}: ${bytes.length} -> ${compressed.length} bytes (${(100*(1-compressed.length/bytes.length)).toFixed(1)}% smaller).`);
}

const wasmPath=resolve(out,'liamlangli.wasm'),wasmBytes=await readFile(wasmPath);
const wasmBr=brotliCompressSync(wasmBytes,{
  params:{
    [zlibConstants.BROTLI_PARAM_QUALITY]:11,
    [zlibConstants.BROTLI_PARAM_SIZE_HINT]:wasmBytes.length,
  }
});
await writeFile(wasmPath+'.br',wasmBr);
const {mtime:wasmMtime}=await stat(wasmPath);
await utimes(wasmPath+'.br',wasmMtime,wasmMtime);
console.log(`Brotli liamlangli.wasm (q=11): ${wasmBytes.length} -> ${wasmBr.length} bytes (${(100*(1-wasmBr.length/wasmBytes.length)).toFixed(1)}% smaller).`);

const firstGz=(await readFile(resolve(assets,'app.js.gz'))).length
  +(await readFile(resolve(out,'liamlangli.wasm.gz'))).length
  +(await readFile(resolve(assets,'oxanium.nsfont'))).length;
const firstBr=(await readFile(resolve(assets,'app.js.gz'))).length
  +wasmBr.length
  +(await readFile(resolve(assets,'oxanium.nsfont'))).length;
console.log(`Production: first scene ${(firstBr/1024).toFixed(1)} KiB (br wasm) / ${(firstGz/1024).toFixed(1)} KiB (gzip code + Oxanium .nsfont).`);
