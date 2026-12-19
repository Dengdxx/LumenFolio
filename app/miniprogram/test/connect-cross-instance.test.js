const assert = require("node:assert/strict")
const path = require("node:path")

/**
 * 跨实例建连、旧回调隔离与失败恢复的离线验证。
 *
 * 覆盖四点：
 * 1) 同一台设备的两个独立 FrameSession 并发建连，共用一次 /connect；
 * 2) 旧会话关闭不影响新会话（旧会话释放的是自己的桥会话）；
 * 3) status() 与扫描是两条独立触发路径；
 * 4) 达到失败上限后用户显式重试能立即成功，页面隐藏后旧回调不污染计数与提示。
 */
const bridge = {
  connects: 0,
  scans: 0,
  sessions: new Set(),
  liveSession: "",
  deviceReachable: false,
}

/** 微信在 responseType: "arraybuffer" 下返回二进制体。 */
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
    request(opts) {
      const url = String(opts.url || "")
      const action = url.slice(url.lastIndexOf("/") + 1)
      if (action === "scan") {
        bridge.scans += 1
        opts.success({
          statusCode: 200,
          header: {},
          data: bufferOf(JSON.stringify([{ deviceId: "38:44:be:cf:25:8a", name: "LumenFolio" }])),
        })
        return
      }
      if (action === "connect") {
        bridge.connects += 1
        if (!bridge.deviceReachable) {
          opts.fail({ errMsg: "request:fail timeout" })
          return
        }
        const session = `session-${bridge.connects}`
        bridge.sessions.add(session)
        // 桥只保留一个会话：新会话顶掉旧的。
        bridge.liveSession = session
        opts.success({
          statusCode: 200,
          header: {},
          data: bufferOf(JSON.stringify({ session, mtu: 517 })),
        })
        return
      }
      if (action === "close") {
        const session = opts.header && opts.header["X-Lumen-Session"]
        bridge.sessions.delete(session)
        if (bridge.liveSession === session) bridge.liveSession = ""
        opts.success({ statusCode: 200, header: {}, data: bufferOf("{}") })
        return
      }
      assert.equal(opts.header["X-Lumen-Session"], bridge.liveSession)
      const body = JSON.stringify({ id: "38:44:be:cf:25:88" })
      const packet = action === "read"
        ? `\x01HTTP/1.1 200 OK\r\nContent-Length: ${body.length}\r\n\r\n${body}`
        : "{}"
      opts.success({ statusCode: 200, header: {}, data: bufferOf(packet) })
    },
    switchTab() {},
    showToast() {},
  }
  storage["lastFrame"] = { deviceId: "38:44:be:cf:25:8a", identity: "38:44:be:cf:25:88" }
  return storage
}

function loadConnectPage() {
  const modulePath = path.resolve(__dirname, "../miniprogram/pages/connect/index.js")
  const workspacePath = require.resolve("../miniprogram/frame/workspace")
  const linkPath = require.resolve("../miniprogram/frame/link")
  const sessionPath = require.resolve("../miniprogram/frame/session")
  const originals = { workspace: require.cache[workspacePath], link: require.cache[linkPath], session: require.cache[sessionPath] }

  const counters = { statusCalls: 0 }
  const opened = []
  class FakeSession {
    constructor(device) {
      this.device = device
      this.link = { kind: "bluetooth", deviceId: device.deviceId }
      this.identity = "38:44:be:cf:25:88"
      this.closed = false
    }
    async status() {
      counters.statusCalls += 1
      if (!bridge.deviceReachable) throw new Error("request:fail timeout")
      return { identity: this.identity }
    }
    async close() { this.closed = true }
    label() { return "LumenFolio" }
    async prewarmWifi() { return null }
    setWifiWarmState() {}
  }
  const fakeWorkspace = {
    current: () => null,
    open(session) { opened.push(session) },
    close() {},
    subscribe: () => () => {},
  }
  const fakeLink = {
    watchFrames(onFound) {
      bridge.scans += 1
      onFound([{ name: "LumenFolio", deviceId: "38:44:be:cf:25:8a" }])
      return { ready: Promise.resolve(), stop() {} }
    },
  }
  require.cache[workspacePath] = { id: workspacePath, filename: workspacePath, loaded: true, exports: fakeWorkspace }
  require.cache[linkPath] = { id: linkPath, filename: linkPath, loaded: true, exports: fakeLink }
  require.cache[sessionPath] = {
    id: sessionPath,
    filename: sessionPath,
    loaded: true,
    exports: {
      FrameSession: { bluetooth: (device) => new FakeSession(device), wifi: (device) => new FakeSession(device) },
      rememberAddress() {},
      rememberedAddress: () => "",
    },
  }
  let definition = null
  const originalPage = global.Page
  global.Page = (def) => { definition = def }
  try {
    delete require.cache[modulePath]
    require(modulePath)
  } finally {
    global.Page = originalPage
    for (const [key, value] of Object.entries(originals)) {
      const p = { workspace: workspacePath, link: linkPath, session: sessionPath }[key]
      if (value) require.cache[p] = value
      else delete require.cache[p]
    }
  }
  return { definition, counters, opened }
}

function makePage(definition) {
  const page = {
    data: { busy: false, error: "", message: "", step: "", devices: [], keyboardBottom: 0 },
    setData(patch) { Object.assign(this.data, patch) },
    switchTab() {},
    showToast() {},
  }
  Object.assign(page, definition)
  return page
}

async function testTwoInstancesEachConnectOnce() {
  bridge.connects = 0
  bridge.deviceReachable = true
  const { FrameLink } = require("../miniprogram/frame/link")
  const deviceId = "38:44:be:cf:25:8a"
  const first = new FrameLink("bluetooth", { host: "127.0.0.1", deviceId })
  const second = new FrameLink("bluetooth", { host: "127.0.0.1", deviceId })
  const replies = await Promise.all([
    first.request("GET", "/ota/status", { timeout: 500 }),
    second.request("GET", "/ota/status", { timeout: 500 }),
  ])
  assert.deepEqual(replies.map(reply => reply.status), [200, 200])
  // 同一台设备的两个独立实例必须只建一次连，共用桥上的同一个会话。
  assert.equal(bridge.connects, 1, `same device must connect once, got ${bridge.connects}`)
  assert.equal(first.bridgeSession, second.bridgeSession, "both instances share one bridge session")
  console.log("two instances share one connect ok")
}

async function testClosingOldSessionKeepsNewOne() {
  bridge.connects = 0
  bridge.deviceReachable = true
  bridge.sessions.clear()
  bridge.liveSession = ""
  const { FrameLink } = require("../miniprogram/frame/link")
  const deviceId = "38:44:be:cf:25:9b"
  const oldLink = new FrameLink("bluetooth", { host: "127.0.0.1", deviceId })
  await oldLink.ensureConnected()
  const oldSession = oldLink.bridgeSession
  assert.ok(oldSession, "the first instance should hold a bridge session")

  const newLink = new FrameLink("bluetooth", { host: "127.0.0.1", deviceId })
  await newLink.ensureConnected()
  const newSession = newLink.bridgeSession
  assert.ok(newSession && newSession === oldSession, "the new instance reuses the same bridge session")

  // 关闭旧会话只释放旧会话，新会话必须仍然可用。
  await oldLink.close()
  assert.ok(bridge.sessions.has(newSession), "closing the old session must not drop the new one")
  console.log("closing old session keeps new one ok")
}

async function testStatusAndScanAreIndependent() {
  bridge.connects = 0
  bridge.scans = 0
  bridge.deviceReachable = false
  const { definition, counters } = loadConnectPage()
  const page = makePage(definition)
  const pending = page.refresh()
  await new Promise((resolve) => setTimeout(resolve, 20))
  page.stopWatch()
  await pending
  // 扫描与状态探测是两条独立触发：扫描一次，status 一次。
  assert.ok(bridge.scans >= 1, "the scan path should have run")
  assert.ok(counters.statusCalls >= 1, "the status path should have run")
  console.log("status and scan are independent ok")
}

async function testExplicitRetryWorksAfterLimit() {
  bridge.connects = 0
  bridge.deviceReachable = false
  const { definition } = loadConnectPage()
  const page = makePage(definition)

  // 连续失败直到达到上限。
  for (let i = 0; i < 6; i += 1) {
    const pending = page.refresh()
    await new Promise((resolve) => setTimeout(resolve, 5))
    page.stopWatch()
    await pending
  }
  assert.equal(page.shouldRetryConnect(), false, "the retry limit should be reached")

  // 设备恢复后，用户显式重试要能立即成功。
  bridge.deviceReachable = true
  page.openConnect()
  assert.equal(page.shouldRetryConnect(), true, "an explicit retry must clear the limit")
  const pending = page.refresh()
  await new Promise((resolve) => setTimeout(resolve, 20))
  page.stopWatch()
  await pending
  assert.equal(page.data.error, "", "a successful retry must not show an error")
  console.log("explicit retry after limit ok")
}

async function testStaleCallbackDoesNotPollute() {
  bridge.connects = 0
  bridge.deviceReachable = false
  const { definition } = loadConnectPage()
  const page = makePage(definition)

  const firstPick = page.pick
  const pending = page.connectBluetooth({ name: "LumenFolio", deviceId: "38:44:be:cf:25:8a" }, firstPick)
  // 页面在这轮结束前被隐藏并换了新的 pick。
  page.hidden = true
  page.pick = firstPick + 1
  await pending
  assert.equal(page.connectFailures || 0, 0, "a stale failure must not count toward the limit")
  assert.equal(page.data.error, "", "a stale failure must not show an error")
  console.log("stale callback isolated ok")
}

Promise.resolve()
  .then(() => installRuntime())
  .then(testTwoInstancesEachConnectOnce)
  .then(testClosingOldSessionKeepsNewOne)
  .then(testStatusAndScanAreIndependent)
  .then(testExplicitRetryWorksAfterLimit)
  .then(testStaleCallbackDoesNotPollute)
  .then(() => console.log("connect-cross-instance ok"))
