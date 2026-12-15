/**
 * 把任意尺寸的取景采样映射到六种墨水。
 * 算法顺序和权重与 Windows、Android 共用的 panel 一致。预览用小图，上传才用完整的 1200×1600。
 */

const { deflateZlib } = require("./zlib")
const { INK_NAMES, INKS, MIX_TARGETS } = require("./calibration-lut")

const COLOR_WEIGHTS = [0.3, 0.59, 0.11]
const MIX_SEGMENTS = (() => {
  const byPair = new Map()
  for (const target of MIX_TARGETS) {
    const key = target.pair.join(":")
    if (!byPair.has(key)) byPair.set(key, { pair: target.pair, points: [] })
    byPair.get(key).points.push(target)
  }
  const segments = []
  for (const curve of byPair.values()) {
    const [first, second] = curve.pair
    curve.points.sort((a, b) => a.share - b.share)
    const points = [
      { share: 0, rgb: INKS[first] },
      ...curve.points,
      { share: 1, rgb: INKS[second] },
    ]
    for (let index = 0; index < points.length - 1; index += 1) {
      const start = points[index]
      const end = points[index + 1]
      const dx = end.rgb[0] - start.rgb[0]
      const dy = end.rgb[1] - start.rgb[1]
      const dz = end.rgb[2] - start.rgb[2]
      segments.push({
        first,
        second,
        startRed: start.rgb[0],
        startGreen: start.rgb[1],
        startBlue: start.rgb[2],
        dx,
        dy,
        dz,
        weightedDelta: COLOR_WEIGHTS[0] * dx * dx +
          COLOR_WEIGHTS[1] * dy * dy +
          COLOR_WEIGHTS[2] * dz * dz,
        startShare: start.share,
        shareSpan: end.share - start.share,
      })
    }
  }
  return segments
})()
const MIX_FIRST = Uint8Array.from(MIX_SEGMENTS, (segment) => segment.first)
const MIX_SECOND = Uint8Array.from(MIX_SEGMENTS, (segment) => segment.second)
const MIX_CELLS = 32 * 32 * 32
let mixLookup = null
const NIBBLE = [0, 1, 2, 3, 5, 6]
const PAD = 2
const PANEL_WIDTH = 1200
const PANEL_HEIGHT = 1600

const THUMB_WIDTH = PANEL_WIDTH / 2
const THUMB_HEIGHT = PANEL_HEIGHT / 2

function buildThumbTables() {
  const palette = new Uint16Array(126)
  const canon = new Uint8Array(6 * 6 * 6 * 6)
  let count = 0
  for (let a = 0; a < 6; a += 1) {
    for (let b = a; b < 6; b += 1) {
      for (let c = b; c < 6; c += 1) {
        for (let d = c; d < 6; d += 1) {
          const ia = INKS[a], ib = INKS[b], ic = INKS[c], id = INKS[d]
          const r = (ia[0] + ib[0] + ic[0] + id[0] + 2) >> 2
          const g = (ia[1] + ib[1] + ic[1] + id[1] + 2) >> 2
          const bl = (ia[2] + ib[2] + ic[2] + id[2] + 2) >> 2
          palette[count] = ((r >> 3) << 11) | ((g >> 2) << 5) | (bl >> 3)
          canon[((a * 6 + b) * 6 + c) * 6 + d] = count
          count += 1
        }
      }
    }
  }
  const lut = new Uint8Array(6 * 6 * 6 * 6)
  for (let a = 0; a < 6; a += 1) {
    for (let b = 0; b < 6; b += 1) {
      for (let c = 0; c < 6; c += 1) {
        for (let d = 0; d < 6; d += 1) {
          let x0 = a, x1 = b, x2 = c, x3 = d
          if (x0 > x1) { const t = x0; x0 = x1; x1 = t }
          if (x2 > x3) { const t = x2; x2 = x3; x3 = t }
          if (x0 > x2) { const t = x0; x0 = x2; x2 = t }
          if (x1 > x3) { const t = x1; x1 = x3; x3 = t }
          if (x1 > x2) { const t = x1; x1 = x2; x2 = t }
          lut[((a * 6 + b) * 6 + c) * 6 + d] = canon[((x0 * 6 + x1) * 6 + x2) * 6 + x3]
        }
      }
    }
  }
  return { palette, lut }
}

const THUMB_TABLES = buildThumbTables()

const DIFFUSION = {
  floyd: { divisor: 16, taps: [[1, 0, 7], [-1, 1, 3], [0, 1, 5], [1, 1, 1]] },
  atkinson: { divisor: 8, taps: [[1, 0, 1], [2, 0, 1], [-1, 1, 1], [0, 1, 1], [1, 1, 1], [0, 2, 1]] },
  sierraLite: { divisor: 4, taps: [[1, 0, 2], [-1, 1, 1], [0, 1, 1]] },
  burkes: { divisor: 32, taps: [[1, 0, 8], [2, 0, 4], [-2, 1, 2], [-1, 1, 4], [0, 1, 8], [1, 1, 4], [2, 1, 2]] },
  sierraTwo: { divisor: 16, taps: [[1, 0, 4], [2, 0, 3], [-2, 1, 1], [-1, 1, 2], [0, 1, 3], [1, 1, 2], [2, 1, 1]] },
  sierra: { divisor: 32, taps: [[1, 0, 5], [2, 0, 3], [-2, 1, 2], [-1, 1, 4], [0, 1, 5], [1, 1, 4], [2, 1, 2], [-1, 2, 2], [0, 2, 3], [1, 2, 2]] },
  stucki: { divisor: 42, taps: [[1, 0, 8], [2, 0, 4], [-2, 1, 2], [-1, 1, 4], [0, 1, 8], [1, 1, 4], [2, 1, 2], [-2, 2, 1], [-1, 2, 2], [0, 2, 4], [1, 2, 2], [2, 2, 1]] },
  jarvis: { divisor: 48, taps: [[1, 0, 7], [2, 0, 5], [-2, 1, 3], [-1, 1, 5], [0, 1, 7], [1, 1, 5], [2, 1, 3], [-2, 2, 1], [-1, 2, 3], [0, 2, 5], [1, 2, 3], [2, 2, 1]] },
}

let blueNoise = null

function noiseTile() {
  if (!blueNoise) blueNoise = new Uint8Array(wx.base64ToArrayBuffer(require("./blue-noise.js")))
  return blueNoise
}

function nearest(red, green, blue) {
  let best = 0
  let distance = Infinity
  for (let index = 0; index < INKS.length; index += 1) {
    const ink = INKS[index]
    const dr = red - ink[0]
    const dg = green - ink[1]
    const db = blue - ink[2]
    const value = dr * dr * 0.3 + dg * dg * 0.59 + db * db * 0.11
    if (value < distance) {
      distance = value
      best = index
    }
  }
  return best
}

function findMix(red, green, blue) {
  let bestIndex = -1
  let bestAmount = 0
  let bestDistance = Infinity
  for (let index = 0; index < MIX_SEGMENTS.length; index += 1) {
    const segment = MIX_SEGMENTS[index]
    let amount = 0
    if (segment.weightedDelta > 0) {
      amount = (
        COLOR_WEIGHTS[0] * (red - segment.startRed) * segment.dx +
        COLOR_WEIGHTS[1] * (green - segment.startGreen) * segment.dy +
        COLOR_WEIGHTS[2] * (blue - segment.startBlue) * segment.dz
      ) / segment.weightedDelta
      if (amount < 0) amount = 0
      else if (amount > 1) amount = 1
    }
    const targetRed = segment.startRed + amount * segment.dx
    const targetGreen = segment.startGreen + amount * segment.dy
    const targetBlue = segment.startBlue + amount * segment.dz
    const dr = red - targetRed
    const dg = green - targetGreen
    const db = blue - targetBlue
    const distance = dr * dr * COLOR_WEIGHTS[0] +
      dg * dg * COLOR_WEIGHTS[1] +
      db * db * COLOR_WEIGHTS[2]
    if (distance < bestDistance) {
      bestIndex = index
      bestAmount = amount
      bestDistance = distance
    }
  }
  return { index: bestIndex, amount: bestAmount, distance: bestDistance }
}

/** 用实拍纯墨和 25/50/75% 两墨目标拟合每对墨水的分段色线，并返回最佳比例。 */
function calibratedMix(red, green, blue) {
  const found = findMix(red, green, blue)
  if (found.index < 0) return null
  const segment = MIX_SEGMENTS[found.index]
  return {
    first: segment.first,
    second: segment.second,
    share: segment.startShare + found.amount * segment.shareSpan,
    distance: found.distance,
  }
}

/**
 * 抖动热循环按 5 位每通道查最近两墨比例表。
 * 32×32×32 只构建一次；实测 51 个标定点回填为精确值，保留校准精度。
 */
function buildMixLookup() {
  const segments = new Uint8Array(MIX_CELLS)
  const shares = new Float32Array(MIX_CELLS)
  for (let redCell = 0; redCell < 32; redCell += 1) {
    const red = Math.min(255, (redCell << 3) + 4)
    for (let greenCell = 0; greenCell < 32; greenCell += 1) {
      const green = Math.min(255, (greenCell << 3) + 4)
      for (let blueCell = 0; blueCell < 32; blueCell += 1) {
        const blue = Math.min(255, (blueCell << 3) + 4)
        const found = findMix(red, green, blue)
        const cell = (redCell << 10) | (greenCell << 5) | blueCell
        const segment = MIX_SEGMENTS[found.index]
        segments[cell] = found.index
        shares[cell] = segment.startShare + found.amount * segment.shareSpan
      }
    }
  }
  const storeExact = (red, green, blue) => {
    const found = findMix(red, green, blue)
    if (found.index < 0) return
    const cell = ((red >> 3) << 10) | ((green >> 3) << 5) | (blue >> 3)
    const segment = MIX_SEGMENTS[found.index]
    segments[cell] = found.index
    shares[cell] = segment.startShare + found.amount * segment.shareSpan
  }
  for (const target of MIX_TARGETS) storeExact(target.rgb[0], target.rgb[1], target.rgb[2])
  for (const ink of INKS) storeExact(ink[0], ink[1], ink[2])
  return { segments, shares }
}

function getMixLookup() {
  if (!mixLookup) mixLookup = buildMixLookup()
  return mixLookup
}

function nearestTwo(red, green, blue, threshold) {
  const lookup = getMixLookup()
  const cell = ((red >> 3) << 10) | ((green >> 3) << 5) | (blue >> 3)
  const segment = lookup.segments[cell]
  const share = lookup.shares[cell]
  if (share <= 0) return MIX_FIRST[segment]
  if (share >= 1) return MIX_SECOND[segment]
  return threshold < share ? MIX_SECOND[segment] : MIX_FIRST[segment]
}

/** 上传整幅时才每 80 行让出界面并回报进度；预览走 renderSync，不经过这里。 */
function pause(row, height, onProgress) {
  if (!onProgress || row % 80 !== 0) return null
  onProgress(row / height)
  return new Promise((resolve) => setTimeout(resolve, 0))
}

function diffuseState(pixels, width, height, kernel, serpentine) {
  const stride = width + PAD * 2
  return {
    pixels,
    width,
    taps: kernel.taps,
    tapCount: kernel.taps.length,
    divisor: kernel.divisor,
    serpentine,
    rows: [new Int32Array(stride * 3), new Int32Array(stride * 3), new Int32Array(stride * 3)],
    result: new Uint8Array(width * height),
  }
}

function diffuseRow(state, y) {
  const { pixels, width, taps, tapCount, divisor, serpentine, rows, result } = state
  const reverse = serpentine && y % 2 === 1
  const start = reverse ? width - 1 : 0
  const step = reverse ? -1 : 1
  const current = rows[0]
  const ahead = rows[1]
  const further = rows[2]
  for (let n = 0; n < width; n += 1) {
    const x = start + n * step
    const source = (y * width + x) * 4
    const column = (x + PAD) * 3
    const red = clamp(pixels[source] + Math.trunc(current[column] / divisor))
    const green = clamp(pixels[source + 1] + Math.trunc(current[column + 1] / divisor))
    const blue = clamp(pixels[source + 2] + Math.trunc(current[column + 2] / divisor))
    const inkIndex = nearest(red, green, blue)
    const ink = INKS[inkIndex]
    result[y * width + x] = inkIndex
    const errorRed = red - ink[0]
    const errorGreen = green - ink[1]
    const errorBlue = blue - ink[2]
    for (let tap = 0; tap < tapCount; tap += 1) {
      const item = taps[tap]
      const target = (x + PAD + step * item[0]) * 3
      const row = item[1] === 0 ? current : item[1] === 1 ? ahead : further
      const weight = item[2]
      row[target] += errorRed * weight
      row[target + 1] += errorGreen * weight
      row[target + 2] += errorBlue * weight
    }
  }
  rows[0] = ahead
  rows[1] = further
  rows[2] = current
  current.fill(0)
}

function diffuseSync(pixels, width, height, kernel, serpentine) {
  const state = diffuseState(pixels, width, height, kernel, serpentine)
  for (let y = 0; y < height; y += 1) diffuseRow(state, y)
  return state.result
}

async function diffuse(pixels, width, height, kernel, serpentine, onProgress) {
  const state = diffuseState(pixels, width, height, kernel, serpentine)
  for (let y = 0; y < height; y += 1) {
    diffuseRow(state, y)
    const waiting = pause(y, height, onProgress)
    if (waiting) await waiting
  }
  return state.result
}

function bayerRanks(size) {
  let ranks = new Uint8Array([0])
  for (let span = 1; span < size; span *= 2) {
    const nextWidth = span * 2
    const next = new Uint8Array(nextWidth * nextWidth)
    for (let y = 0; y < span; y += 1) {
      for (let x = 0; x < span; x += 1) {
        const base = ranks[y * span + x] * 4
        next[y * nextWidth + x] = base
        next[y * nextWidth + x + span] = base + 2
        next[(y + span) * nextWidth + x] = base + 3
        next[(y + span) * nextWidth + x + span] = base + 1
      }
    }
    ranks = next
  }
  return ranks
}

const BAYER4 = bayerRanks(4)
const BAYER8 = bayerRanks(8)

function tiledRow(pixels, width, y, tile, size, levels, result) {
  const lookup = getMixLookup()
  const segments = lookup.segments
  const shares = lookup.shares
  const firsts = MIX_FIRST
  const seconds = MIX_SECOND
  const scale = 1 / levels
  const tileRow = (y % size) * size
  let source = y * width * 4
  let destination = y * width
  for (let x = 0; x < width; x += 1) {
    const rank = tile[tileRow + (x % size)]
    const cell = ((pixels[source] >> 3) << 10) |
      ((pixels[source + 1] >> 3) << 5) |
      (pixels[source + 2] >> 3)
    const segment = segments[cell]
    const share = shares[cell]
    const threshold = (rank + 0.5) * scale
    result[destination] = share <= 0
      ? firsts[segment]
      : share >= 1
        ? seconds[segment]
        : threshold < share ? seconds[segment] : firsts[segment]
    source += 4
    destination += 1
  }
}

function tiledSync(pixels, width, height, tile, size, levels) {
  const result = new Uint8Array(width * height)
  for (let y = 0; y < height; y += 1) tiledRow(pixels, width, y, tile, size, levels, result)
  return result
}

async function tiled(pixels, width, height, tile, size, levels, onProgress) {
  const result = new Uint8Array(width * height)
  for (let y = 0; y < height; y += 1) {
    tiledRow(pixels, width, y, tile, size, levels, result)
    const waiting = pause(y, height, onProgress)
    if (waiting) await waiting
  }
  return result
}

function randomRow(pixels, width, y, next, result) {
  const lookup = getMixLookup()
  const segments = lookup.segments
  const shares = lookup.shares
  const firsts = MIX_FIRST
  const seconds = MIX_SECOND
  let source = y * width * 4
  let destination = y * width
  for (let x = 0; x < width; x += 1) {
    const cell = ((pixels[source] >> 3) << 10) |
      ((pixels[source + 1] >> 3) << 5) |
      (pixels[source + 2] >> 3)
    const segment = segments[cell]
    const share = shares[cell]
    const threshold = next()
    result[destination] = share <= 0
      ? firsts[segment]
      : share >= 1
        ? seconds[segment]
        : threshold < share ? seconds[segment] : firsts[segment]
    source += 4
    destination += 1
  }
}

function noiseSource() {
  let state = 1
  return () => {
    state ^= state << 13
    state ^= state >>> 17
    state ^= state << 5
    return (state >>> 0) / 4294967296
  }
}

function randomNoiseSync(pixels, width, height) {
  const next = noiseSource()
  const result = new Uint8Array(width * height)
  for (let y = 0; y < height; y += 1) randomRow(pixels, width, y, next, result)
  return result
}

async function randomNoise(pixels, width, height, onProgress) {
  const next = noiseSource()
  const result = new Uint8Array(width * height)
  for (let y = 0; y < height; y += 1) {
    randomRow(pixels, width, y, next, result)
    const waiting = pause(y, height, onProgress)
    if (waiting) await waiting
  }
  return result
}

function nearestRow(pixels, width, y, result) {
  let source = y * width * 4
  const row = y * width
  for (let x = 0; x < width; x += 1) {
    result[row + x] = nearest(pixels[source], pixels[source + 1], pixels[source + 2])
    source += 4
  }
}

function nearestPassSync(pixels, width, height) {
  const result = new Uint8Array(width * height)
  for (let y = 0; y < height; y += 1) nearestRow(pixels, width, y, result)
  return result
}

async function nearestPass(pixels, width, height, onProgress) {
  const result = new Uint8Array(width * height)
  for (let y = 0; y < height; y += 1) {
    nearestRow(pixels, width, y, result)
    const waiting = pause(y, height, onProgress)
    if (waiting) await waiting
  }
  return result
}

const ORDERED_KERNELS = [
  DIFFUSION.atkinson,
  DIFFUSION.sierraLite,
  DIFFUSION.burkes,
  DIFFUSION.sierraTwo,
  DIFFUSION.sierra,
  DIFFUSION.stucki,
  DIFFUSION.jarvis,
]

async function render(pixels, width, height, algorithm, onProgress) {
  const source = pixels instanceof Uint8ClampedArray ? pixels : new Uint8ClampedArray(pixels)
  if (algorithm === 0) return nearestPass(source, width, height, onProgress)
  if (algorithm === 1) return diffuse(source, width, height, DIFFUSION.floyd, false, onProgress)
  if (algorithm === 2) return tiled(source, width, height, BAYER4, 4, 16, onProgress)
  if (algorithm === 3) return tiled(source, width, height, BAYER8, 8, 64, onProgress)
  if (algorithm === 4) return randomNoise(source, width, height, onProgress)
  if (algorithm === 5) return diffuse(source, width, height, DIFFUSION.floyd, true, onProgress)
  if (algorithm >= 6 && algorithm <= 12) return diffuse(source, width, height, ORDERED_KERNELS[algorithm - 6], true, onProgress)
  return tiled(source, width, height, noiseTile(), 64, 256, onProgress)
}

/** 预览专用：整幅同步算完，不 await、不 setTimeout，调用方一次拿到结果。 */
function renderSync(pixels, width, height, algorithm) {
  const source = pixels instanceof Uint8ClampedArray ? pixels : new Uint8ClampedArray(pixels)
  if (algorithm === 0) return nearestPassSync(source, width, height)
  if (algorithm === 1) return diffuseSync(source, width, height, DIFFUSION.floyd, false)
  if (algorithm === 2) return tiledSync(source, width, height, BAYER4, 4, 16)
  if (algorithm === 3) return tiledSync(source, width, height, BAYER8, 8, 64)
  if (algorithm === 4) return randomNoiseSync(source, width, height)
  if (algorithm === 5) return diffuseSync(source, width, height, DIFFUSION.floyd, true)
  if (algorithm >= 6 && algorithm <= 12) return diffuseSync(source, width, height, ORDERED_KERNELS[algorithm - 6], true)
  return tiledSync(source, width, height, noiseTile(), 64, 256)
}

function preview(indices, width, height) {
  const image = new Uint8ClampedArray(width * height * 4)
  for (let index = 0; index < indices.length; index += 1) {
    const ink = INKS[indices[index]]
    const offset = index * 4
    image[offset] = ink[0]
    image[offset + 1] = ink[1]
    image[offset + 2] = ink[2]
    image[offset + 3] = 255
  }
  return image
}

/** 从 1200×1600 墨水序号直接生成 600×800 LTH2 缩略图载荷，与固件侧调色板映射完全一致。 */
function encodeThumbLth2(indices) {
  if (indices.length !== PANEL_WIDTH * PANEL_HEIGHT) throw new Error("缩略图原帧必须是 1200×1600")
  const thumbIdx = new Uint8Array(THUMB_WIDTH * THUMB_HEIGHT)
  const lut = THUMB_TABLES.lut
  let dst = 0
  for (let y = 0; y < THUMB_HEIGHT; y += 1) {
    let top = (y * 2) * PANEL_WIDTH
    let bot = top + PANEL_WIDTH
    for (let x = 0; x < THUMB_WIDTH; x += 1) {
      const a = indices[top++]
      const b = indices[top++]
      const c = indices[bot++]
      const d = indices[bot++]
      thumbIdx[dst++] = lut[((a * 6 + b) * 6 + c) * 6 + d]
    }
  }
  const compressed = deflateZlib(thumbIdx)
  const out = new Uint8Array(260 + compressed.length)
  out.set([0x4c, 0x54, 0x48, 0x32])
  out[4] = THUMB_WIDTH & 255
  out[5] = THUMB_WIDTH >> 8
  out[6] = THUMB_HEIGHT & 255
  out[7] = THUMB_HEIGHT >> 8
  const palette = THUMB_TABLES.palette
  for (let i = 0; i < 126; i += 1) {
    const rgb = palette[i]
    out[8 + i * 2] = rgb & 255
    out[8 + i * 2 + 1] = rgb >> 8
  }
  out.set(compressed, 260)
  return out
}

function appendThumbTrailer(frameBuffer, lth2) {
  const frameBytes = new Uint8Array(frameBuffer)
  const len = lth2.length
  const out = new Uint8Array(frameBytes.length + len + 8)
  out.set(frameBytes, 0)
  out.set(lth2, frameBytes.length)
  const footer = frameBytes.length + len
  out[footer] = len & 0xff
  out[footer + 1] = (len >> 8) & 0xff
  out[footer + 2] = (len >> 16) & 0xff
  out[footer + 3] = (len >>> 24) & 0xff
  out.set([0x4c, 0x54, 0x48, 0x46], footer + 4) // "LTHF"
  return out.buffer
}

/** 蓝牙上传时剥离尾部 LTHF 缩略图块，保持主帧最紧凑；未携带尾部时原样返回。 */
function stripThumbTrailer(buffer) {
  const bytes = new Uint8Array(buffer)
  if (bytes.length < 16) return buffer
  let frameBytes = 0
  if (bytes[0] === 0x45 && bytes[1] === 0x50 && bytes[2] === 0x44 && bytes[3] === 0x31) {
    frameBytes = 12 + PANEL_WIDTH * PANEL_HEIGHT / 2
  } else if (bytes[0] === 0x45 && bytes[1] === 0x50 && bytes[2] === 0x44 && bytes[3] === 0x32) {
    const payload = (bytes[12] | (bytes[13] << 8) | (bytes[14] << 16) | (bytes[15] << 24)) >>> 0
    frameBytes = 16 + payload
  }
  if (!frameBytes || bytes.length <= frameBytes) return buffer
  if (bytes.length >= frameBytes + 8 &&
      bytes[bytes.length - 4] === 0x4c && bytes[bytes.length - 3] === 0x54 &&
      bytes[bytes.length - 2] === 0x48 && bytes[bytes.length - 1] === 0x46) {
    return buffer.slice(0, frameBytes)
  }
  return buffer
}

function encode(indices, options = {}) {
  if (indices.length !== PANEL_WIDTH * PANEL_HEIGHT) throw new Error("上传帧必须是 1200×1600")
  const rawBytes = PANEL_WIDTH * PANEL_HEIGHT / 2
  const frame = new Uint8Array(12 + rawBytes)
  frame.set([0x45, 0x50, 0x44, 0x31])
  frame[8] = PANEL_WIDTH & 255
  frame[9] = PANEL_WIDTH >> 8
  frame[10] = PANEL_HEIGHT & 255
  frame[11] = PANEL_HEIGHT >> 8
  for (let pixel = 0; pixel < indices.length; pixel += 2) {
    frame[12 + pixel / 2] = (NIBBLE[indices[pixel]] << 4) | NIBBLE[indices[pixel + 1]]
  }
  let base = frame.buffer
  if (options.compress) {
    const compressed = deflateZlib(frame.subarray(12))
    if (16 + compressed.length < frame.length) {
      const epd2 = new Uint8Array(16 + compressed.length)
      epd2.set([0x45, 0x50, 0x44, 0x32])
      epd2[8] = PANEL_WIDTH & 255
      epd2[9] = PANEL_WIDTH >> 8
      epd2[10] = PANEL_HEIGHT & 255
      epd2[11] = PANEL_HEIGHT >> 8
      epd2[12] = compressed.length & 0xff
      epd2[13] = (compressed.length >> 8) & 0xff
      epd2[14] = (compressed.length >> 16) & 0xff
      epd2[15] = (compressed.length >> 24) >>> 0 & 0xff
      epd2.set(compressed, 16)
      base = epd2.buffer
    }
  }
  if (options.thumb) {
    return appendThumbTrailer(base, encodeThumbLth2(indices))
  }
  return base
}

function clamp(value) {
  if (value < 0) return 0
  if (value > 255) return 255
  return value
}

module.exports = {
  render,
  renderSync,
  preview,
  encode,
  encodeThumbLth2,
  appendThumbTrailer,
  stripThumbTrailer,
  calibratedMix,
  nearestTwo,
  INK_NAMES,
  INKS,
  MIX_TARGETS,
  PANEL_WIDTH,
  PANEL_HEIGHT,
}
