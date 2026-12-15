const assert = require("node:assert/strict")
const path = require("node:path")

/**
 * 相框 Wi-Fi 保存成功后的弹层收敛回归。
 *
 * 保存后必须确认目标 SSID 已连接且有 IP，再自动收起弹层；
 * 首页保留当前蓝牙会话并显示简短成功提示。
 * 失败和超时留在弹层内；打开加载、旧异步回调不能关闭新弹层。
 */
function installRuntime() {
  const storage = {}
  const toasts = []
  global.wx = {
    getSystemInfoSync: () => ({ platform: "devtools" }),
    getStorageSync: (key) => storage[key] || "",
    setStorageSync: (key, value) => { storage[key] = value },
    switchTab() {},
    showToast(options) { toasts.push(options) },
  }
  return { storage, toasts }
}

function makeSession(kind = "bluetooth") {
  return {
    link: { kind },
    identity: "38:44:be:cf:25:88",
    label() { return "LumenFolio" },
    configureWifiCalls: [],
    statusCalls: 0,
    async configureWifi(ssid) {
      this.configureWifiCalls.push(ssid)
    },
    async wifiStatus() {
      this.statusCalls += 1
      return this.wifi
    },
  }
}

function loadConnectPage(current) {
  const modulePath = path.resolve(__dirname, "../miniprogram/pages/connect/index.js")
  const workspacePath = require.resolve("../miniprogram/frame/workspace")
  const originalWorkspace = require.cache[workspacePath]
  const fakeWorkspace = {
    current: () => current.session,
    subscribe: () => () => {},
  }
  require.cache[workspacePath] = { id: workspacePath, filename: require.cache[workspacePath] ? require.cache[workspacePath].filename : workspacePath, loaded: true, exports: fakeWorkspace }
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
  }
  return definition
}

function makePage(definition, session) {
  const page = {
    data: {
      busy: false, error: "", message: "", step: "", devices: [], keyboardBottom: 0,
      connected: Boolean(session), currentKind: session && session.link.kind === "bluetooth" ? "bluetooth" : "",
      wifi: null, wifiSummary: "", wifiBrief: "", wifiLoading: false, wifiBusy: false,
      wifiSsid: "", wifiPassword: "", wifiError: "", wifiMessage: "", homeWifiMessage: "",
    },
    setData(patch) { Object.assign(this.data, patch) },
    showToast(options) { global.wx.showToast(options) },
    stopWatch() {},
    switchTab() {},
  }
  Object.assign(page, definition)
  return page
}

async function testConnectedWithIpCollapsesAndKeepsSession() {
  const { toasts } = installRuntime()
  const current = { session: makeSession() }
  const definition = loadConnectPage(current)
  const page = makePage(definition, current.session)
  current.session.wifi = { configured: false, connected: false, ssid: "" }
  await page.openDeviceWifi()
  page.setData({ wifiSsid: "智能车队", wifiPassword: "" })
  current.session.wifi = { configured: true, connected: true, ssid: "智能车队", ip: "192.168.1.101" }
  await page.saveDeviceWifi()

  assert.equal(page.data.step, "", "a confirmed connected status with IP must collapse the sheet")
  assert.equal(page.data.wifiBusy, false, "the save round must finish cleanly")
  assert.equal(page.data.wifiError, "", "success must not show an error")
  assert.equal(page.data.homeWifiMessage, "已连接 智能车队，传图时自动使用 Wi-Fi", "the home page must keep a short success message")
  assert.equal(current.session.configureWifiCalls[0], "智能车队", "the configured SSID must be sent")
  assert.equal(current.session.statusCalls, 2, "the save path must poll until the connected status with IP")
  assert.deepEqual(toasts, [], "the retained sheet message must not be duplicated as a toast")
  console.log("confirmed connection collapses and keeps the session ok")
}

async function testConnectedWithoutIpStaysOpen() {
  installRuntime()
  const current = { session: makeSession() }
  const definition = loadConnectPage(current)
  const page = makePage(definition, current.session)
  current.session.wifi = { configured: false, connected: false }
  await page.openDeviceWifi()
  page.setData({ wifiSsid: "智能车队" })
  current.session.wifi = { configured: true, connected: true, ssid: "智能车队", ip: null }
  await page.saveDeviceWifi()

  assert.equal(page.data.step, "deviceWifi", "a connected status without an IP is not final proof")
  assert.match(page.data.wifiError, /失败/, "the incomplete result must be visible")
  assert.equal(page.data.homeWifiMessage, "", "no success message may be shown yet")
  console.log("connected without IP stays open ok")
}

async function testTimeoutAndFailureStayOpen() {
  installRuntime()
  for (const wifi of [null, { configured: true, connected: false, ssid: "智能车队", reason: 202 }]) {
    const current = { session: makeSession() }
    const definition = loadConnectPage(current)
    const page = makePage(definition, current.session)
    current.session.wifi = { configured: false, connected: false }
    await page.openDeviceWifi()
    page.setData({ wifiSsid: "智能车队" })
    current.session.wifi = wifi
    await page.saveDeviceWifi()
    assert.equal(page.data.step, "deviceWifi", `${wifi ? "failure" : "timeout"} must keep the sheet open`)
    assert.match(page.data.wifiError, /失败|超时/, `${wifi ? "failure" : "timeout"} must show a recoverable error`)
    assert.equal(page.data.homeWifiMessage, "", "failure must not show a success message")
  }
  console.log("timeout and failure stay open ok")
}

async function testOpeningDoesNotCloseANewSheet() {
  installRuntime()
  const current = { session: makeSession() }
  const definition = loadConnectPage(current)
  const page = makePage(definition, current.session)
  current.session.wifi = { configured: false, connected: false }
  const first = page.openDeviceWifi()
  const second = page.openDeviceWifi()
  await first
  await second
  assert.equal(page.data.step, "deviceWifi", "concurrent load completion must not close the current sheet")
  assert.equal(page.data.homeWifiMessage, "", "opening the sheet must not leave a stale success message")
  console.log("opening does not close a new sheet ok")
}

async function testStaleResultCannotCollapseANewSheet() {
  installRuntime()
  const current = { session: makeSession() }
  const definition = loadConnectPage(current)
  const page = makePage(definition, current.session)
  current.session.wifi = { configured: false, connected: false }
  await page.openDeviceWifi()
  const first = page.saveDeviceWifi()
  await first
  page.setData({ step: "deviceWifi", wifiBusy: false, wifiSsid: "智能车队" })
  current.session.wifi = { configured: true, connected: true, ssid: "智能车队", ip: "192.168.1.101" }
  const second = page.saveDeviceWifi()
  page.setData({ step: "deviceWifi" })
  await second
  assert.equal(page.data.step, "", "the current confirmed round must collapse the current sheet")
  console.log("stale result cannot collapse a new sheet ok")
}

Promise.resolve()
  .then(testConnectedWithIpCollapsesAndKeepsSession)
  .then(testConnectedWithoutIpStaysOpen)
  .then(testTimeoutAndFailureStayOpen)
  .then(testOpeningDoesNotCloseANewSheet)
  .then(testStaleResultCannotCollapseANewSheet)
  .then(() => console.log("connect-wifi-collapse ok"))

