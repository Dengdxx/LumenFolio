/** 相框缩略图工具：支持 LTH1 / LTH2 无损压缩流与原始 RGB565 解码为 24 位 BMP，并管理本地临时文件。 */

const { inflateZlib } = require("./zlib")

const RED5 = Uint8Array.from({ length: 32 }, (_, value) => Math.round(value * 255 / 31))
const GREEN6 = Uint8Array.from({ length: 64 }, (_, value) => Math.round(value * 255 / 63))
const BLUE5 = RED5

function createBmpHeader(width, height, stride, bitCount = 24, paletteBytes = 0) {
  const offset = 54 + paletteBytes
  const image = new Uint8Array(offset + stride * height)
  const view = new DataView(image.buffer)
  image.set([0x42, 0x4d])
  view.setUint32(2, image.length, true)
  view.setUint32(10, offset, true)
  view.setUint32(14, 40, true)
  view.setInt32(18, width, true)
  view.setInt32(22, height, true)
  view.setUint16(26, 1, true)
  view.setUint16(28, bitCount, true)
  if (bitCount === 8) view.setUint32(46, 256, true)
  return image
}

function bmp(data, width, height) {
  const pixels = new Uint8Array(data)
  const row = width * 3
  const stride = Math.ceil(row / 4) * 4
  const image = createBmpHeader(width, height, stride, 24, 0)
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

function bmp8FromIndexed(bytes, width, height, indices) {
  const w = bytes[4] | (bytes[5] << 8)
  const h = bytes[6] | (bytes[7] << 8)
  if (w !== width || h !== height) throw new Error("缩略图尺寸与预期不一致")
  const total = w * h
  if (indices.length !== total) throw new Error("缩略图索引长度异常")
  for (let i = 0; i < total; i += 1) {
    if (indices[i] >= 126) throw new Error("缩略图索引越界")
  }
  const stride = Math.ceil(w / 4) * 4
  const image = createBmpHeader(w, h, stride, 8, 1024)
  for (let i = 0; i < 126; i += 1) {
    const p = bytes[8 + i * 2] | (bytes[8 + i * 2 + 1] << 8)
    const entry = 54 + i * 4
    image[entry] = BLUE5[p & 31]
    image[entry + 1] = GREEN6[(p >> 5) & 63]
    image[entry + 2] = RED5[(p >> 11) & 31]
  }
  let src = 0
  for (let y = h - 1; y >= 0; y -= 1) {
    image.set(indices.subarray(src, src + w), 1078 + y * stride)
    src += w
  }
  return image.buffer
}

function decodePackBits(bytes, start, total) {
  const indices = new Uint8Array(total)
  let pos = start
  let pixel = 0
  while (pixel < total && pos < bytes.length) {
    const ctrl = bytes[pos++]
    if (ctrl <= 127) {
      const count = ctrl + 1
      for (let k = 0; k < count && pixel < total && pos < bytes.length; k += 1) {
        indices[pixel++] = bytes[pos++]
      }
    } else {
      const count = 257 - ctrl
      if (pos >= bytes.length) break
      const idx = bytes[pos++]
      const end = Math.min(total, pixel + count)
      indices.fill(idx, pixel, end)
      pixel = end
    }
  }
  if (pixel !== total) throw new Error("缩略图压缩流不完整")
  return indices
}

// LTH3 将 RGB565 分成 G、R-G/2、B-G/2 三个差分平面，每行从零重新累加。
function decodeCover(bytes, width, height) {
  if (width !== 60 || height !== 80) throw new Error("封面尺寸与预期不一致")
  const count = width * height
  const delta = inflateZlib(bytes.subarray(4), count * 3)
  if (delta.length !== count * 3) throw new Error("封面数据长度异常")
  const raw = new Uint8Array(count * 2)
  for (let row = 0; row < count; row += width) {
    let green = 0, red = 0, blue = 0
    for (let i = row; i < row + width; i++) {
      green = (green + delta[i]) & 63
      red = (red + delta[count + i]) & 31
      blue = (blue + delta[2 * count + i]) & 31
      const base = green >> 1
      const pixel = (((red + base) & 31) << 11) | (green << 5) | ((blue + base) & 31)
      raw[2 * i] = pixel & 255
      raw[2 * i + 1] = pixel >> 8
    }
  }
  return raw
}

function bmpFromThumb(data, width, height) {
  const bytes = new Uint8Array(data)
  if (bytes.length < width * height * 2 && bytes[0] === 76 && bytes[1] === 84 &&
      bytes[2] === 72 && bytes[3] === 51) {
    return bmp(decodeCover(bytes, width, height), width, height)
  }
  if (bytes.length >= 260 && bytes[0] === 0x4c && bytes[1] === 0x54 && bytes[2] === 0x48 &&
      (bytes[3] === 0x31 || bytes[3] === 0x32)) {
    const indices = bytes[3] === 0x32
      ? inflateZlib(bytes.subarray(260), width * height)
      : decodePackBits(bytes, 260, width * height)
    return bmp8FromIndexed(bytes, width, height, indices)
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

const MAX_THUMB_CACHE = 48
const THUMB_CACHE_STORAGE = "lumenfolio-thumb-cache-v1"

function fileExists(path) {
  if (!path) return false
  try {
    const fs = wx.getFileSystemManager && wx.getFileSystemManager()
    if (fs && typeof fs.accessSync === "function") {
      fs.accessSync(path)
    }
    return true
  } catch {
    return false
  }
}

// 首页小图独立限量，避免图库写回旧索引时覆盖新下载的封面。
const COVER_STORAGE = "lf-covers-v1"
const MAX_COVERS = 16

function coverEntries() {
  try {
    const entries = wx.getStorageSync(COVER_STORAGE)
    const root = wx.env.USER_DATA_PATH + "/"
    if (Array.isArray(entries)) return entries.filter(entry =>
      typeof entry?.key === "string" && typeof entry.path === "string" &&
      entry.path.startsWith(root) && /^frame-thumb-\d+-\d+\.bmp$/.test(entry.path.slice(root.length)))
  } catch {}
  return []
}

function updateCovers(keep, added) {
  const entries = coverEntries()
  const next = entries.filter(keep)
  if (added) next.unshift(added)
  next.length = Math.min(next.length, MAX_COVERS)
  try {
    wx.setStorageSync(COVER_STORAGE, next)
  } catch {
    return false
  }
  // 先提交索引，写入失败时旧图依旧可用。
  for (const entry of entries) {
    if (!next.includes(entry) && entry.path !== added?.path) removeFile(entry.path)
  }
  return true
}

function saveCover(identity, key, path) {
  return updateCovers(entry => entry.key !== key, { identity, key, path })
}

function findCover(key) {
  const entry = coverEntries().find(item => item.key === key)
  return entry && fileExists(entry.path) ? entry.path : ""
}

function findThumb(key) {
  try {
    const entries = wx.getStorageSync(THUMB_CACHE_STORAGE)
    const entry = Array.isArray(entries) && entries.find(item => item?.key === key)
    if (entry && fileExists(entry.path)) return entry.path
  } catch {}
  return ""
}

function loadThumbIndex() {
  const map = new Map()
  if (typeof wx === "undefined" || typeof wx.getStorageSync !== "function") return map
  try {
    const raw = wx.getStorageSync(THUMB_CACHE_STORAGE)
    if (!Array.isArray(raw)) return map
    const fs = wx.getFileSystemManager?.()
    const root = wx.env?.USER_DATA_PATH
    let files
    if (root && fs?.readdirSync) {
      try { files = new Set(fs.readdirSync(root).map(name => root + "/" + name)) } catch {}
    }
    for (const entry of raw) {
      if (entry && typeof entry.key === "string" && typeof entry.path === "string" && (files ? files.has(entry.path) : fileExists(entry.path))) {
        map.set(entry.key, entry.path)
      }
    }
  } catch {}
  return map
}

function saveThumbIndex(map) {
  if (typeof wx === "undefined" || typeof wx.setStorageSync !== "function") return
  try {
    const entries = []
    for (const [key, path] of map.entries()) {
      entries.push({ key, path })
    }
    wx.setStorageSync(THUMB_CACHE_STORAGE, entries)
    return true
  } catch {
    return false
  }
}

/** 图库下载和上传回填共用淘汰规则，提交成功后才回收被替换的文件。 */
function cacheThumbnail(index, key, path, displayed) {
  const next = new Map(index)
  next.delete(key)
  next.set(key, path)
  while (next.size > MAX_THUMB_CACHE) next.delete(next.keys().next().value)
  if (!saveThumbIndex(next)) return false
  for (const [oldKey, oldPath] of index) {
    if (next.get(oldKey) !== oldPath && oldPath !== displayed && oldPath !== path) removeFile(oldPath)
  }
  index.clear()
  for (const [name, file] of next) index.set(name, file)
  return true
}

function removeFile(path) {
  if (!path) return
  try {
    wx.getFileSystemManager().unlink({ filePath: path, fail: () => {} })
  } catch {}
}

/** 设备已确认重置时，仅清理该设备的持久预览。 */
function forgetDeviceThumbs(identity) {
  if (!identity) return
  updateCovers(entry => entry.identity !== identity)
  const index = loadThumbIndex()
  for (const [key, path] of index) {
    if (!key.startsWith(`${identity}::`)) continue
    index.delete(key)
    removeFile(path)
  }
  saveThumbIndex(index)
}

/** 恢复出厂时清空小程序自己的全部预览缓存，不依赖当前设备身份。 */
function clearAllThumbCaches() {
  try { wx.removeStorageSync(THUMB_CACHE_STORAGE) } catch {}
  try { wx.removeStorageSync(COVER_STORAGE) } catch {}
  try {
    const fs = wx.getFileSystemManager()
    const root = wx.env.USER_DATA_PATH
    const files = fs.readdirSync(root)
    for (const file of files) {
      if (/^frame-thumb-\d+-\d+\.bmp$/.test(file) || /^lumen-upload-\d+-\d+\.bin$/.test(file)) {
        removeFile(`${root}/${file}`)
      }
    }
  } catch {}
}

module.exports = { MAX_THUMB_CACHE, cacheThumbnail, coverEntries, findThumb, findCover, saveCover, forgetDeviceThumbs, clearAllThumbCaches, bmpFromThumb, writeThumbnail, removeFile, loadThumbIndex, saveThumbIndex }
