// Shared FORMA UV layout. Paint neutral modulation so the editor retains
// control over the base skin, eye, shirt and trouser colours.
import { writeFileSync } from 'node:fs'
import { atlasPng } from './atlas_png.mjs'

const size = 1024
const pixels = Buffer.alloc(size * size * 4)
let seed = 42791
function random() {
  seed = (Math.imul(seed, 1664525) + 1013904223) >>> 0
  return seed / 2147483648 - 1
}
const field = Float32Array.from({length: 65536}, random)
const sample = (x, y) => field[(x & 255) + ((y & 255) << 8)]
const mix = (a, b, t) => a + t * (b - a)
const bell = (x, y = 0) => Math.exp(-x * x - y * y)
const byte = n => Math.min(255, Math.max(0, Math.round(n)))
function noise(x, y) {
  const i = Math.floor(x), j = Math.floor(y)
  return mix(mix(sample(i, j), sample(i+1, j), x-i),
    mix(sample(i, j+1), sample(i+1, j+1), x-i), y-j)
}

// Inverse of the piecewise atlas transform in surface.ns. The head is
// sideways in the original chart. Its midline runs along V = 0.4832.
function skin(x, y) {
  const s = x / size, t = y / size
  const u = s < .4392 ? s / .61 : .72 + (s - .4392) / 2
  const v = 1 - (t < .1848 ? t / .44 : t < .4998 ? .42 + (t - .1848) / 1.5 : .63 + (t - .4998) / .62)
  const d = Math.abs(v - .4832)
  const pore = random()
  const tone = 245 + 4 * pore + 6 * noise(x/6, y/6) + 6 * noise(x/29, y/29)
  const blush = bell((u-.867)/.020, (d-.049)/.025)
  const bridge = bell((u-.868)/.016, d/.014)
  const orbit = bell((u-.837)/.012, (d-.033)/.021)
  const lid = bell((u-.834)/.003, (d-.033)/.017)
  const nostril = bell((u-.878)/.003, (d-.009)/.005)
  const mouth = Math.min(1, d/.019)
  const upper = .893 - .002 * bell((d-.006)/.003) + .008 * mouth ** 3
  const lower = .924 - .022 * mouth ** 2
  const lip = Math.min(1, Math.max(0, (u-upper)/.003), Math.max(0, (lower-u)/.004),
    Math.max(0, (.019-d)/.003))
  const crease = bell((u-.905+.003*mouth)/.005, d/.015)
  const flush = blush + .74 * bridge + .21 * noise(x/13, y/13)
  const speck = Math.max(0, noise(x/2.4, y/2.4) - .63) * 140 * (blush + bridge)
  const base = tone - 20 * orbit - 28 * lid - 52 * nostril - 76 * crease - speck
  return [base + 6 * flush - 13 * lip, base - 23 * flush - 14 * orbit - 68 * lip,
    base - 18 * flush - 11 * orbit - 47 * lip, 154 + 24 * pore - 40 * bridge - 49 * lip]
}

function eye(x, y) {
  const r = Math.hypot(x,y)
  const a = Math.atan2(y,x)
  const fibers = noise(62 * a, r/8) * 44 + noise(20 * a, r/17) * 28
  const iris = 230 + fibers + 18 * bell((r-10)/4) - 73 * bell((r-19)/2)
  const rim = Math.max(0, Math.min(1, (r-20)/2))
  const value = mix(iris, 247 - 11 * Math.abs(x/57), rim)
  return [value, value - rim * 7, value - rim * 6, 40]
}

function cloth(x, y) {
  const warp = Math.sin(x * 2.1 + .35 * Math.sin(y * 1.6))
  const weft = Math.sin(y * 2.4 + .6 * Math.cos(x * 2.1))
  const fiber = 9 * warp * weft + random() * 6 + 8 * noise(x/17, y/4)
  const value = 239 + fiber
  return [value, value, value, 209 + fiber]
}

for (let y = 0; y < size; y++) {
  for (let x = 0; x < size; x++) {
    const rgba = y < size * .75 ? skin(x+.5, y+.5) : x < size * .86 ?
      cloth(x, y) : eye(x+.5 - .93 * size, y+.5 - .875 * size)
    const k = 4 * (y * size + x)
    for (let i = 0; i < 3; i++) pixels[k+i] = byte(rgba[i])
    pixels[k+3] = byte(8 * Math.round(rgba[3] / 8))
  }
}
writeFileSync(new URL('../assets/surface.rgba', import.meta.url), pixels)
writeFileSync(new URL('../assets/surface.png', import.meta.url), atlasPng(pixels, size, false))

// glTF reads roughness from G and metalness from B, both linear.
const material = Buffer.alloc(pixels.length)
for (let k = 0; k < material.length; k += 4) material[k+1] = pixels[k+3]
writeFileSync(new URL('../assets/roughness.png', import.meta.url), atlasPng(material, size, false))
