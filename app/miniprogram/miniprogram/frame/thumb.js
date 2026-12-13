/** 相框缩略图工具：支持 LTH1 无损压缩流与原始 RGB565 解码为 24 位 BMP，并管理本地临时文件。 */

const RED5 = Uint8Array.from({ length: 32 }, (_, value) => Math.round(value * 255 / 31))
const GREEN6 = Uint8Array.from({ length: 64 }, (_, value) => Math.round(value * 255 / 63))
const BLUE5 = RED5

function createBmpHeader(width, height, stride) {
  const image = new Uint8Array(54 + stride * height)
  const view = new DataView(image.buffer)
  image.set([0x42, 0x4d])
  view.setUint32(2, image.length, true)
  view.setUint32(10, 54, true)
  view.setUint32(14, 40, true)
  view.setInt32(18, width, true)
  view.setInt32(22, height, true)
  view.setUint16(26, 1, true)
  view.setUint16(28, 24, true)
  return image
}

function bmp(data, width, height) {
  const pixels = new Uint8Array(data)
  const row = width * 3
  const stride = Math.ceil(row / 4) * 4
  const image = createBmpHeader(width, height, stride)
  let source = 0
  for (let y = 0; y < height; y += 1) {
    let offset = 54 + (height - 1 - y) * stride
    for (let x = 0; x < width; x += 1) {
      const pixel = pixels[source] | (pixels[source + 1] << 8)
      image[offset] = BLUE5[pixel & 31]
      image[offset + 1] = GREEN6[(pixel >> 5) & 63]
      image[offset + 2] = RED5[(pixel >> 11) & 31]
      source += 2
      offset += 3
    }
  }
  return image.buffer
}

function bmpFromThumb(data, width, height) {
  const bytes = new Uint8Array(data)
  if (bytes.length >= 260 && bytes[0] === 0x4c && bytes[1] === 0x54 && bytes[2] === 0x48 && bytes[3] === 0x31) {
    const w = bytes[4] | (bytes[5] << 8)
    const h = bytes[6] | (bytes[7] << 8)
    if (w !== width || h !== height) throw new Error("缩略图尺寸与预期不一致")
    const row = w * 3
    const stride = Math.ceil(row / 4) * 4
    const image = createBmpHeader(w, h, stride)
    const palR = new Uint8Array(126)
    const palG = new Uint8Array(126)
    const palB = new Uint8Array(126)
    for (let i = 0; i < 126; i += 1) {
      const p = bytes[8 + i * 2] | (bytes[8 + i * 2 + 1] << 8)
      palR[i] = RED5[(p >> 11) & 31]
      palG[i] = GREEN6[(p >> 5) & 63]
      palB[i] = BLUE5[p & 31]
    }
    let pos = 260
    let pixel = 0
    const total = w * h
    while (pixel < total && pos < bytes.length) {
      const ctrl = bytes[pos++]
      if (ctrl <= 127) {
        const count = ctrl + 1
        for (let k = 0; k < count && pixel < total && pos < bytes.length; k += 1) {
          const idx = bytes[pos++]
          if (idx >= 126) throw new Error("缩略图索引越界")
          const y = Math.floor(pixel / w)
          const x = pixel - y * w
          const out = 54 + (h - 1 - y) * stride + x * 3
          image[out] = palB[idx]
          image[out + 1] = palG[idx]
          image[out + 2] = palR[idx]
          pixel += 1
        }
      } else {
        const count = 257 - ctrl
        if (pos >= bytes.length) break
        const idx = bytes[pos++]
        if (idx >= 126) throw new Error("缩略图索引越界")
        const b = palB[idx], g = palG[idx], r = palR[idx]
        for (let k = 0; k < count && pixel < total; k += 1) {
          const y = Math.floor(pixel / w)
          const x = pixel - y * w
          const out = 54 + (h - 1 - y) * stride + x * 3
          image[out] = b
          image[out + 1] = g
          image[out + 2] = r
          pixel += 1
        }
      }
    }
    if (pixel !== total) throw new Error("缩略图压缩流不完整")
    return image.buffer
  }
  if (bytes.length !== width * height * 2) throw new Error("缩略图数据长度异常")
  return bmp(data, width, height)
}

function writeThumbnail(data) {
  const path = `${wx.env.USER_DATA_PATH}/frame-thumb-${Date.now()}-${Math.floor(Math.random() * 100000)}.bmp`
  return new Promise((resolve, reject) => {
    wx.getFileSystemManager().writeFile({
      filePath: path,
      data,
      success: () => resolve(path),
      fail: (error) => reject(new Error(error.errMsg || "缩略图暂时无法保存")),
    })
  })
}

function removeFile(path) {
  if (!path) return
  wx.getFileSystemManager().unlink({ filePath: path, fail: () => {} })
}

module.exports = { bmpFromThumb, writeThumbnail, removeFile }
