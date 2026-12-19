const assert = require("node:assert/strict")
const path = require("node:path")
const { FrameSession } = require("../miniprogram/frame/session")

/**
 * 重连后旧回调不污染新界面的回归。
 *
 * 蓝牙断线重连会换上一份新会话。旧会话还在途的清单请求这时才回来，
 * 它不能写进新会话的缓存，也不能覆盖界面上已经显示的新清单。
 */
function bufferOf(text) {
  const buffer = Buffer.from(String(text), "utf8")
  return buffer.buffer.slice(buffer.byteOffset, buffer.byteOffset + buffer.byteLength)
}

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

function makeLink() {
  return {
    kind: "bluetooth",
    host: "127.0.0.1",
    deviceId: "38:44:be:cf:25:8a",
    connected: true,
    closed: false,
    async request(method, requestPath) {
      if (requestPath.startsWith("/frames/storage")) {
        return { status: 200, headers: {}, body: bufferOf(JSON.stringify({ sd: { used_bytes: 1, total_bytes: 2 } })) }
      }
      return { status: 200, headers: {}, body: bufferOf(JSON.stringify({ available: true, frames: [] })) }
    },
    async close() {},
  }
}

/**
 * 载入图库页面定义，替换 workspace 模块。
 *
 * current() 返回的对象可以随时换掉，用来模拟重连后工作区换上新会话；
 * subscribe 会把监听器记下来，工作区换会话时照常通知。
 */
function loadGalleryPage(current) {
  const modulePath = path.resolve(__dirname, "../miniprogram/pages/gallery/index.js")
  const workspacePath = require.resolve("../miniprogram/frame/workspace")
  const original = require.cache[workspacePath]
  const listeners = new Set()
  const fakeWorkspace = {
    current: () => current.session,
    subscribe: (listener) => {
      listeners.add(listener)
      return () => listeners.delete(listener)
    },
  }
  current.notify = () => {
    for (const listener of listeners) listener(current.session)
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
    setData(patch) {
      Object.assign(this.data, patch)
      // 记录界面上出现过的每一张图片，用来断言旧结果没有流进来。
      for (const picture of this.data.pictures || []) {
        if (picture && picture.id) page.seen.push(picture.id)
      }
    },
  }
  page.seen = []
  Object.assign(page, definition)
  return page
}

/** 造一个会话：清单读取可以挂住，等测试显式放行。 */
function makeSession(pictureId) {
  const real = new FrameSession(makeLink())
  let release = null
  real.readPictures = () => new Promise((resolve) => {
    release = () => resolve({ pictures: [{ id: pictureId }], next: "" })
  })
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
  session.__real = real
  session.__release = () => release && release()
  return session
}

async function testOldSessionResultDoesNotOverwriteNewSession() {
  installRuntime()
  const oldSession = makeSession("old.bin")
  const newSession = makeSession("new.bin")

  // 同一个页面实例，工作区里的会话可以换掉。
  const current = { session: oldSession }
  const definition = loadGalleryPage(current)
  const page = makePage(definition)
  // 页面显示时向旧会话发起清单读取，请求挂住不回。
  page.onShow()
  await new Promise((resolve) => setTimeout(resolve, 20))

  // 蓝牙断线重连：工作区换上新会话，页面重新拉清单。
  current.session = newSession
  current.notify()
  await new Promise((resolve) => setTimeout(resolve, 20))
  // 新会话的清单先回来。
  newSession.__release()
  await new Promise((resolve) => setTimeout(resolve, 20))

  // 旧会话的请求这时才回来，不能覆盖已经显示的新清单。
  oldSession.__release()
  await new Promise((resolve) => setTimeout(resolve, 20))
  assert.ok(!page.seen.includes("old.bin"), `a stale result must never reach the page, seen ${JSON.stringify(page.seen)}`)
  // 旧结果也不能写进新会话的缓存。
  const cached = newSession.__real.cachedRead("pictures:sd:")
  assert.ok(!cached || !cached.pictures.some((item) => item.id === "old.bin"), "a stale result must not land in the new session's cache")
  console.log("old session result does not overwrite the new session ok")
}

async function testNewSessionDoesNotShareOldSessionCache() {
  const oldSession = makeSession("old.bin")
  const newSession = makeSession("new.bin")
  // 旧会话的清单请求挂住不回，缓存里还没有结果。
  const pending = oldSession.pictures("sd")
  await new Promise((resolve) => setTimeout(resolve, 10))
  // 新会话拿到的是自己的清单，不是旧会话缓存里的那份。
  const freshPending = newSession.pictures("sd")
  newSession.__release()
  const fresh = await freshPending
  assert.equal(fresh.pictures[0].id, "new.bin", `the new session must not read the old cache, got ${fresh.pictures[0].id}`)
  oldSession.__release()
  await pending
  console.log("new session does not share the old session cache ok")
}

Promise.resolve()
  .then(testOldSessionResultDoesNotOverwriteNewSession)
  .then(testNewSessionDoesNotShareOldSessionCache)
  .then(() => console.log("reconnect-stale-callback ok"))
