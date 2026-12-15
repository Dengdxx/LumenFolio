const assert = require("node:assert/strict")
const fs = require("node:fs")
const path = require("node:path")
const { FrameSession } = require("../miniprogram/frame/session")

/**
 * 图库页面的重复请求回归。
 *
 * 真机时间线上，冷启动（reLaunch）时同一条 /frames 与 /frames/storage 各被发了两次。
 * 原因是 onShow 与 subscribe 回调都调用 showSession，而 showSession 的
 * `this.loadingSession !== session` 判断在第一次 refresh 把 loadingSession
 * 置空之后又成立，于是第二次 refresh 被并发发起。
 *
 * 这里用假的 workspace 和假的 session 复现同一条时间线。
 */
const calls = []

function installPageEnvironment() {
  const listeners = new Set()
  let pendingFrames = []
  const link = {
    kind: "bluetooth",
    host: "127.0.0.1",
    deviceId: "38:44:be:cf:25:8a",
    connected: true,
    closed: false,
    async request(method, requestPath, options = {}) {
      const query = Object.entries(options.query || {})
        .map(([key, value]) => `${key}=${value}`)
        .join("&")
      const full = `${requestPath}${query ? `?${query}` : ""}`
      if (full.startsWith("/frames/storage")) {
        calls.push("/frames/storage")
        return { status: 200, headers: {}, body: bufferOf(JSON.stringify({ sd: { used_bytes: 1, total_bytes: 2 } })) }
      }
      if (full.startsWith("/frames")) {
        calls.push("/frames")
        // 首个请求保持未决，直到测试显式放行，模拟相框还没回包时页面被换掉。
        await new Promise((resolve) => pendingFrames.push(resolve))
        return { status: 200, headers: {}, body: bufferOf(JSON.stringify({ available: true, frames: [{ id: "a.bin", name: "a.bin" }] })) }
      }
      throw new Error(`unexpected request ${full}`)
    },
    async close() {},
  }
  const session = {
    link,
    lanSession: null,
    lastLanOkAt: 0,
    identity: "38:44:be:cf:25:88",
    wifiWarmState: "idle",
    setWifiWarmState() {},
    prewarmWifi() { return null },
    async transport() { return null },
  }
  // 用真实的 FrameSession，共享请求的合并逻辑才会生效。
  const real = new FrameSession(link)
  session.pictures = (source, after) => real.pictures(source, after)
  session.storage = () => real.storage()
  global.wx = {
    getSystemInfoSync: () => ({ platform: "devtools" }),
    getStorageSync: () => "",
    setStorageSync: () => {},
    switchTab() {},
    vibrateShort() {},
    showToast() {},
  }
  return { session, listeners, settle: () => pendingFrames.splice(0).forEach((resolve) => resolve()) }
}

function bufferOf(text) {
  const buffer = Buffer.from(String(text), "utf8")
  return buffer.buffer.slice(buffer.byteOffset, buffer.byteOffset + buffer.byteLength)
}

/** 载入图库页面定义，把 workspace 模块换成假的。 */
function loadGalleryPage() {
  const modulePath = path.resolve(__dirname, "../miniprogram/pages/gallery/index.js")
  const workspacePath = require.resolve("../miniprogram/frame/workspace")
  const original = require.cache[workspacePath]
  const fakeWorkspace = {
    current: () => global.__testSession,
    subscribe: (listener) => {
      global.__testListeners.add(listener)
      return () => global.__testListeners.delete(listener)
    },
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
      previewError: "", error: "", busy: false, selected: "", rule: null,
    },
    setData(patch) { Object.assign(this.data, patch) },
  }
  Object.assign(page, definition)
  return page
}

async function testRelaunchDoesNotDuplicateFrameRequests() {
  const env = installPageEnvironment()
  global.__testSession = env.session
  global.__testListeners = env.listeners
  calls.length = 0
  const definition = loadGalleryPage()

  // 冷启动时间线：旧页面还在等 /frames 时被 reLaunch 换掉，新页面又发一次。
  const oldPage = makePage(definition)
  global.__currentPageTag = "old"
  oldPage.onShow()
  await new Promise((resolve) => setTimeout(resolve, 20))
  oldPage.onHide()

  const newPage = makePage(definition)
  global.__currentPageTag = "new"
  newPage.onShow()
  await new Promise((resolve) => setTimeout(resolve, 20))

  // 放行旧页面还在等的那个请求。
  env.settle()
  await new Promise((resolve) => setTimeout(resolve, 20))

  const framesCalls = calls.filter((c) => c === "/frames").length
  const storageCalls = calls.filter((c) => c === "/frames/storage").length
  assert.equal(framesCalls, 1, `expected one /frames request, got ${framesCalls}`)
  assert.equal(storageCalls, 1, `expected one /frames/storage request, got ${storageCalls}`)
  console.log("gallery relaunch single refresh ok")
}

Promise.resolve()
  .then(testRelaunchDoesNotDuplicateFrameRequests)
  .then(() => console.log("gallery-refresh ok"))
