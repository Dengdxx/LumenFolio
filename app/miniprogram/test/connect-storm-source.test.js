const assert = require("node:assert/strict")
const fs = require("node:fs")
const path = require("node:path")

/**
 * 重连风暴的调用源归属。
 *
 * 真机桥日志里蓝牙关闭期间 /connect 失败 7968 次（22:47:02–10:29:26，跨 42144 秒）。
 * 单个 10 秒定时器在该时长只能产生约 4214 次，所以必须有多条并发重试链。
 *
 * 这里用假桥跑真实的连接页代码，统计每条链各自贡献多少次建连尝试，
 * 以确认调用源，而不是用 /scan 次数反推。
 */
const bridgeCalls = []

function installFakeRuntime(options = {}) {
  const storage = {}
  const failConnect = options.failConnect !== false
  global.wx = {
    getSystemInfoSync: () => ({ platform: "devtools" }),
    getStorageSync: (key) => storage[key] || "",
    setStorageSync: (key, value) => { storage[key] = value },
    request(opts) {
      const url = String(opts.url || "")
      const action = url.slice(url.lastIndexOf("/") + 1)
      bridgeCalls.push(action)
      if (action === "scan") {
        opts.success({
          statusCode: 200,
          header: {},
          data: JSON.stringify([{ deviceId: "38:44:be:cf:25:8a", name: "LumenFolio" }]),
        })
        return
      }
      if (action === "connect") {
        if (failConnect) {
          opts.fail({ errMsg: "request:fail timeout" })
          return
        }
        opts.success({
          statusCode: 200,
          header: {},
          data: JSON.stringify({ session: "s1", mtu: 517 }),
        })
        return
      }
      opts.success({ statusCode: 200, header: {}, data: JSON.stringify({ id: "38:44:be:cf:25:88" }) })
    },
    switchTab() {},
    showToast() {},
  }
  storage["lastFrame"] = { deviceId: "38:44:be:cf:25:8a", identity: "38:44:be:cf:25:88" }
  return storage
}

/** 载入连接页定义，把 workspace / link / session 换成可计数的假实现。 */
function loadConnectPage() {
  const modulePath = path.resolve(__dirname, "../miniprogram/pages/connect/index.js")
  const workspacePath = require.resolve("../miniprogram/frame/workspace")
  const linkPath = require.resolve("../miniprogram/frame/link")
  const sessionPath = require.resolve("../miniprogram/frame/session")
  const originals = {
    workspace: require.cache[workspacePath],
    link: require.cache[linkPath],
    session: require.cache[sessionPath],
  }

  const counters = { statusCalls: 0, connectCalls: 0 }
  class FakeSession {
    constructor() { this.link = { kind: "bluetooth" } }
    async status() {
      counters.statusCalls += 1
      // 设备不可达：状态探测同样要走一次蓝牙建连。
      counters.connectCalls += 1
      throw new Error("request:fail timeout")
    }
    async close() {}
    label() { return "LumenFolio" }
  }
  const fakeWorkspace = { current: () => null, open() {}, close() {}, subscribe: () => () => {} }
  const fakeLink = {
    watchFrames(onFound) {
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
      FrameSession: { bluetooth: () => new FakeSession(), wifi: () => new FakeSession() },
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
      const path = { workspace: workspacePath, link: linkPath, session: sessionPath }[key]
      if (value) require.cache[path] = value
      else delete require.cache[path]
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

async function testScanCallbackIsTheConnectSource() {
  installFakeRuntime()
  const { definition, counters } = loadConnectPage()
  const page = makePage(definition)

  // 一次 refresh()：扫描回调立刻触发一次建连尝试。
  const pending = page.refresh()
  await new Promise((resolve) => setTimeout(resolve, 10))
  page.stopWatch()
  await pending
  assert.equal(counters.connectCalls, 1, `one scan callback should cause one connect, got ${counters.connectCalls}`)
  console.log("scan callback connect source ok")
}

async function testRepeatedScanCallbacksAreCapped() {
  installFakeRuntime()
  const { definition, counters } = loadConnectPage()
  const page = makePage(definition)

  // 相框广播周期约 1–5 秒，设备不可达时每次回调都会再试一次。
  for (let i = 0; i < 12; i += 1) {
    const pending = page.refresh()
    await new Promise((resolve) => setTimeout(resolve, 5))
    page.stopWatch()
    await pending
  }
  assert.ok(counters.connectCalls <= 3, `connect attempts must be capped, got ${counters.connectCalls}`)
  assert.ok(counters.connectCalls >= 1, "the first attempt must still happen")
  console.log("repeated scan callbacks capped ok")
}

Promise.resolve()
  .then(testScanCallbackIsTheConnectSource)
  .then(testRepeatedScanCallbacksAreCapped)
  .then(() => console.log("connect-storm-source ok"))

