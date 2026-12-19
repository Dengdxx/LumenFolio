/**
 * 把任意尺寸的取景采样映射到六种墨水。
 * 算法顺序和权重与 Windows、Android 共用的 panel 一致。预览用小图，上传才用完整的 1200×1600。
 */

const { deflateZlib, inflateZlib } = require("./zlib")
const { INK_NAMES, INKS, MIX_TARGETS } = require("./calibration-lut")
const NEAREST_SAFE_TABLE = require("./nearest-safe-table")

const COLOR_WEIGHTS = [0.3, 0.59, 0.11]
// Floyd-Steinberg 每个像素都要比较六种墨水。把三通道的加权平方差先算好，
// 热循环只做查表相加；仍使用原来的浮点权重和比较顺序，结果与逐项计算一致。
const NEAREST_TABLES = INKS.map((ink) => {
  const red = new Float64Array(256)
  const green = new Float64Array(256)
  const blue = new Float64Array(256)
  for (let value = 0; value < 256; value += 1) {
    const dr = value - ink[0]
    const dg = value - ink[1]
    const db = value - ink[2]
    red[value] = dr * dr * COLOR_WEIGHTS[0]
    green[value] = dg * dg * COLOR_WEIGHTS[1]
    blue[value] = db * db * COLOR_WEIGHTS[2]
  }
  return [red, green, blue]
})
const INK_RED = Uint8Array.from(INKS, (ink) => ink[0])
const INK_GREEN = Uint8Array.from(INKS, (ink) => ink[1])
const INK_BLUE = Uint8Array.from(INKS, (ink) => ink[2])
let nearestSafeTable = null

function decodeBase64(text) {
  const alphabet = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/"
  const bytes = new Uint8Array(Math.floor(text.length * 3 / 4))
  let acc = 0
  let bits = 0
  let written = 0
  for (let index = 0; index < text.length; index += 1) {
    const ch = text[index]
    if (ch === "=") break
    acc = (acc << 6) | alphabet.indexOf(ch)
    bits += 6
    if (bits >= 8) {
      bits -= 8
      bytes[written++] = (acc >>> bits) & 0xff
    }
  }
  return bytes.subarray(0, written)
}

function getNearestSafeTable() {
  if (!nearestSafeTable) {
    const compressed = typeof wx !== "undefined" && wx && typeof wx.base64ToArrayBuffer === "function"
      ? new Uint8Array(wx.base64ToArrayBuffer(NEAREST_SAFE_TABLE))
      : decodeBase64(NEAREST_SAFE_TABLE)
    nearestSafeTable = inflateZlib(
      compressed,
      64 * 64 * 64,
    )
  }
  return nearestSafeTable
}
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
  const known = getNearestSafeTable()[((red >> 2) << 12) | ((green >> 2) << 6) | (blue >> 2)] - 1
  if (known >= 0) return known
  let best = 0
  let bestDistance = Infinity
  for (let index = 0; index < INKS.length; index += 1) {
    const [r, g, b] = NEAREST_TABLES[index]
    const distance = r[red] + g[green] + b[blue]
    if (distance < bestDistance) {
      bestDistance = distance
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

/**
 * Floyd-Steinberg 专用热循环。
 * 普通 diffuseRow 为了兼容 9 种误差扩散核，每像素都有动态循环、对象解构和函数调用；
 * 手机无 JIT 时这些开销远高于算术本身。这里展开六个墨水的距离计算和四个扩散 tap，
 * 使用两行误差缓存并保持原算法的截断方向、蛇形镜像和浮点舍入顺序。
 */
function diffuseFloydSync(pixels, width, height, serpentine) {
  const stride = (width + 4) * 3
  let current = new Int32Array(stride)
  let ahead = new Int32Array(stride)
  const result = new Uint8Array(width * height)
  const T0R = NEAREST_TABLES[0][0], T0G = NEAREST_TABLES[0][1], T0B = NEAREST_TABLES[0][2]
  const T1R = NEAREST_TABLES[1][0], T1G = NEAREST_TABLES[1][1], T1B = NEAREST_TABLES[1][2]
  const T2R = NEAREST_TABLES[2][0], T2G = NEAREST_TABLES[2][1], T2B = NEAREST_TABLES[2][2]
  const T3R = NEAREST_TABLES[3][0], T3G = NEAREST_TABLES[3][1], T3B = NEAREST_TABLES[3][2]
  const T4R = NEAREST_TABLES[4][0], T4G = NEAREST_TABLES[4][1], T4B = NEAREST_TABLES[4][2]
  const T5R = NEAREST_TABLES[5][0], T5G = NEAREST_TABLES[5][1], T5B = NEAREST_TABLES[5][2]
  const safeTable = getNearestSafeTable()
  const inkRed = INK_RED
  const inkGreen = INK_GREEN
  const inkBlue = INK_BLUE
  for (let y = 0; y < height; y += 1) {
    const reverse = serpentine && (y & 1) === 1
    let src = y * width * 4
    let dst = y * width
    if (!reverse) {
      let col = 6
      const end = col + width * 3
      while (col < end) {
        let rr = pixels[src] + ((current[col] / 16) | 0)
        if (rr < 0) rr = 0
        else if (rr > 255) rr = 255
        let gg = pixels[src + 1] + ((current[col + 1] / 16) | 0)
        if (gg < 0) gg = 0
        else if (gg > 255) gg = 255
        let bb = pixels[src + 2] + ((current[col + 2] / 16) | 0)
        if (bb < 0) bb = 0
        else if (bb > 255) bb = 255
        let best = safeTable[((rr >> 2) << 12) | ((gg >> 2) << 6) | (bb >> 2)] - 1
        if (best < 0) {
          let bestD = T0R[rr] + T0G[gg] + T0B[bb]
          best = 0
          let d = T1R[rr] + T1G[gg] + T1B[bb]
          if (d < bestD) { bestD = d; best = 1 }
          d = T2R[rr] + T2G[gg] + T2B[bb]
          if (d < bestD) { bestD = d; best = 2 }
          d = T3R[rr] + T3G[gg] + T3B[bb]
          if (d < bestD) { bestD = d; best = 3 }
          d = T4R[rr] + T4G[gg] + T4B[bb]
          if (d < bestD) { bestD = d; best = 4 }
          d = T5R[rr] + T5G[gg] + T5B[bb]
          if (d < bestD) best = 5
        }
        result[dst] = best
        const er = rr - inkRed[best]
        const eg = gg - inkGreen[best]
        const eb = bb - inkBlue[best]
        current[col + 3] += er * 7
        current[col + 4] += eg * 7
        current[col + 5] += eb * 7
        ahead[col - 3] += er * 3
        ahead[col - 2] += eg * 3
        ahead[col - 1] += eb * 3
        ahead[col] += er * 5
        ahead[col + 1] += eg * 5
        ahead[col + 2] += eb * 5
        ahead[col + 3] += er
        ahead[col + 4] += eg
        ahead[col + 5] += eb
        col += 3
        src += 4
        dst += 1
      }
    } else {
      let col = (width + 1) * 3
      src += width * 4 - 4
      dst += width - 1
      const end = col - (width - 1) * 3
      while (col >= end) {
        let rr = pixels[src] + ((current[col] / 16) | 0)
        if (rr < 0) rr = 0
        else if (rr > 255) rr = 255
        let gg = pixels[src + 1] + ((current[col + 1] / 16) | 0)
        if (gg < 0) gg = 0
        else if (gg > 255) gg = 255
        let bb = pixels[src + 2] + ((current[col + 2] / 16) | 0)
        if (bb < 0) bb = 0
        else if (bb > 255) bb = 255
        let best = safeTable[((rr >> 2) << 12) | ((gg >> 2) << 6) | (bb >> 2)] - 1
        if (best < 0) {
          let bestD = T0R[rr] + T0G[gg] + T0B[bb]
          best = 0
          let d = T1R[rr] + T1G[gg] + T1B[bb]
          if (d < bestD) { bestD = d; best = 1 }
          d = T2R[rr] + T2G[gg] + T2B[bb]
          if (d < bestD) { bestD = d; best = 2 }
          d = T3R[rr] + T3G[gg] + T3B[bb]
          if (d < bestD) { bestD = d; best = 3 }
          d = T4R[rr] + T4G[gg] + T4B[bb]
          if (d < bestD) { bestD = d; best = 4 }
          d = T5R[rr] + T5G[gg] + T5B[bb]
          if (d < bestD) best = 5
        }
        result[dst] = best
        const er = rr - inkRed[best]
        const eg = gg - inkGreen[best]
        const eb = bb - inkBlue[best]
        current[col - 3] += er * 7
        current[col - 2] += eg * 7
        current[col - 1] += eb * 7
        ahead[col + 3] += er * 3
        ahead[col + 4] += eg * 3
        ahead[col + 5] += eb * 3
        ahead[col] += er * 5
        ahead[col + 1] += eg * 5
        ahead[col + 2] += eb * 5
        ahead[col - 3] += er
        ahead[col - 2] += eg
        ahead[col - 1] += eb
        col -= 3
        src -= 4
        dst -= 1
      }
    }
    const swap = current
    current = ahead
    ahead = swap
    ahead.fill(0)
  }
  return result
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
  if (algorithm === 1) return diffuseFloydSync(source, width, height, false)
  if (algorithm === 2) return tiledSync(source, width, height, BAYER4, 4, 16)
  if (algorithm === 3) return tiledSync(source, width, height, BAYER8, 8, 64)
  if (algorithm === 4) return randomNoiseSync(source, width, height)
  if (algorithm === 5) return diffuseFloydSync(source, width, height, true)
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

function thumbOffset(buffer) {
  const bytes = new Uint8Array(buffer)
  if (bytes.length < 16) return 0
  let frameBytes = 0
  if (bytes[0] === 0x45 && bytes[1] === 0x50 && bytes[2] === 0x44 && bytes[3] === 0x31) {
    frameBytes = 12 + PANEL_WIDTH * PANEL_HEIGHT / 2
  } else if (bytes[0] === 0x45 && bytes[1] === 0x50 && bytes[2] === 0x44 && bytes[3] === 0x32) {
    const payload = (bytes[12] | (bytes[13] << 8) | (bytes[14] << 16) | (bytes[15] << 24)) >>> 0
    frameBytes = 16 + payload
  }
  if (!frameBytes || bytes.length <= frameBytes) return 0
  if (bytes.length >= frameBytes + 8 &&
      bytes[bytes.length - 4] === 0x4c && bytes[bytes.length - 3] === 0x54 &&
      bytes[bytes.length - 2] === 0x48 && bytes[bytes.length - 1] === 0x46) {
    return frameBytes
  }
  return 0
}

/** 蓝牙仅发主帧，本地保留同一份 LTH2 供落盘后复用。 */
function stripThumbTrailer(buffer) {
  const offset = thumbOffset(buffer)
  return offset ? buffer.slice(0, offset) : buffer
}

function frameThumbnail(buffer) {
  const offset = thumbOffset(buffer)
  const length = buffer.byteLength - offset - 8
  if (!offset || length < 260 || new DataView(buffer).getUint32(buffer.byteLength - 8, true) !== length) return null
  return new Uint8Array(buffer, offset, length)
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
  frameThumbnail,
  calibratedMix,
  nearestTwo,
  INK_NAMES,
  INKS,
  MIX_TARGETS,
  PANEL_WIDTH,
  PANEL_HEIGHT,
}
