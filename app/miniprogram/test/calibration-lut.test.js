const assert = require("node:assert/strict")
const test = require("node:test")
const { performance } = require("node:perf_hooks")

global.wx = { base64ToArrayBuffer: (value) => Buffer.from(value, "base64") }
const dither = require("../miniprogram/frame/dither")

function distance(first, second) {
  return Math.max(...first.map((value, index) => Math.abs(value - second[index])))
}

test("实拍六色与两墨 LUT 覆盖 6 个纯墨和 45 个实测网点目标", () => {
  assert.equal(dither.INKS.length, 6)
  assert.equal(dither.MIX_TARGETS.length, 45)
  assert.deepEqual(dither.INK_NAMES, ["black", "white", "yellow", "red", "blue", "green"])
  assert.ok(dither.MIX_TARGETS.every((item) => {
    return item.pair.length === 2 &&
      item.pair[0] < item.pair[1] &&
      [0.25, 0.5, 0.75].includes(item.share) &&
      item.rgb.every((value) => Number.isInteger(value) && value >= 0 && value <= 255)
  }))
})

test("实测两墨目标在分段 LUT 上得到零误差和正确面积比例", () => {
  for (const target of dither.MIX_TARGETS) {
    const mix = dither.calibratedMix(target.rgb[0], target.rgb[1], target.rgb[2])
    assert.equal(mix.first, target.pair[0], JSON.stringify(target))
    assert.equal(mix.second, target.pair[1], JSON.stringify(target))
    assert.ok(Math.abs(mix.share - target.share) < 1e-9, JSON.stringify({ target, mix }))
    assert.ok(mix.distance < 1e-9, JSON.stringify({ target, mix }))
  }
})

test("Bayer 4x4 对实测 25/50/75% 网点给出精确面积", () => {
  const width = 8
  const height = 8
  for (const target of dither.MIX_TARGETS) {
    const pixels = new Uint8ClampedArray(width * height * 4)
    for (let index = 0; index < width * height; index += 1) {
      pixels[index * 4] = target.rgb[0]
      pixels[index * 4 + 1] = target.rgb[1]
      pixels[index * 4 + 2] = target.rgb[2]
      pixels[index * 4 + 3] = 255
    }
    const indices = dither.renderSync(pixels, width, height, 2)
    const secondCount = indices.filter((value) => value === target.pair[1]).length
    assert.equal(secondCount, Math.round(width * height * target.share), JSON.stringify(target))
  }
})

test("纯墨目标不被两墨比例误选", () => {
  dither.INKS.forEach((rgb, index) => {
    const mix = dither.calibratedMix(rgb[0], rgb[1], rgb[2])
    assert.ok(mix.distance < 1e-9)
    assert.ok(mix.share === 0 || mix.share === 1)
    assert.equal(dither.nearestTwo(rgb[0], rgb[1], rgb[2], 0.5), index)
  })
})

test("整幅次序抖动走查表热循环，不退回逐像素扫描 60 段色线", () => {
  const width = dither.PANEL_WIDTH
  const height = dither.PANEL_HEIGHT
  const pixels = new Uint8ClampedArray(width * height * 4)
  for (let index = 0; index < pixels.length; index += 4) {
    pixels[index] = (index * 13) & 255
    pixels[index + 1] = (index >> 3) & 255
    pixels[index + 2] = (index >> 7) & 255
    pixels[index + 3] = 255
  }
  const started = performance.now()
  assert.equal(dither.renderSync(pixels, width, height, 2).length, width * height)
  assert.equal(dither.renderSync(pixels, width, height, 13).length, width * height)
  const elapsed = performance.now() - started
  assert.ok(elapsed < 3000, `两次整幅抖动合计 ${elapsed.toFixed(0)} ms，疑似退回逐像素全曲线扫描`)
})
