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
  const session = { identity: "A", lastStatus: status, link: { kind: "bluetooth" } }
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
        assert.deepEqual(options.query, { source: "sd", id: "test.bin", scale: "20", format: "lth3" })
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

test("LTH3 行差分无损恢复 RGB565，损坏的压缩流拒绝显示", () => {
  const { deflateSync } = require("node:zlib")
  const { bmpFromThumb } = require("../miniprogram/frame/thumb")
  const count = 60 * 80
  const raw = Buffer.alloc(count * 2)
  const delta = Buffer.alloc(count * 3)
  for (let row = 0; row < count; row += 60) {
    let previous = [0, 0, 0]
    for (let x = 0; x < 60; x++) {
      const i = row + x
      const r = (i * 3) % 32, g = (i * 17) % 64, b = (i * 11) % 32
      raw.writeUInt16LE((r << 11) | (g << 5) | b, i * 2)
      const next = [g, r - (g >> 1), b - (g >> 1)]
      next.forEach((value, plane) => { delta[i + plane * count] = value - previous[plane] })
      previous = next
    }
  }
  const encoded = Buffer.concat([Buffer.from("LTH3"), deflateSync(delta)])
  assert.deepEqual(bmpFromThumb(encoded, 60, 80), bmpFromThumb(raw, 60, 80))
  encoded[encoded.length - 1] ^= 1
  assert.throws(() => bmpFromThumb(encoded, 60, 80))
})

test("首页复用已有 Wi-Fi，连接失败后走蓝牙", async () => {
  const calls = []
  const session = {
    identity: "A", lastStatus: { current_frame: "a.bin", gallery_version: 1 },
    lanSession: { identity: "A", link: { async request() { calls.push("wifi"); throw Error("offline") } } },
    lastLanOkAt: Date.now(), lanIdleWindowMs: () => 6000, setWifiWarmState() {},
    link: { kind: "bluetooth", async request() { calls.push("ble"); return { status: 503 } } },
  }
  const page = { data: {}, setData(patch) { Object.assign(this.data, patch) } }
  observe(page, { current: () => session }, true)
  await new Promise(resolve => setTimeout(resolve, 300))
  detach(page)
  assert.deepEqual(calls, ["wifi", "ble"])
  assert.equal(session.lanSession, null)
  assert.equal(page.data.coverRetry, true)
})

test("蓝牙只发送主帧，送屏回执成功后首页和图库共享原帧预览", async () => {
  const { FrameSession } = require("../miniprogram/frame/session")
  const { encode, stripThumbTrailer } = require("../miniprogram/frame/dither")
  const { loadThumbIndex } = require("../miniprogram/frame/thumb")
  const storage = {}
  let file
  global.wx = {
    env: { USER_DATA_PATH: "local" },
    getStorageSync: key => storage[key],
    setStorageSync: (key, value) => { storage[key] = value },
    getFileSystemManager: () => ({ writeFile(options) { file = options; options.success() } }),
  }
  const frame = encode(new Uint8Array(1200 * 1600), { thumb: true, compress: true })
  const id = "Film 2.bin"
  const receipt = { id: 7, revision: "2:1:123:4", card_id: 1, usb_revision: 3, gallery_version: 9 }
  const session = new FrameSession({
    kind: "bluetooth",
    async request(method, path, options) {
      assert.equal(path, "/frame/transfer")
      assert.equal(file, undefined)
      if (method === "POST") {
        assert.equal(options.query.id, id)
        assert.equal(options.body.byteLength, stripThumbTrailer(frame).byteLength)
        return { status: 202, body: Buffer.from(JSON.stringify(receipt)) }
      }
      return { status: 200, body: Buffer.from('{"stage":"done","message":"ok"}') }
    },
  })
  session.identity = "frame"
  session.lastStatus = { ...receipt, pending_frame: id, display_state: "busy" }
  const page = { data: {}, setData(patch) { Object.assign(this.data, patch) } }
  try {
    observe(page, { current: () => session, subscribe(sync) { session.onTransferState = sync } }, true)
    assert.equal(page.data.liveImage, "")
    assert.equal(await session.sendFrame(frame, "sd", id, null, false, { exactName: true }), "ok")
    const key = thumbCacheKey(session, { id, revision: receipt.revision })
    assert.equal(loadThumbIndex().get(key), file.filePath)
    assert.equal(page.data.liveImage, file.filePath)
    assert.equal(new DataView(file.data).getUint32(18, true), 600)
    assert.equal(new DataView(file.data).getUint32(22, true), 800)
  } finally {
    detach(page)
    delete global.wx
  }
})
