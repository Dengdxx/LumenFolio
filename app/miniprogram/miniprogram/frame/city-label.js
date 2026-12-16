const WIDTH = 480
const HEIGHT = 40
const BYTES = WIDTH * HEIGHT / 8
const PIXEL_THRESHOLD = 140

function cityDisplayName(place) {
  if (!place || typeof place !== "object") return ""
  const city = typeof place.city === "string" ? place.city.trim() : ""
  const name = typeof place.name === "string" ? place.name.trim() : ""
  if (!city) return name
  if (!name || city === name || city.startsWith(name)) return city
  return `${city} · ${name}`
}

function bytesToHex(bytes) {
  const table = "0123456789abcdef"
  let out = ""
  for (let index = 0; index < bytes.length; index += 1) {
    const value = bytes[index]
    out += table[value >> 4] + table[value & 15]
  }
  return out
}

function packCityLabelPixels(rgba, width = WIDTH, height = HEIGHT, threshold = PIXEL_THRESHOLD) {
  if (width !== WIDTH || height !== HEIGHT) {
    throw new Error("城市标签尺寸必须为 480×40")
  }
  if (!rgba || rgba.length < width * height * 4) {
    throw new Error("城市标签像素数据不完整")
  }
  const packed = new Uint8Array(BYTES)
  const rowBytes = width / 8
  for (let y = 0; y < height; y += 1) {
    for (let x = 0; x < width; x += 1) {
      const offset = (y * width + x) * 4
      const alpha = rgba[offset + 3]
      const luminance = alpha === 0
        ? 255
        : 0.3 * rgba[offset] + 0.59 * rgba[offset + 1] + 0.11 * rgba[offset + 2]
      if (luminance < threshold) {
        packed[y * rowBytes + Math.floor(x / 8)] |= 128 >> (x % 8)
      }
    }
  }
  return packed
}

function renderCityLabel(value, options = {}) {
  const text = String(value || "").trim()
  if (!text) throw new Error("城市名称不能为空")
  if (Array.from(text).length > 24) throw new Error("城市名称过长")
  const factory = options.createCanvas ||
    (typeof wx !== "undefined" && wx && typeof wx.createOffscreenCanvas === "function"
      ? (args) => wx.createOffscreenCanvas(args)
      : null)
  if (!factory) throw new Error("当前环境无法生成城市标签")

  const canvas = factory({ type: "2d", width: WIDTH, height: HEIGHT })
  const ctx = canvas && typeof canvas.getContext === "function" ? canvas.getContext("2d") : null
  if (!ctx) throw new Error("当前环境无法创建城市标签画布")

  ctx.fillStyle = "#ffffff"
  ctx.fillRect(0, 0, WIDTH, HEIGHT)
  let fontSize = 30
  ctx.font = `bold ${fontSize}px sans-serif`
  const measure = typeof ctx.measureText === "function"
    ? (value) => Number(ctx.measureText(value).width) || 0
    : () => Array.from(text).length * fontSize
  let measured = measure(text)
  const maxWidth = WIDTH - 12
  if (measured > maxWidth && measured > 0) {
    fontSize = Math.max(18, Math.floor(fontSize * maxWidth / measured))
    ctx.font = `bold ${fontSize}px sans-serif`
    measured = measure(text)
  }
  if (measured > maxWidth) throw new Error("城市名称过长，无法生成标签")

  ctx.fillStyle = "#000000"
  ctx.textAlign = "right"
  ctx.textBaseline = "middle"
  ctx.fillText(text, WIDTH - 6, HEIGHT / 2 + 1)
  const image = ctx.getImageData(0, 0, WIDTH, HEIGHT)
  const pixels = packCityLabelPixels(image && image.data, WIDTH, HEIGHT)
  return { width: WIDTH, height: HEIGHT, hex: bytesToHex(pixels) }
}

module.exports = {
  BYTES,
  HEIGHT,
  PIXEL_THRESHOLD,
  WIDTH,
  bytesToHex,
  cityDisplayName,
  packCityLabelPixels,
  renderCityLabel,
}
