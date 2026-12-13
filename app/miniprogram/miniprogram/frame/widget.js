/** 1200×1600 组件模板。动态区域和字形尺寸与固件 widget.cpp 的 LFW1/LFW2/LFW3 对齐。 */
const almanac = require("./almanac")
const dither = require("./dither")
const { textBytes } = require("./link")

const DAY = 86400000
const PAPER = "#f5f5f0"
const INK = "#2d2b55"
const BLUE = "#607ecb"
const RED = "#de5240"
const GOLD = "#ffc906"
const GREEN = "#949e5a"

function localDay(now = Date.now()) {
  return Math.floor((now + 8 * 3600000) / DAY)
}

function label(ctx, text, x, y, size, color = INK, align = "center") {
  ctx.fillStyle = color
  ctx.textAlign = align
  ctx.textBaseline = "middle"
  ctx.font = `bold ${size}px sans-serif`
  ctx.fillText(text, x, y)
}

function rect(ctx, x, y, w, h, color) {
  ctx.fillStyle = color
  ctx.fillRect(x, y, w, h)
}

/** 按画布字号实测换行，保留显式换行符。 */
function wrapText(ctx, text, maxWidth, fontSize) {
  ctx.font = `bold ${fontSize}px sans-serif`
  const rows = []
  for (const line of String(text || "").split("\n")) {
    let row = ""
    for (const char of Array.from(line)) {
      if (row && ctx.measureText(row + char).width > maxWidth) {
        rows.push(row)
        row = ""
      }
      row += char
    }
    rows.push(row)
  }
  return rows
}

/** 保留用户换行，按实际绘制粗体测宽，超出一页时阻止上传，避免悄悄截断。 */
function lines(ctx, body) {
  const rows = wrapText(ctx, body, 952, 52)
  if (rows.length > 12) throw new Error("正文超过一页，请缩短到 12 行以内")
  return rows
}

function memo(ctx, body, title) {
  rect(ctx, 68, 68, 1088, 1488, INK)
  rect(ctx, 56, 56, 1088, 1488, INK)
  rect(ctx, 62, 62, 1076, 1476, PAPER)
  rect(ctx, 62, 62, 1076, 22, GREEN)
  for (const x of [180, 460, 740, 1020]) rect(ctx, x - 24, 84, 48, 8, GOLD)
  label(ctx, title, 600, 190, Math.min(82, Math.floor(960 / Math.max(1, Array.from(title).length))))
  rect(ctx, 62, 286, 1076, 6, INK)
  rect(ctx, 62, 292, 280, 6, GREEN)
  rect(ctx, 114, 300, 2, 1228, RED)
  rect(ctx, 122, 300, 2, 1228, RED)
  const rows = lines(ctx, body)
  for (let i = 0; i < 12; i++) {
    const y = 390 + i * 94
    rect(ctx, 62, y + 52, 1076, 2, BLUE)
    if (rows[i]) label(ctx, rows[i], 144, y + 18, 52, INK, "left")
  }
  rect(ctx, 960, 1520, 156, 6, GREEN)
}

function calendar(ctx, day) {
  const date = new Date(day * DAY)
  const year = date.getUTCFullYear()
  const month = date.getUTCMonth()
  rect(ctx, 56, 56, 1088, 6, INK)
  rect(ctx, 56, 56, 260, 10, BLUE)
  label(ctx, String(year), 290, 190, 148)
  label(ctx, "公历 · 农历月历", 290, 298, 30, BLUE)
  rect(ctx, 598, 104, 4, 212, INK)
  label(ctx, String(month + 1).padStart(2, "0"), 835, 205, 204, RED)
  rect(ctx, 1036, 142, 24, 12, GOLD)
  label(ctx, "月", 1048, 250, 64, INK)
  rect(ctx, 56, 352, 1088, 4, INK)

  // 日历主体外框 + 深色星期栏 + 6 行蓝色分割细线（与 widget.cpp 跨日局部重绘对齐）。
  rect(ctx, 56, 376, 1088, 968, INK)
  rect(ctx, 60, 464, 1080, 876, PAPER)
  Array.from("一二三四五六日").forEach((text, i) => label(ctx, text, 150 + i * 150, 420, 44, i > 4 ? GOLD : PAPER))
  for (let row = 0; row < 5; row++) {
    rect(ctx, 76, 612 + row * 142, 1048, 2, BLUE)
  }

  const first = (new Date(Date.UTC(year, month, 1)).getUTCDay() + 6) % 7
  const firstUnixDay = Date.UTC(year, month, 1) / DAY
  const total = new Date(Date.UTC(year, month + 1, 0)).getUTCDate()
  for (let n = 1; n <= total; n++) {
    const slot = first + n - 1
    const x = 150 + slot % 7 * 150
    const y = 542 + Math.floor(slot / 7) * 142
    const selected = n === date.getUTCDate()
    const info = almanac.lookup(firstUnixDay + n - 1)
    if (selected) {
      rect(ctx, x - 67, y - 58, 134, 116, RED)
      rect(ctx, x - 67, y - 58, 134, 8, GOLD)
    }
    label(ctx, String(n), x, info.valid ? y - 16 : y, info.valid ? 54 : 64, selected ? PAPER : (slot % 7 >= 5 ? RED : INK))
    if (info.valid) {
      const subColor = selected ? PAPER : (info.cellKind === "festival" ? RED : info.cellKind === "term" ? BLUE : INK)
      label(ctx, info.cellText, x, y + 32, 24, subColor)
    }
  }
}

function headerText(title, past) {
  return past ? `距${title}已经` : `距${title}还有`
}

function headerFontSize(text) {
  return Math.min(86, Math.floor(1020 / Math.max(1, Array.from(text).length)))
}

function countdown(ctx, target, today, wish = "", title = "") {
  rect(ctx, 56, 56, 1088, 6, INK)
  rect(ctx, 56, 56, 220, 10, RED)
  const delta = target - today
  const header = headerText(title, delta < 0)
  label(ctx, header, 600, 186, headerFontSize(header))

  rect(ctx, 318, 296, 580, 72, GOLD)
  rect(ctx, 310, 288, 580, 72, INK)
  rect(ctx, 314, 292, 572, 64, PAPER)
  const date = new Date(target * DAY).toISOString().slice(0, 10).replace(/-/g, "  /  ")
  label(ctx, date, 600, 324, 44, INK)

  rect(ctx, 114, 438, 1000, 670, INK)
  rect(ctx, 100, 424, 1000, 670, INK)
  rect(ctx, 106, 430, 988, 658, PAPER)
  rect(ctx, 106, 430, 988, 18, GOLD)

  const value = String(Math.abs(delta))
  const size = value.length > 4 ? 218 : value.length > 3 ? 276 : 352
  label(ctx, value, 600, 728, size, delta < 0 ? BLUE : RED)
  rect(ctx, 410, 1015, 90, 6, GOLD)
  label(ctx, "天", 600, 1018, 68, INK)
  rect(ctx, 700, 1015, 90, 6, GOLD)

  rect(ctx, 56, 1170, 1088, 4, INK)
  const text = String(wish || "").trim()
  if (text) {
    let wishSize = 44
    let wishRows = wrapText(ctx, text, 960, wishSize)
    if (wishRows.length > 2) {
      wishSize = 34
      wishRows = wrapText(ctx, text, 960, wishSize)
    }
    if (wishRows.length > 3) {
      wishSize = 28
      wishRows = wrapText(ctx, text, 960, wishSize)
    }
    const maxRows = 4
    if (wishRows.length > maxRows) {
      wishSize = Math.max(20, Math.floor(wishSize * 0.8))
      wishRows = wrapText(ctx, text, 960, wishSize).slice(0, maxRows)
    }
    const step = Math.round(wishSize * 1.45)
    const startY = 1358 - ((wishRows.length - 1) * step) / 2
    rect(ctx, 520, Math.min(1245, startY - wishSize / 2 - 44), 160, 8, GOLD)
    wishRows.forEach((row, i) => label(ctx, row, 600, startY + i * step, wishSize, INK))
  } else {
    rect(ctx, 520, 1345, 160, 8, GOLD)
  }
  rect(ctx, 56, 1528, 1088, 6, INK)
  rect(ctx, 56, 1528, 180, 10, GOLD)
}

function paint(ctx, model, today = localDay()) {
  rect(ctx, 0, 0, 1200, 1600, PAPER)
  const title = String(model.title || "").trim()
  if (model.kind === "calendar") {
    calendar(ctx, today)
    const info = almanac.lookup(today)
    const note = String(model.body || "").trim()
    const monthQuote = almanac.MONTHLY_QUOTES[new Date(today * DAY).getUTCMonth()] || ""
    const footerNote = note || monthQuote
    if (info.valid) {
      label(ctx, info.summary, 600, 1404, 30, INK)
      rect(ctx, 56, 1446, 1088, 2, INK)
      rect(ctx, 56, 1446, 8, 90, BLUE)
      if (footerNote) {
        const noteSize = Math.min(36, Math.floor(1000 / Array.from(footerNote).length))
        label(ctx, footerNote, 600, 1492, noteSize, BLUE)
      }
      rect(ctx, 56, 1540, 1088, 4, INK)
    } else if (footerNote) {
      rect(ctx, 56, 1446, 1088, 2, INK)
      rect(ctx, 56, 1446, 8, 90, BLUE)
      label(ctx, footerNote, 600, 1492, 38, BLUE)
      rect(ctx, 56, 1540, 1088, 4, INK)
    }
  } else if (model.kind === "memo") {
    if (!title) throw new Error("请填写标题")
    memo(ctx, model.body, title)
  } else {
    if (!title) throw new Error("请填写事件名称")
    countdown(ctx, model.target, today, model.body, title)
  }
}

/** 手机字体只打包十枚数字，最高位对应最左像素。 */
function digits() {
  const canvas = wx.createOffscreenCanvas({ type: "2d", width: 640, height: 96 })
  const ctx = canvas.getContext("2d")
  rect(ctx, 0, 0, 640, 96, PAPER)
  for (let i = 0; i < 10; i++) label(ctx, String(i), i * 64 + 32, 48, 84)
  const pixels = ctx.getImageData(0, 0, 640, 96).data
  const bits = new Uint8Array(7680)
  for (let y = 0; y < 96; y++) {
    for (let x = 0; x < 640; x++) {
      if (pixels[(y * 640 + x) * 4] < 140) {
        const index = Math.floor(x / 64) * 768 + y * 8 + Math.floor(x % 64 / 8)
        bits[index] |= 128 >> (x % 8)
      }
    }
  }
  return bits
}

const CAL_SPRITE_W = 104
const CAL_SPRITE_H = 28
const CAL_SPRITE_BYTES = CAL_SPRITE_W * CAL_SPRITE_H / 8 // 364 字节/词条
const CAL_QUOTE_W = 720
const CAL_QUOTE_H = 36
const CAL_QUOTE_BYTES = CAL_QUOTE_W * CAL_QUOTE_H / 8 // 3240 字节/每月寄语
const CAL_DAY_BYTES = 6
const ANNIV_HEADER_W = 1104
const ANNIV_HEADER_H = 128

/** 把一批文本按固定单色画布尺寸打包成连续位图。 */
function packBitmaps(texts, width, height, fontSize) {
  const bytesPerEntry = width * height / 8
  const canvas = wx.createOffscreenCanvas({ type: "2d", width, height })
  const ctx = canvas.getContext("2d")
  const out = new Uint8Array(texts.length * bytesPerEntry)
  for (let idx = 0; idx < texts.length; idx++) {
    rect(ctx, 0, 0, width, height, PAPER)
    const size = typeof fontSize === "function" ? fontSize(texts[idx]) : fontSize
    label(ctx, texts[idx], width / 2, height / 2, size)
    const pixels = ctx.getImageData(0, 0, width, height).data
    const base = idx * bytesPerEntry
    for (let y = 0; y < height; y++) {
      for (let x = 0; x < width; x++) {
        if (pixels[(y * width + x) * 4] < 140) {
          out[base + y * (width / 8) + Math.floor(x / 8)] |= 128 >> (x % 8)
        }
      }
    }
  }
  return out
}

/** 打包 112 枚月历农历/节日/节气/星期/生肖词条点阵（每枚 104×28 单色）。 */
function calendarAtlas() {
  return packBitmaps(almanac.ATLAS_LABELS, CAL_SPRITE_W, CAL_SPRITE_H, 24)
}

/** 打包 1–12 月预设寄语点阵（每句 720×36 单色），供留空时离线跨月切换。 */
function calendarQuotes() {
  return packBitmaps(almanac.MONTHLY_QUOTES, CAL_QUOTE_W, CAL_QUOTE_H, 34)
}

/** 打包「距xxx还有」与「距xxx已经」两枚 1104×128 单色头图，供固件离线跨日切换方向。 */
function countdownHeaders(title) {
  const safeTitle = String(title || "").trim()
  return packBitmaps(
    [headerText(safeTitle, false), headerText(safeTitle, true)],
    ANNIV_HEADER_W,
    ANNIV_HEADER_H,
    headerFontSize,
  )
}

/** 从上传日前一月起打包最多 1096 天（约 3 年）的紧凑日序索引，供固件离线跨日更新。 */
function calendarDays(today) {
  const startDay = Math.max(almanac.BASE_DAY, Math.min(almanac.END_DAY - 1, today - 31))
  const dayCount = Math.min(1096, Math.max(0, almanac.END_DAY - startDay))
  const out = new Uint8Array(4 + dayCount * CAL_DAY_BYTES)
  out[0] = startDay & 0xff
  out[1] = (startDay >> 8) & 0xff
  out[2] = dayCount & 0xff
  out[3] = (dayCount >> 8) & 0xff
  for (let i = 0; i < dayCount; i++) {
    const info = almanac.lookup(startDay + i)
    const colorType = info.cellKind === "festival" ? 1 : info.cellKind === "term" ? 2 : 0
    const off = 4 + i * CAL_DAY_BYTES
    out[off] = info.cellLabelIndex & 0xff
    out[off + 1] = (colorType & 0x03) | ((info.zodiacIndex & 0x0f) << 2)
    out[off + 2] = info.monthIndex & 0xff
    out[off + 3] = (info.lunarDay - 1) & 0xff
    out[off + 4] = info.nextTermIndex >= 0 ? info.nextTermIndex : 0xff
    out[off + 5] = info.nextTermDays >= 0 ? info.nextTermDays : 0
  }
  return out
}

function encode(model, today = localDay()) {
  const canvas = wx.createOffscreenCanvas({ type: "2d", width: 1200, height: 1600 })
  const ctx = canvas.getContext("2d")
  paint(ctx, model, today)
  const image = ctx.getImageData(0, 0, 1200, 1600)
  const frame = dither.encode(dither.renderSync(image.data, 1200, 1600, 0))
  const metadata = new Uint8Array(textBytes(JSON.stringify(model)))
  if (metadata.length > 4096) throw new Error("组件内容过长")
  if (model.kind === "calendar") {
    const atlas = calendarAtlas()
    const quotes = calendarQuotes()
    const days = calendarDays(today)
    const prefix = 4 + 7680 + atlas.length + quotes.length + days.length
    const data = new Uint8Array(frame.byteLength + prefix + metadata.length)
    data.set(new Uint8Array(frame))
    data.set([76, 70, 87, 50], frame.byteLength) // LFW2
    data.set(digits(), frame.byteLength + 4)
    data.set(atlas, frame.byteLength + 7684)
    data.set(quotes, frame.byteLength + 7684 + atlas.length)
    data.set(days, frame.byteLength + 7684 + atlas.length + quotes.length)
    data.set(metadata, frame.byteLength + prefix)
    return data.buffer
  }
  if (model.kind === "countdown") {
    const headers = countdownHeaders(model.title)
    const data = new Uint8Array(frame.byteLength + 7684 + headers.length + metadata.length)
    data.set(new Uint8Array(frame))
    data.set([76, 70, 87, 51], frame.byteLength) // LFW3
    data.set(digits(), frame.byteLength + 4)
    data.set(headers, frame.byteLength + 7684)
    data.set(metadata, frame.byteLength + 7684 + headers.length)
    return data.buffer
  }
  const data = new Uint8Array(frame.byteLength + 7684 + metadata.length)
  data.set(new Uint8Array(frame))
  data.set([76, 70, 87, 49], frame.byteLength)
  data.set(metadata, frame.byteLength + 7684)
  return data.buffer
}

module.exports = { localDay, paint, encode }
