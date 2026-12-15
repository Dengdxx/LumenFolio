const assert = require("node:assert/strict")
const fs = require("node:fs")
const path = require("node:path")

/**
 * 连接页的重连风暴回归。
 *
 * 真机日志里蓝牙关闭期间 /connect 连续失败 7968 次（跨 22:47–10:29）。
 * 原因是每次扫描回调都会再试一次建连，失败后没有退避，也没有上限。
 *
 * 这里直接驱动连接页的定义，检查连续失败后不再自动建连。
 */
function loadConnectPage() {
  const modulePath = path.resolve(__dirname, "../miniprogram/pages/connect/index.js")
  const workspacePath = require.resolve("../miniprogram/frame/workspace")
  const linkPath = require.resolve("../miniprogram/frame/link")
  const originalWorkspace = require.cache[workspacePath]
  const originalLink = require.cache[linkPath]

  const connectCalls = []
  const fakeWorkspace = {
    current: () => null,
    open() {},
    close() {},
    subscribe: () => () => {},
  }
  const fakeLink = {
    watchFrames(onFound) {
      // 立刻回报一次扫描结果，模拟相框广播被收到。
      onFound([{ name: "LumenFolio", deviceId: "38:44:be:cf:25:8a" }])
      return { ready: Promise.resolve(), stop() {} }
    },
  }
  require.cache[workspacePath] = { id: workspacePath, filename: workspacePath, loaded: true, exports: fakeWorkspace }
  require.cache[linkPath] = { id: linkPath, filename: linkPath, loaded: true, exports: fakeLink }
  let definition = null
  const originalPage = global.Page
  global.Page = (def) => { definition = def }
  try {
    delete require.cache[modulePath]
    require(modulePath)
  } finally {
    global.Page = originalPage
    if (originalWorkspace) require.cache[workspacePath] = originalWorkspace
    else delete require.cache[workspacePath]
    if (originalLink) require.cache[linkPath] = originalLink
    else delete require.cache[linkPath]
  }
  return { definition, connectCalls }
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

async function testConnectStopsAfterRepeatedFailures() {
  const storage = {}
  global.wx = {
    getSystemInfoSync: () => ({ platform: "devtools" }),
    getStorageSync: (key) => storage[key] || "",
    setStorageSync: (key, value) => { storage[key] = value },
    switchTab() {},
    showToast() {},
  }
  storage["lastFrame"] = { deviceId: "38:44:be:cf:25:8a", identity: "38:44:be:cf:25:88" }

  const { definition } = loadConnectPage()
  const page = makePage(definition)

  // 模拟设备不可达：每次建连都失败。
  let attempts = 0
  page.connectBluetooth = async () => {
    attempts += 1
    page.connectFailures = (page.connectFailures || 0) + 1
  }

  // 连续多次扫描回调（相框广播周期约 1–5 秒）。
  for (let i = 0; i < 10; i += 1) {
    const watch = require("../miniprogram/frame/link")
    void watch
    page.refresh()
    await new Promise((resolve) => setTimeout(resolve, 5))
  }

  assert.ok(attempts > 0, "the first scan should still try to connect")
  assert.ok(attempts <= 3, `connect attempts must be capped, got ${attempts}`)
  console.log("connect backoff cap ok")
}

Promise.resolve()
  .then(testConnectStopsAfterRepeatedFailures)
  .then(() => console.log("connect-backoff ok"))

