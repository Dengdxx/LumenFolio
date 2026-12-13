/** 1200×1600 组件模板。动态区域和字形尺寸与固件 widget.cpp 的 LFW1 对齐。 */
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

/** 保留用户换行，超出一页时阻止上传，避免悄悄截断。 */
function lines(ctx, body) {
  ctx.font = "52px sans-serif"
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
    if (rows[i]) label(ctx, rows[i], 100, y, 52, INK, "left")
  }
}

function calendar(ctx, day) {
  const date = new Date(day * DAY)
  const year = date.getUTCFullYear()
  const month = date.getUTCMonth()
  label(ctx, String(year), 320, 320, 128)
  label(ctx, String(month + 1).padStart(2, "0"), 920, 320, 164, RED)
  rect(ctx, 60, 446, 1080, 108, INK)
  Array.from("一二三四五六日").forEach((text, i) => label(ctx, text, 150 + i * 150, 500, 48, i > 4 ? GOLD : PAPER))
  const first = (new Date(Date.UTC(year, month, 1)).getUTCDay() + 6) % 7
  const total = new Date(Date.UTC(year, month + 1, 0)).getUTCDate()
  for (let n = 1; n <= total; n++) {
    const slot = first + n - 1
    const x = 150 + slot % 7 * 150
    const y = 640 + Math.floor(slot / 7) * 140
    const selected = n === date.getUTCDate()
    if (selected) rect(ctx, x - 65, y - 60, 130, 120, RED)
    label(ctx, String(n), x, y, 66, selected ? PAPER : (slot % 7 >= 5 ? RED : INK))
  }
}

function countdown(ctx, target, today) {
  const delta = target - today
  const date = new Date(target * DAY).toISOString().slice(0, 10).replace(/-/g, "  /  ")
  label(ctx, date, 600, 410, 60, BLUE)
  const value = String(Math.abs(delta))
  const size = value.length > 4 ? 218 : value.length > 3 ? 276 : 352
  label(ctx, delta < 0 ? `+${value}` : value, 600, 798, size, delta < 0 ? BLUE : RED)
  label(ctx, "天", 600, 1120, 88)
  rect(ctx, 520, 1240, 160, 12, GOLD)
  label(ctx, "当天为 0，正号表示已过天数", 600, 1360, 38)
}

function paint(ctx, model, today = localDay()) {
  rect(ctx, 0, 0, 1200, 1600, PAPER)
  const color = model.kind === "memo" ? GREEN : model.kind === "calendar" ? BLUE : RED
  rect(ctx, 60, 52, 1080, 12, INK)
  rect(ctx, 60, 52, 210, 12, color)
  rect(ctx, 60, 1530, 1080, 8, INK)
  const title = model.title.trim()
  if (!title) throw new Error("请填写标题")
  const size = Math.min(86, Math.floor(1020 / Array.from(title).length))
  label(ctx, title, 600, model.kind === "calendar" ? 140 : 210, size)
  if (model.kind === "calendar") {
    calendar(ctx, today)
    label(ctx, model.body, 600, 1466, 42, BLUE)
  } else if (model.kind === "memo") {
    rect(ctx, 88, 320, 1024, 12, GREEN)
    memo(ctx, model.body)
  } else {
    countdown(ctx, model.target, today)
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

function encode(model) {
  const canvas = wx.createOffscreenCanvas({ type: "2d", width: 1200, height: 1600 })
  const ctx = canvas.getContext("2d")
  paint(ctx, model)
  const image = ctx.getImageData(0, 0, 1200, 1600)
  const frame = dither.encode(dither.renderSync(image.data, 1200, 1600, 0))
  const metadata = new Uint8Array(textBytes(JSON.stringify(model)))
  if (metadata.length > 4096) throw new Error("组件内容过长")
  const data = new Uint8Array(frame.byteLength + 7684 + metadata.length)
  data.set(new Uint8Array(frame))
  data.set([76, 70, 87, 49], frame.byteLength)
  if (model.kind !== "memo") data.set(digits(), frame.byteLength + 4)
  data.set(metadata, frame.byteLength + 7684)
  return data.buffer
}

module.exports = { localDay, paint, encode }
