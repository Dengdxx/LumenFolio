const assert = require("node:assert/strict")
const path = require("node:path")
const { FrameSession } = require("../miniprogram/frame/session")

/**
 * 图库主动刷新的回归。
 *
 * 读缓存没有到期时间：相框换卡、别的客户端上传或相框自己改了内容之后，
 * 图库必须能重新取到清单，而没变的图片不重复下载缩略图。
 */
const calls = []

function installRuntime() {
  const storage = {}
  global.wx = {
    getSystemInfoSync: () => ({ platform: "devtools" }),
    getStorageSync: (key) => storage[key] || "",
    setStorageSync: (key, value) => { storage[key] = value },
    removeStorageSync: key => { delete storage[key] },
    switchTab() {},
    vibrateShort() {},
    showToast() {},
  }
  return storage
}

function bufferOf(text) {
  const buffer = Buffer.from(String(text), "utf8")
  return buffer.buffer.slice(buffer.byteOffset, buffer.byteOffset + buffer.byteLength)
}

/** 假链路：统计请求次数。 */
function makeLink() {
  return {
    kind: "bluetooth",
    host: "127.0.0.1",
    deviceId: "38:44:be:cf:25:8a",
    connected: true,
    closed: false,
    async request(method, requestPath) {
      if (requestPath.startsWith("/frames/storage")) {
        calls.push("/frames/storage")
        return { status: 200, headers: {}, body: bufferOf(JSON.stringify({ sd: { used_bytes: 1, total_bytes: 2 } })) }
      }
      if (requestPath.startsWith("/frames")) {
        calls.push("/frames")
        return {
          status: 200,
          headers: {},
          body: bufferOf(JSON.stringify({ available: true, frames: [{ id: "a.bin", name: "a.bin" }] })),
        }
      }
      throw new Error(`unexpected request ${requestPath}`)
    },
    async close() {},
  }
}

function loadGalleryPage(session) {
  const modulePath = path.resolve(__dirname, "../miniprogram/pages/gallery/index.js")
  const workspacePath = require.resolve("../miniprogram/frame/workspace")
  const original = require.cache[workspacePath]
  const fakeWorkspace = {
    current: () => session,
    subscribe: () => () => {},
  }
  require.cache[workspacePath] = { id: workspacePath, filename: workspacePath, loaded: true, exports: fakeWorkspace }
  let definition = null
  const originalPage = global.Page
  global.Page = (def) => { definition = def }
  try {
    delete require.cache[modulePath]
    require(modulePath)
  } finally {
    global.Page = originalPage
    if (original) require.cache[workspacePath] = original
    else delete require.cache[workspacePath]
  }
  return definition
}

function makePage(definition) {
  const page = {
    data: {
      pictures: [], next: "", sd: "", preview: "", previewLoading: false,
      previewError: "", error: "", busy: false, selected: "", rule: null, orderBusy: false,
    },
    setData(patch) { Object.assign(this.data, patch) },
  }
  Object.assign(page, definition)
  return page
}

function makeSession() {
  const real = new FrameSession(makeLink())
  const session = {
    link: real.link,
    lanSession: null,
    lastLanOkAt: 0,
    identity: "38:44:be:cf:25:88",
    wifiWarmState: "idle",
    setWifiWarmState() {},
    prewarmWifi() { return null },
    async transport() { return null },
  }
  session.pictures = (source, after) => real.pictures(source, after)
  session.storage = () => real.storage()
  session.refreshPictures = (source, after) => real.refreshPictures(source, after)
  session.refreshStorage = () => real.refreshStorage()
  session.__real = real
  return session
}

async function testReloadReadsTheListAgain() {
  calls.length = 0
  const session = makeSession()
  const definition = loadGalleryPage(session)
  const page = makePage(definition)
  page.onShow()
  await new Promise((resolve) => setTimeout(resolve, 30))

  const framesAfterShow = calls.filter((call) => call === "/frames").length
  assert.equal(framesAfterShow, 1, `the first show reads the list once, got ${framesAfterShow}`)

  // 模拟相框内容被外部改动：手动刷新必须重新取一次清单。
  await page.reload()
  const framesAfterReload = calls.filter((call) => call === "/frames").length
  assert.equal(framesAfterReload, 2, `a manual reload must read the list again, got ${framesAfterReload}`)
  const storageAfterReload = calls.filter((call) => call === "/frames/storage").length
  assert.equal(storageAfterReload, 2, `a manual reload must read the capacity again, got ${storageAfterReload}`)
  console.log("gallery reload reads the list again ok")
}

async function testReloadKeepsUnchangedThumbnails() {
  calls.length = 0
  const session = makeSession()
  const definition = loadGalleryPage(session)
  const page = makePage(definition)
  page.onShow()
  await new Promise((resolve) => setTimeout(resolve, 30))

  // 缩略图缓存按版本号复用：清单没变时不能把旧缓存清掉。
  page.thumbCache = new Map([["38:44:be:cf:25:88::a.bin::", "thumb-a.bmp"]])
  page.pruneThumbCache(session, [{ id: "a.bin", name: "a.bin" }])
  assert.equal(page.thumbCache.size, 1, "an unchanged picture must keep its thumbnail cache")

  // 手动刷新后缓存仍在，没变的图片不重复下载。
  await page.reload()
  assert.equal(page.thumbCache.size, 1, "a manual reload must not drop unchanged thumbnails")
  console.log("gallery reload keeps unchanged thumbnails ok")
}

async function testStorageGenerationRefreshesAfterShow() {
  calls.length = 0
  const session = makeSession()
  session.checkStorageGeneration = async () => true
  const definition = loadGalleryPage(session)
  const page = makePage(definition)
  page.onShow()
  await new Promise((resolve) => setTimeout(resolve, 30))
  assert.equal(calls.filter((call) => call === "/frames").length, 1)

  page.onHide()
  page.onShow()
  await new Promise((resolve) => setTimeout(resolve, 30))
  assert.equal(calls.filter((call) => call === "/frames").length, 2,
    "a changed SD mount generation must force a fresh list")
  assert.equal(calls.filter((call) => call === "/frames/storage").length, 2,
    "a changed SD mount generation must force fresh capacity")
  console.log("gallery storage generation refresh ok")
}

async function testPreviewQuotaRecovery() {
  installRuntime()
  const session = makeSession()
  const page = makePage(loadGalleryPage(session))
  const item = { id: "new.bin" }
  page.data.pictures = [item]
  page.data.preview = "wxfile://usr/frame-thumb-1-1.bmp"
  page.thumbCache = new Map([
    ["active", page.data.preview],
    ["other", "wxfile://usr/other.bmp"],
    ["old", "wxfile://usr/frame-thumb-2-2.bmp"],
  ])
  const removed = []
  let writes = 0
  let downloads = 0
  session.thumbnail = async () => {
    downloads++
    return { data: new ArrayBuffer(2), width: 1, height: 1 }
  }
  wx.env = { USER_DATA_PATH: "wxfile://usr" }
  wx.getFileSystemManager = () => ({
    writeFile({ success, fail }) {
      writes++
      if (removed.length) success()
      else fail({ errMsg: "writeFile:fail the maximum size of the file storage limit is exceeded" })
    },
    unlinkSync(path) { removed.push(path) },
  })
  await assert.rejects(page.loadThumb(session, item, {}), /storage limit/)
  assert.deepEqual(removed, [])
  assert.equal(page.prefetchFull, true)
  assert.match(await page.loadThumb(session, item), /frame-thumb-/)
  assert.deepEqual(removed, ["wxfile://usr/frame-thumb-2-2.bmp"])
  assert.equal(writes, 3)
  assert.equal(downloads, 2)
}

async function testOfflineSnapshot() {
  installRuntime()
  const session = makeSession()
  const { saveGallery, forgetGallery } = require("../miniprogram/frame/gallery-cache")
  wx.setStorageSync("lastFrame", { identity: session.identity })
  const id = "cached.bin"
  saveGallery(session, { pictures: [{ id, revision: "v1" }] })
  wx.setStorageSync("lumenfolio-thumb-cache-v1", [{ key: session.identity + "::cached.bin::v1", path: "cached.bmp" }])
  const page = makePage(loadGalleryPage(null))
  page.onShow()
  assert.equal(page.data.snapshot, true)
  await page.openPicture({ currentTarget: { dataset: { id } } })
  assert.equal(page.data.preview, "cached.bmp")
  session.prewarmWifi = () => assert.fail("cached gallery woke Wi-Fi")
  const online = makePage(loadGalleryPage(session))
  online.thumbCache = page.thumbCache
  online.data.pictures = page.data.pictures
  online.prewarm()
  forgetGallery(session.identity)
  page.onShow()
  assert.equal(page.data.pictures.length, 0)
}

Promise.resolve()
  .then(testOfflineSnapshot)
  .then(testReloadReadsTheListAgain)
  .then(testReloadKeepsUnchangedThumbnails)
  .then(testStorageGenerationRefreshesAfterShow)
  .then(testPreviewQuotaRecovery)
  .then(() => console.log("gallery-reload ok"))
