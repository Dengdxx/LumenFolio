const assert = require("node:assert/strict")
const label = require("../miniprogram/frame/city-label")

function whitePixels() {
  const pixels = new Uint8ClampedArray(label.WIDTH * label.HEIGHT * 4)
  for (let index = 0; index < pixels.length; index += 4) {
    pixels[index] = 255
    pixels[index + 1] = 255
    pixels[index + 2] = 255
    pixels[index + 3] = 255
  }
  return pixels
}

async function testPackCityLabelBitmap() {
  const pixels = whitePixels()
  const black = [
    [0, 0],
    [7, 0],
    [8, 0],
    [479, 39],
  ]
  for (const [x, y] of black) {
    const offset = (y * label.WIDTH + x) * 4
    pixels[offset] = 0
    pixels[offset + 1] = 0
    pixels[offset + 2] = 0
  }
  const packed = label.packCityLabelPixels(pixels)
  assert.equal(packed.length, label.BYTES)
  assert.equal(packed[0], 0x81)
  assert.equal(packed[1], 0x80)
  assert.equal(packed[label.BYTES - 1], 0x01)
  assert.equal(label.bytesToHex(packed).slice(0, 4), "8180")
}

async function testRenderCityLabelReturnsCompactHex() {
  const pixels = whitePixels()
  pixels[0] = 0
  pixels[1] = 0
  pixels[2] = 0
  const calls = []
  const ctx = {
    fillStyle: "",
    font: "",
    textAlign: "",
    textBaseline: "",
    fillRect(...args) { calls.push(["fillRect", ...args]) },
    measureText(text) { calls.push(["measureText", text]); return { width: 64 } },
    fillText(...args) { calls.push(["fillText", ...args]) },
    getImageData(x, y, width, height) {
      assert.deepEqual([x, y, width, height], [0, 0, label.WIDTH, label.HEIGHT])
      return { data: pixels }
    },
  }
  const result = label.renderCityLabel("苏州市", {
    createCanvas({ width, height }) {
      assert.deepEqual([width, height], [label.WIDTH, label.HEIGHT])
      return { getContext: () => ctx }
    },
  })
  assert.equal(result.width, 480)
  assert.equal(result.height, 40)
  assert.match(result.hex, /^[0-9a-f]{4800}$/)
  assert.ok(result.hex.startsWith("80"))
  assert.equal(ctx.textAlign, "right")
  assert.equal(ctx.textBaseline, "middle")
  assert.ok(calls.some((entry) => entry[0] === "fillText" && entry[1] === "苏州市"))
}

async function testCityDisplayNameAndValidation() {
  assert.equal(label.cityDisplayName({ city: "苏州市", name: "姑苏区" }), "苏州市 · 姑苏区")
  assert.equal(label.cityDisplayName({ city: "天津市", name: "南开" }), "天津市 · 南开")
  assert.equal(label.cityDisplayName({ city: "上海市", name: "松江" }), "上海市 · 松江")
  assert.equal(label.cityDisplayName({ city: "三亚市", name: "三亚" }), "三亚市")
  assert.equal(label.cityDisplayName({ city: "", name: "黄浦区" }), "黄浦区")
  assert.equal(label.cityDisplayName(null), "")
  assert.throws(() => label.renderCityLabel("", { createCanvas() {} }), /不能为空/)
  assert.throws(() => label.renderCityLabel("城".repeat(25), { createCanvas() {} }), /过长/)
  assert.throws(() => label.packCityLabelPixels(new Uint8ClampedArray(10), 10, 10), /480×40/)
}

Promise.resolve()
  .then(testPackCityLabelBitmap)
  .then(testRenderCityLabelReturnsCompactHex)
  .then(testCityDisplayNameAndValidation)
  .then(() => console.log("city-label ok"))
  .catch((error) => {
    console.error(error)
    process.exitCode = 1
  })
