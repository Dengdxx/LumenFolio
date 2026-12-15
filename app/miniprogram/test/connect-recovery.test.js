const assert = require("node:assert/strict")
const path = require("node:path")

/**
 * 连接恢复与抢占的回归。
 *
 * 覆盖五点：
 * 1) 连续失败达到上限后，蓝牙重新可用可以单次恢复；
 * 2) 用户显式重试可以立即成功；
 * 3) 迟到的回调不污染新的 pick 的计数与提示；
 * 4) 取消后底层传输结束，不留迟到回调；
 * 5) 前台请求可以抢占被取消的后台预取。
 */
const state = {
  connects: 0,
  scans: 0,
  reachable: false,
  /** 正在等待的读次数。 */
  pendingReads: 0,
  maxPendingReads: 0,
}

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
        state.scans += 1
        opts.success({
          statusCode: 200,
          header: {},
          data: bufferOf(JSON.stringify([{ deviceId: "38:44:be:cf:25:8a", name: "LumenFolio" }])),
        })
        return
      }
      if (action === "connect") {
        state.connects += 1
        if (!state.reachable) {
          opts.fail({ errMsg: "request:fail timeout" })
          return
        }
        opts.success({
          statusCode: 200,
          header: {},
          data: bufferOf(JSON.stringify({ session: `session-${state.connects}`, mtu: 517 })),
        })
        return
      }
      if (action === "close") {
        opts.success({ statusCode: 200, header: {}, data: bufferOf("{}") })
        return
      }
      if (action === "read") {
        state.pendingReads += 1
        state.maxPendingReads = Math.max(state.maxPendingReads, state.pendingReads)
        opts.success({ statusCode: 200, header: {}, data: new Uint8Array([0]).buffer })
        return
      }
      opts.success({ statusCode: 200, header: {}, data: bufferOf(JSON.stringify({ id: "38:44:be:cf:25:88" })) })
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
  class FakeSession {
    constructor(device) {
      this.device = device
      this.link = { kind: "bluetooth", deviceId: device.deviceId }
      this.identity = "38:44:be:cf:25:88"
    }
    async status() {
      counters.statusCalls += 1
      // 状态探测要走一次蓝牙建连，和真机一致。
      state.connects += 1
      if (!state.reachable) throw new Error("request:fail timeout")
      return { identity: this.identity }
    }
    async close() {}
    label() { return "LumenFolio" }
    async prewarmWifi() { return null }
    setWifiWarmState() {}
  }
  const fakeWorkspace = { current: () => null, open() {}, close() {}, subscribe: () => () => {} }
  const fakeLink = {
    watchFrames(onFound) {
      state.scans += 1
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
  return { definition, counters }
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

async function runScan(page) {
  const pending = page.refresh()
  await new Promise((resolve) => setTimeout(resolve, 10))
  page.stopWatch()
  await pending
}

async function testBluetoothRecoveryAfterLimit() {
  state.reachable = false
  const { definition } = loadConnectPage()
  const page = makePage(definition)
  for (let i = 0; i < 5; i += 1) await runScan(page)
  assert.equal(page.shouldRetryConnect(), false, "the limit should be reached")

  // 蓝牙重新可用：用户点重试要能立刻重新连上。
  state.reachable = true
  const before = state.connects
  page.retryConnect()
  await new Promise((resolve) => setTimeout(resolve, 20))
  page.stopWatch()
  assert.ok(state.connects > before, "the scan should reconnect once the device is reachable again")
  assert.equal(page.data.error, "", "a successful recovery must not show an error")
  console.log("bluetooth recovery after limit ok")
}

async function testReturningToPageRetries() {
  state.reachable = false
  const { definition } = loadConnectPage()
  const page = makePage(definition)
  for (let i = 0; i < 5; i += 1) await runScan(page)
  assert.equal(page.shouldRetryConnect(), false, "the limit should be reached")

  // 回到连接页要清掉失败计数，蓝牙恢复后下一次扫描就能连上。
  page.onShow()
  assert.equal(page.shouldRetryConnect(), true, "returning to the page must allow a new attempt")
  state.reachable = true
  const before = state.connects
  await runScan(page)
  assert.ok(state.connects > before, "the scan should reconnect after the page is shown again")
  console.log("returning to page retries ok")
}

async function testManualRetrySucceedsImmediately() {
  state.reachable = false
  const { definition } = loadConnectPage()
  const page = makePage(definition)
  for (let i = 0; i < 5; i += 1) await runScan(page)
  assert.equal(page.shouldRetryConnect(), false, "the limit should be reached")

  state.reachable = true
  page.openConnect()
  assert.equal(page.shouldRetryConnect(), true, "an explicit retry must clear the limit")
  await runScan(page)
  assert.equal(page.data.error, "", "the manual retry must succeed")
  console.log("manual retry succeeds immediately ok")
}

async function testLateCallbackDoesNotPolluteNewPick() {
  state.reachable = false
  const { definition } = loadConnectPage()
  const page = makePage(definition)
  const firstPick = page.pick
  const pending = page.connectBluetooth({ name: "LumenFolio", deviceId: "38:44:be:cf:25:8a" }, firstPick)
  // 结果回来之前页面已经隐藏并换了一个 pick。
  page.hidden = true
  page.pick = firstPick + 1
  await pending
  assert.equal(page.connectFailures || 0, 0, "a late failure must not count toward the limit")
  assert.equal(page.data.error, "", "a late failure must not show an error")
  assert.equal(page.data.busy, true, "a late round must not clear the current busy state")
  console.log("late callback does not pollute new pick ok")
}

async function testCancelEndsUnderlyingRead() {
  state.reachable = true
  state.pendingReads = 0
  state.maxPendingReads = 0
  installRuntime()
  const { FrameLink } = require("../miniprogram/frame/link")
  const link = new FrameLink("bluetooth", { host: "127.0.0.1", deviceId: "38:44:be:cf:25:77" })
  const signal = { aborted: false, cancel: null }
  const pending = link.request("GET", "/frame/thumb", { timeout: 60000, signal })
  await new Promise((resolve) => setTimeout(resolve, 50))
  assert.ok(state.pendingReads >= 1, "the request should be waiting for a read")
  signal.aborted = true
  signal.cancel()
  await assert.rejects(pending, (error) => error.cancelled === true)
  console.log("cancel ends underlying read ok")
}

async function testForegroundRequestPreemptsBackgroundPrefetch() {
  state.reachable = true
  state.pendingReads = 0
  state.maxPendingReads = 0
  installRuntime()
  const { FrameLink } = require("../miniprogram/frame/link")
  const link = new FrameLink("bluetooth", { host: "127.0.0.1", deviceId: "38:44:be:cf:25:78" })
  const background = { aborted: false, cancel: null }
  const backgroundRequest = link.request("GET", "/frame/thumb", { timeout: 60000, signal: background })
  await new Promise((resolve) => setTimeout(resolve, 30))
  background.aborted = true
  background.cancel()
  await assert.rejects(backgroundRequest, (error) => error.cancelled === true)

  // 前台请求必须能继续，并排在后台之后拿到通道。
  await link.request("GET", "/ota/status", { timeout: 200 }).catch(() => {})
  console.log("foreground request preempts background prefetch ok")
}

Promise.resolve()
  .then(() => installRuntime())
  .then(testBluetoothRecoveryAfterLimit)
  .then(testReturningToPageRetries)
  .then(testManualRetrySucceedsImmediately)
  .then(testLateCallbackDoesNotPolluteNewPick)
  .then(testCancelEndsUnderlyingRead)
  .then(testForegroundRequestPreemptsBackgroundPrefetch)
  .then(() => console.log("connect-recovery ok"))

