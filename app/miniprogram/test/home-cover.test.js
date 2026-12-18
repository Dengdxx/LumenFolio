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

test("未打开图库时补图，重启、离线和重连均复用；USB 写入和重置失效", async () => {
  const { coverEntries, forgetDeviceThumbs } = require("../miniprogram/frame/thumb")
  const { forgetGallery } = require("../miniprogram/frame/gallery-cache")
  const store = { lastFrame: { identity: "A" } }
  const files = new Set()
  global.wx = {
    env: { USER_DATA_PATH: "local" },
    getStorageSync: key => store[key],
    setStorageSync: (key, value) => { store[key] = value },
    removeStorageSync: key => { delete store[key] },
    getFileSystemManager: () => ({
      accessSync(path) { if (!files.has(path)) throw Error("missing") },
      writeFile({ filePath, success }) { files.add(filePath); success() },
      unlink({ filePath }) { files.delete(filePath) },
      readdir({ success }) { success({ files: [...files].map(path => path.slice(6)) }) },
    }),
  }
  const status = { current_frame: "tower.bin", card_id: "card", gallery_version: 17, usb_revision: 0 }
  let requests = 0
  const session = {
    identity: "A", lastStatus: status,
    link: { async request() { requests++; return { status: 200, body: new ArrayBuffer(9600) } } },
  }
  const createPage = () => ({ data: {}, setData(patch) { Object.assign(this.data, patch) } })
  let page = createPage()
  try {
    rememberCurrent("A", status)
    observe(page, { current: () => session }, true)
    await new Promise(resolve => setTimeout(resolve, 650))
    const path = page.data.liveImage
    assert.ok(files.has(path))
    assert.equal(coverEntries()[0].path, path)
    detach(page)
    files.add("local/frame-thumb-1-2.bmp")
    global.App = app => app.onLaunch()
    require("../miniprogram/app")
    assert.deepEqual([...files], [path])
    page = createPage()
    observe(page, { current: () => null }, true)
    assert.equal(page.data.liveImage, path)
    observe(page, { current: () => session }, true)
    assert.equal(page.data.liveImage, path)
    assert.equal(page.data.coverLoading, false)
    assert.equal(requests, 1)
    status.usb_revision++
    rememberCurrent("A", status)
    observe(page, { current: () => session }, true)
    assert.equal(page.data.liveImage, "")
    assert.equal(page.data.coverLoading, true)
    observe(page, { current: () => null }, true)
    assert.equal(page.data.liveImage, "")
    forgetDeviceThumbs("A")
    forgetGallery("A")
    observe(page, { current: () => null }, true)
    assert.equal(page.data.hasLast, false)
    assert.equal(files.size, 0)
  } finally {
    detach(page)
    delete global.wx
    delete global.App
  }
})

test("首页最多保留 16 张小图，写入失败保留旧文件，重置只清理目标设备", () => {
  const { saveCover, findCover, coverEntries, forgetDeviceThumbs } = require("../miniprogram/frame/thumb")
  const store = {}
  const removed = []
  global.wx = {
    env: { USER_DATA_PATH: "local" },
    getStorageSync: key => store[key],
    setStorageSync: (key, value) => { store[key] = value },
    getFileSystemManager: () => ({ unlink: ({ filePath }) => removed.push(filePath) }),
  }
  const path = index => "local/frame-thumb-1-" + index + ".bmp"
  try {
    for (let i = 0; i < 17; i++) saveCover(i === 1 ? "B" : "A", String(i), path(i))
    assert.equal(coverEntries().length, 16)
    assert.deepEqual(removed, [path(0)])
    forgetDeviceThumbs("A")
    assert.equal(coverEntries().length, 1)
    wx.setStorageSync = () => { throw Error("quota") }
    assert.equal(saveCover("B", "1", path(18)), false)
    assert.equal(findCover("1"), path(1))
    assert.ok(!removed.includes(path(1)))
  } finally {
    delete global.wx
  }
})
