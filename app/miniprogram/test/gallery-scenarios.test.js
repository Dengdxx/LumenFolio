const assert = require("node:assert/strict")
const path = require("node:path")
const { FrameSession } = require("../miniprogram/frame/session")

/**
 * 图库请求的独立场景对照。
 *
 * 之前的真机对照把多个场景串在同一段运行里：基线 S1 结束时 busy=true 紧接 S2，
 * 两次窗口不可直接比较；reLaunch 也只是重建页面，不等于进程冷启。
 *
 * 这里每个场景都在独立页面实例与固定初始状态下单独跑，并在静默后单独计数，
 * 便于与真机重新采集时用同一口径。
 */
const calls = []
const events = []

function installRuntime() {
  const storage = {}
  global.wx = {
    getSystemInfoSync: () => ({ platform: "devtools" }),
    getStorageSync: (key) => storage[key] || "",
    setStorageSync: (key, value) => { storage[key] = value },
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

/** 假链路：统计请求。 */
function makeLink(tag = "?") {
  const pending = []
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
        if (pending.length) await new Promise((resolve) => pending.push(resolve))
        return {
          status: 200,
          headers: {},
          body: bufferOf(JSON.stringify({ available: true, frames: [{ id: "a.bin", name: "a.bin" }] })),
        }
      }
      throw new Error(`unexpected request ${full}`)
    },
    async close() {},
  }
  link.__tag = tag
  return link
}

function loadGalleryPage(session) {
  const modulePath = path.resolve(__dirname, "../miniprogram/pages/gallery/index.js")
  const workspacePath = require.resolve("../miniprogram/frame/workspace")
  const original = require.cache[workspacePath]
  const fakeWorkspace = {
    current: () => session,
    subscribe: (listener) => {
      events.push("subscribe")
      session.__listeners.add(listener)
      return () => session.__listeners.delete(listener)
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

/** 建一个固定初始状态的会话。 */
function makeSession() {
  const link = makeLink("ble")
  const listeners = new Set()
  const real = new FrameSession(link)
  const session = {
    link,
    lanSession: null,
    lastLanOkAt: 0,
    identity: "38:44:be:cf:25:88",
    wifiWarmState: "idle",
    setWifiWarmState() {},
    prewarmWifi() { return null },
    async transport() { return null },
    __listeners: listeners,
  }
  // 页面调用的是会话对象上的方法；这里直接转发到真实会话，
  // 让 shareRead 与局域网会话共享的请求表都能生效。
  session.pictures = (source, after) => real.pictures(source, after)
  session.storage = () => real.storage()
  session.__real = real
  return session
}

/** 挂上局域网会话，走真实的 acceptLan 路径。 */
function attachLan(session) {
  const lan = new FrameSession(makeLink("lan"))
  session.__real.identity = session.identity
  session.__real.acceptLan(lan, { identity: session.identity })
  // 页面切到局域网通道时用的是 lanSession 上的方法。
  session.lanSession = lan
  session.pictures = (source, after) => lan.pictures(source, after)
  session.storage = () => lan.storage()
  return lan
}

/** 场景一：全新页面实例首次显示。 */
async function scenarioFreshInstance() {
  calls.length = 0
  events.length = 0
  const session = makeSession()
  const definition = loadGalleryPage(session)
  const page = makePage(definition)
  page.onShow()
  await new Promise((resolve) => setTimeout(resolve, 30))
  return {
    name: "fresh-instance",
    frames: calls.filter((c) => c === "/frames").length,
    storage: calls.filter((c) => c === "/frames/storage").length,
  }
}

/** 场景二：同一会话下，页面被换掉再重建（旧实例仍在途）。 */
async function scenarioRecreatedWhilePending() {
  calls.length = 0
  events.length = 0
  const session = makeSession()
  attachLan(session)
  const definition = loadGalleryPage(session)
  const first = makePage(definition)
  first.onShow()
  await new Promise((resolve) => setTimeout(resolve, 10))
  events.push("first-hide")
  first.onHide()
  const second = makePage(definition)
  second.onShow()
  await new Promise((resolve) => setTimeout(resolve, 30))
  return {
    name: "recreated-while-pending",
    frames: calls.filter((c) => c === "/frames").length,
    storage: calls.filter((c) => c === "/frames/storage").length,
  }
}

/** 场景三：同一页面实例隐藏后重新显示。 */
async function scenarioHideThenShowSameInstance() {
  calls.length = 0
  events.length = 0
  const session = makeSession()
  const definition = loadGalleryPage(session)
  const page = makePage(definition)
  page.onShow()
  await new Promise((resolve) => setTimeout(resolve, 30))
  const afterFirst = calls.filter((c) => c === "/frames").length
  page.onHide()
  page.onShow()
  await new Promise((resolve) => setTimeout(resolve, 30))
  return {
    name: "hide-show-same-instance",
    firstShowFrames: afterFirst,
    frames: calls.filter((c) => c === "/frames").length,
    storage: calls.filter((c) => c === "/frames/storage").length,
  }
}

Promise.resolve()
  .then(scenarioFreshInstance)
  .then((r) => {
    console.log("scenario", JSON.stringify(r))
    assert.equal(r.frames, 1, `fresh instance should load the list once, got ${r.frames}`)
    assert.equal(r.storage, 1, `fresh instance should read capacity once, got ${r.storage}`)
    return scenarioRecreatedWhilePending()
  })
  .then((r) => {
    console.log("scenario", JSON.stringify(r))
    assert.equal(r.frames, 1, `recreated page must not duplicate the list request, got ${r.frames}`)
    assert.equal(r.storage, 1, `recreated page must not duplicate the capacity request, got ${r.storage}`)
    return scenarioHideThenShowSameInstance()
  })
  .then((r) => {
    console.log("scenario", JSON.stringify(r))
    assert.equal(r.firstShowFrames, 1, "first show loads once")
    assert.equal(r.frames, 1, `re-show must not reload the list, got ${r.frames}`)
    console.log("gallery scenarios ok")
  })

