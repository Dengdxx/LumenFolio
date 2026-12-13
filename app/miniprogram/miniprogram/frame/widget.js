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

/** 保留用户换行，按实际绘制粗体测宽，超出一页时阻止上传，避免悄悄截断。 */
function lines(ctx, body) {
  ctx.font = "bold 52px sans-serif"
  const rows = []
  for (const line of body.split("\n")) {
    let row = ""
    for (const char of Array.from(line)) {
      if (ctx.measureText(row + char).width > 996) {
        rows.push(row)
        row = ""
      }
      row += char
    }
    rows.push(row)
  }
  if (rows.length > 12) throw new Error("正文超过一页，请缩短到 12 行以内")
  return rows
}

function memo(ctx, body) {
  const rows = lines(ctx, body)
  for (let i = 0; i < 12; i++) {
    const y = 404 + i * 92
    rect(ctx, 88, y + 48, 1024, 2, BLUE)
    if (rows[i]) label(ctx, rows[i], 100, y + 16, 52, INK, "left")
  }
}

function calendar(ctx, day) {
  const date = new Date(day * DAY)
  const year = date.getUTCFullYear()
  const month = date.getUTCMonth()
  label(ctx, String(year), 320, 256, 152)
  label(ctx, String(month + 1).padStart(2, "0"), 920, 256, 204, RED)
  rect(ctx, 60, 446, 1080, 108, INK)
  Array.from("一二三四五六日").forEach((text, i) => label(ctx, text, 150 + i * 150, 500, 48, i > 4 ? GOLD : PAPER))
  const first = (new Date(Date.UTC(year, month, 1)).getUTCDay() + 6) % 7
  const firstUnixDay = Date.UTC(year, month, 1) / DAY
  const total = new Date(Date.UTC(year, month + 1, 0)).getUTCDate()
  for (let n = 1; n <= total; n++) {
    const slot = first + n - 1
    const x = 150 + slot % 7 * 150
    const y = 640 + Math.floor(slot / 7) * 140
    const selected = n === date.getUTCDate()
    const info = almanac.lookup(firstUnixDay + n - 1)
    if (selected) rect(ctx, x - 65, y - 60, 130, 120, RED)
    label(ctx, String(n), x, info.valid ? y - 16 : y, info.valid ? 56 : 66, selected ? PAPER : (slot % 7 >= 5 ? RED : INK))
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
  const delta = target - today
  const header = headerText(title, delta < 0)
  label(ctx, header, 600, 210, headerFontSize(header))
  const date = new Date(target * DAY).toISOString().slice(0, 10).replace(/-/g, "  /  ")
  label(ctx, date, 600, 410, 60, BLUE)
  const value = String(Math.abs(delta))
  const size = value.length > 4 ? 218 : value.length > 3 ? 276 : 352
  label(ctx, value, 600, 798, size, delta < 0 ? BLUE : RED)
  label(ctx, "天", 600, 1120, 88)
  rect(ctx, 520, 1240, 160, 12, GOLD)
  const text = String(wish || "").trim()
  if (text) {
    const wishSize = Math.min(44, Math.floor(960 / Array.from(text).length))
    label(ctx, text, 600, 1360, wishSize, INK)
  }
}

function paint(ctx, model, today = localDay()) {
  rect(ctx, 0, 0, 1200, 1600, PAPER)
  const color = model.kind === "memo" ? GREEN : model.kind === "calendar" ? BLUE : RED
  rect(ctx, 60, 52, 1080, 12, INK)
  rect(ctx, 60, 52, 210, 12, color)
  rect(ctx, 60, 1530, 1080, 8, INK)
  const title = String(model.title || "").trim()
  if (model.kind === "calendar") {
    calendar(ctx, today)
    const info = almanac.lookup(today)
    const note = String(model.body || "").trim()
    const monthQuote = almanac.MONTHLY_QUOTES[new Date(today * DAY).getUTCMonth()] || ""
    const footerNote = note || monthQuote
    if (info.valid) {
      label(ctx, info.summary, 600, 1446, 28, INK)
      if (footerNote) {
        const noteSize = Math.min(34, Math.floor(1020 / Array.from(footerNote).length))
        label(ctx, footerNote, 600, 1494, noteSize, BLUE)
      }
    } else if (footerNote) {
      label(ctx, footerNote, 600, 1466, 42, BLUE)
    }
  } else if (model.kind === "memo") {
    if (!title) throw new Error("请填写标题")
    label(ctx, title, 600, 210, headerFontSize(title))
    rect(ctx, 88, 320, 1024, 12, GREEN)
    memo(ctx, model.body)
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
