const assert = require("node:assert/strict")
const path = require("node:path")

const PANEL_WIDTH = 1200
const PANEL_HEIGHT = 1600

function loadComposePage() {
  const modulePath = path.resolve(__dirname, "../miniprogram/pages/compose/index.js")
  let definition = null
  const originalPage = global.Page
  global.Page = (page) => { definition = page }
  try {
    delete require.cache[modulePath]
    require(modulePath)
  } finally {
    global.Page = originalPage
  }
  const page = { ...definition, data: { ...definition.data } }
  page.setData = function setData(patch) { Object.assign(this.data, patch) }
  return page
}

function assertFillsFrame(page, width, height, angle) {
  page.crop = { width, height, angle, scale: 0.1, ox: 137, oy: -91 }
  page.repaints = 0
  page.afterCropChange = () => { page.repaints += 1 }
  page.fillToFrame()

  assert.equal(page.crop.angle, angle, "fill must keep the current rotation")
  assert.equal(page.crop.ox, 0, "fill must center the image horizontally")
  assert.equal(page.crop.oy, 0, "fill must center the image vertically")
  assert.equal(page.repaints, 1, "fill must repaint once")

  const cos = Math.cos(angle)
  const sin = Math.sin(angle)
  let maxX = 0
  let maxY = 0
  for (const [x, y] of [
    [-PANEL_WIDTH / 2, -PANEL_HEIGHT / 2],
    [PANEL_WIDTH / 2, -PANEL_HEIGHT / 2],
    [-PANEL_WIDTH / 2, PANEL_HEIGHT / 2],
    [PANEL_WIDTH / 2, PANEL_HEIGHT / 2],
  ]) {
    const imageX = (cos * x + sin * y) / page.crop.scale
    const imageY = (-sin * x + cos * y) / page.crop.scale
    maxX = Math.max(maxX, Math.abs(imageX))
    maxY = Math.max(maxY, Math.abs(imageY))
    assert.ok(maxX <= width / 2 + 1e-7, "left/right frame corners must stay inside the image")
    assert.ok(maxY <= height / 2 + 1e-7, "top/bottom frame corners must stay inside the image")
  }
  assert.ok(
    Math.abs(maxX - width / 2) < 1e-7 || Math.abs(maxY - height / 2) < 1e-7,
    "fill must use the smallest scale that covers the whole frame",
  )
}

const page = loadComposePage()
page.data.busy = false

assertFillsFrame(page, 3000, 2000, 0)
assertFillsFrame(page, 900, 3200, 0)
assertFillsFrame(page, 1600, 1200, Math.PI / 7)
assertFillsFrame(page, 900, 2400, -Math.PI / 2)

const before = { ...page.crop }
page.afterCropChange = () => { throw new Error("busy crop must not repaint") }
page.data.busy = true
page.fillToFrame()
assert.deepEqual(page.crop, before, "busy page must not change the crop")

console.log("compose-fill ok")
