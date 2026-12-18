const test = require("node:test")
const assert = require("node:assert/strict")
const { observe, detach } = require("../miniprogram/frame/live")
const { saveGallery, readGallery, rememberCurrent, thumbCacheKey } = require("../miniprogram/frame/gallery-cache")
const { saveThumbIndex } = require("../miniprogram/frame/thumb")

test("首页按设备、日期与版本复用组件图，只记录刷完的画面", () => {
  const store = { lastFrame: { identity: "A" } }
  global.wx = {
    getStorageSync: key => store[key],
    setStorageSync: (key, value) => { store[key] = value },
    getFileSystemManager: () => ({ accessSync() {} }),
  }
  const item = { id: "LF-countdown-1797348706855.bin", revision: "1" }
  const status = { card_id: "1", usb_revision: 5, gallery_version: 10, current_frame: "old.bin" }
  const session = { identity: "A", lastStatus: status }
  saveGallery(session, { pictures: [item] })
  const key = thumbCacheKey(session, item)
  assert.match(key, /:\d{4}-\d{2}-\d{2}:usb5$/)
  saveThumbIndex(new Map([[key, "preview.bmp"]]))
  const page = { data: {}, setData(patch) { Object.assign(this.data, patch) } }
  const sync = () => observe(page, { current: () => session }, true)
  try {
    status.pending_frame = item.id
    sync()
    assert.equal(page.data.liveImage, "preview.bmp")
    assert.equal(readGallery("A").current, "old.bin")
    status.current_frame = item.id
    status.pending_frame = ""
    rememberCurrent("A", status)
    assert.equal(readGallery("A").current, item.id)
    observe(page, { current: () => null }, true)
    assert.equal(page.data.liveImage, "preview.bmp")
    for (const field of ["card_id", "usb_revision", "gallery_version"]) {
      const value = status[field]
      status[field] = 99
      sync()
      assert.equal(page.data.liveImage, "")
      status[field] = value
    }
    session.identity = "B"
    sync()
    assert.equal(page.data.liveImage, "")
  } finally {
    detach(page)
    delete global.wx
  }
})

test("缺图只通过当前蓝牙读取，离页后迟到的图片失效", async () => {
  const page = { data: {}, setData(patch) { Object.assign(this.data, patch) } }
  let reply
  const session = {
    identity: "A",
    lastStatus: { current_frame: "test.bin", gallery_version: 1 },
    link: {
      kind: "bluetooth",
      request(method, path, options) {
        assert.equal(method, "GET")
        assert.equal(path, "/frame/thumb")
        assert.deepEqual(options.query, { source: "sd", id: "test.bin", scale: "20" })
        return new Promise(resolve => { reply = resolve })
      },
    },
  }
  observe(page, { current: () => session }, true)
  const signal = page.coverSignal
  await new Promise(resolve => setTimeout(resolve, 620))
  detach(page)
  assert.equal(signal.aborted, true)
  reply({ status: 200, body: new ArrayBuffer(9600) })
  await Promise.resolve()
  assert.equal(page.data.liveImage, "")
})
