// Bake four vertical cards, from dense undergrowth to loose flyaways.
// Keep the preview's RGBA8 texels and the embedded glTF PNG identical.
import { writeFileSync } from 'node:fs'
import { atlasPng } from './atlas_png.mjs'

const size = 512
const width = size / 4
const pixels = Buffer.alloc(size * size * 4)
let seed = 32075
function random() {
  seed = (Math.imul(seed, 1664525) + 1013904223) >>> 0
  return seed / 4294967296
}
const signed = () => random() * 2 - 1
const clamp = x => Math.max(0, Math.min(x, 1))

function strand(tile, center, drift, bend, end, light) {
  const offset = signed() * (tile === 3 ? 8 : 4)
  const phase = random() * 6.28
  const wave = 0.8 + random() * (tile + 1)
  const root = random() * (tile === 0 ? 0.014 : 0.04)
  const tip = Math.min(.997, end + .055 * signed())
  const radius = [1.34, 1.02, .88, .72][tile] * (.67 + .61 * random())
  const value = light * (.67 + .51 * random())
  for (let y = 1; y < size - 1; ++y) {
    const v = y / (size - 1)
    if (v < root || v > tip) continue
    const arc = Math.sin(v * Math.PI)
    const x = center + drift * v + bend * arc + offset * (1.35 - v)
      + wave * Math.sin(phase + 5.2 * v) + 1.4 * Math.sin(v * 11 + tile)
    const r = radius * clamp((v - root) * 40) * clamp((tip - v) * 9)
    const tone = Math.min(255, value * (.76 + .24 * clamp(v * 4) + .045 * Math.sin(v * 19 + phase)))
    for (let i = Math.floor(x) - 2; i <= Math.floor(x) + 2; ++i) {
      if (i < 2 || i >= width - 2) continue
      const alpha = clamp(r + .5 - Math.abs(i - x))
      const k = 4 * (y * size + tile * width + i)
      const a = pixels[k + 3] / 255 * (1 - alpha)
      if (a + alpha <= 0) continue
      pixels[k] = pixels[k + 1] = pixels[k + 2] = Math.round((pixels[k] * a + tone * alpha) / (a + alpha))
      pixels[k + 3] = Math.round(255 * (alpha + a))
    }
  }
}

for (let tile = 0; tile < 4; ++tile) {
  const groups = [44, 24, 14, 6][tile]
  for (let g = 0; g < groups; ++g) {
    const u = (g + .5) / groups - .5
    const center = 64 + u * [109, 100, 91, 87][tile]
    const drift = signed() * 8 - u * [9, 23, 34, 14][tile]
    const bend = signed() * (4 + tile * 2)
    const tip = [.988, .965, .935, .935][tile] - random() * [.06, .16, .21, .14][tile] - Math.abs(u) * .095
    const light = 206 + 30 * signed()
    for (let i = 0; i < [14, 8, 6, 4][tile]; ++i) strand(tile, center, drift, bend, tip, light)
  }
}
// Neutral padding avoids black fringes when filtered.
for (let i = 0; i < pixels.length; i += 4) {
  if (!pixels[i + 3]) pixels[i] = pixels[i + 1] = pixels[i + 2] = 178
}

const png = atlasPng(pixels, size, true)
writeFileSync(new URL('../assets/hair.rgba', import.meta.url), pixels)
writeFileSync(new URL('../assets/hair.png', import.meta.url), png)
