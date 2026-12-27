import { crc32, deflateSync } from 'node:zlib'

function word(n) {
  const b = Buffer.alloc(4)
  b.writeUInt32BE(n)
  return b
}
function chunk(type, data) {
  const payload = Buffer.concat([Buffer.from(type), data])
  return Buffer.concat([word(data.length), payload, word(crc32(payload))])
}
// 8-bit, non-interlaced PNG. Drop the preview-only roughness channel for RGB.
export function atlasPng(pixels, size, grayAlpha) {
  const channels = grayAlpha ? 2 : 3
  const stride = size * channels + 1
  const rows = Buffer.alloc(size * stride)
  for (let y = 0; y < size; y++) {
    for (let x = 0; x < size; x++) {
      const k = (y * size + x) * 4
      const at = y * stride + 1 + x * channels
      rows[at] = pixels[k]
      rows[at + 1] = pixels[k + (grayAlpha ? 3 : 1)]
      if (!grayAlpha) rows[at + 2] = pixels[k + 2]
    }
  }
  return Buffer.concat([
    Buffer.from('89504e470d0a1a0a', 'hex'),
    chunk('IHDR', Buffer.concat([word(size), word(size), Buffer.from([8, grayAlpha ? 4 : 2, 0, 0, 0])])),
    chunk('IDAT', deflateSync(rows, { level: 9 })),
    chunk('IEND', Buffer.alloc(0))
  ])
}
