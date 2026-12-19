const assert = require("node:assert/strict")
const almanac = require("../miniprogram/frame/almanac")

assert.equal(almanac.ATLAS_LABELS.length, 112)
assert.equal(almanac.MONTHLY_QUOTES.length, 12)

const sample = almanac.lookup(Date.parse("2026-12-13T00:00:00Z") / 86400000)
assert.equal(sample.valid, true)
assert.equal(sample.lunarMonth, 11)
assert.equal(sample.lunarDay, 5)
assert.equal(sample.cellText, "初五")
assert.match(sample.summary, /马年 · 农历冬月初五 · 星期日 · 9天后冬至/)

const eve = almanac.lookup(Date.parse("2025-01-28T00:00:00Z") / 86400000)
assert.equal(eve.cellKind, "festival")
assert.equal(eve.cellText, "除夕")

const leapSix = almanac.lookup(Date.parse("2025-07-25T00:00:00Z") / 86400000)
assert.equal(leapSix.leap, true)
assert.equal(leapSix.cellText, "闰六月")

const solstice = almanac.lookup(Date.parse("2026-12-22T00:00:00Z") / 86400000)
assert.equal(solstice.cellKind, "term")
assert.equal(solstice.cellText, "冬至")
assert.match(solstice.summary, /今日冬至/)

// 用轻量 mock ctx 验证三类组件排版行为，不依赖原生画布扩展。
function mockCtx() {
  const texts = []
  const rects = []
  const fonts = []
  return {
    texts,
    rects,
    fonts,
    fillStyle: "",
    textAlign: "",
    textBaseline: "",
    set font(v) { this._font = v; fonts.push(v) },
    get font() { return this._font || "" },
    fillRect(x, y, w, h) { rects.push({ x, y, w, h, color: this.fillStyle }) },
    fillText(text, x, y) { texts.push({ text, x, y, color: this.fillStyle, font: this._font }) },
    measureText(text) { return { width: Array.from(text).length * 40 } },
  }
}

const widget = require("../miniprogram/frame/widget")

// 1. 月历：不画“日历”标题，留空时自动填充当月寄语，包含农历与节气。
{
  const ctx = mockCtx()
  const day = Date.parse("2026-12-13T00:00:00Z") / 86400000
  widget.paint(ctx, { kind: "calendar", title: "日历", body: "", target: 0 }, day)
  assert.equal(ctx.texts.some((t) => t.text === "日历"), false)
  assert.equal(ctx.texts.some((t) => t.text === "初五"), true)
  assert.equal(ctx.texts.some((t) => t.text === "冬至"), true)
  assert.equal(ctx.texts.some((t) => t.text === almanac.MONTHLY_QUOTES[11]), true)
}

// 2. 纪念日：双向计时，第一行显示“距离xxx已经或距xxx还有”，支持自定义祝福语。
{
  const day = Date.parse("2026-12-13T00:00:00Z") / 86400000
  const futureCtx = mockCtx()
  widget.paint(futureCtx, { kind: "countdown", title: "新年", body: "岁岁常欢愉", target: day + 19 }, day)
  assert.equal(futureCtx.texts.some((t) => t.text === "距新年还有"), true)
  assert.equal(futureCtx.texts.some((t) => t.text === "19"), true)
  assert.equal(futureCtx.texts.some((t) => t.text === "岁岁常欢愉"), true)

  const pastCtx = mockCtx()
  widget.paint(pastCtx, { kind: "countdown", title: "相恋", body: "", target: day - 365 }, day)
  assert.equal(pastCtx.texts.some((t) => t.text === "距离相恋已经"), true)
  assert.equal(pastCtx.texts.some((t) => t.text === "365"), true)
  assert.equal(pastCtx.texts.some((t) => t.text.includes("+")), false)

  const longWishCtx = mockCtx()
  const longWish = "愿我们年年岁岁常相伴，山川湖海共此时，岁岁平安皆顺遂"
  widget.paint(longWishCtx, { kind: "countdown", title: "周年", body: longWish, target: day - 100 }, day)
  const wishLines = longWishCtx.texts.filter((t) => t.y >= 1260 && t.y <= 1460)
  assert.equal(wishLines.length > 1, true)
  assert.equal(wishLines.map((t) => t.text).join(""), longWish)
}

// 3. 备忘录：按 bold 52px 测宽，并下移到接近横线（y=408, 线在 y=442）。
{
  const ctx = mockCtx()
  widget.paint(ctx, { kind: "memo", title: "清单", body: "第一行", target: 0 }, 20800)
  assert.equal(ctx.fonts.includes("bold 52px sans-serif"), true)
  const row = ctx.texts.find((t) => t.text === "第一行")
  assert.ok(row)
  assert.equal(row.y, 408)
}

// 超长寄语不能缩成小字或静默截断。
assert.throws(() => widget.paint(mockCtx(), { kind: "calendar", title: "月历", body: "好".repeat(80) }), /寄语过长/)
assert.throws(() => widget.paint(mockCtx(), { kind: "countdown", target: 20800, title: "新年", body: "好".repeat(150) }), /祝福语超过/)
console.log("widget ok")
