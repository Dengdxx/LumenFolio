const assert = require("node:assert/strict")
const path = require("node:path")

function installRuntime() {
  const storage = {}
  const writes = []
  global.wx = {
    getStorageSync: (key) => storage[key] || "",
    setStorageSync: (key, value) => {
      storage[key] = value
      writes.push({ key, value })
    },
    removeStorageSync: (key) => { delete storage[key] },
    showToast() {},
    switchTab() {},
  }
  return { storage, writes }
}

function loadFirmwarePage(current, pollState) {
  const workspacePath = require.resolve("../miniprogram/frame/workspace")
  const wifiPath = require.resolve("../miniprogram/frame/wifi")
  const modulePath = path.resolve(__dirname, "../miniprogram/pages/firmware/index.js")
  const originalWorkspace = require.cache[workspacePath]
  const originalWifi = require.cache[wifiPath]
  const realWifi = require(wifiPath)

  require.cache[workspacePath] = {
    id: workspacePath,
    filename: workspacePath,
    loaded: true,
    exports: { current: () => current.session, subscribe: () => () => {} },
  }
  require.cache[wifiPath] = {
    id: wifiPath,
    filename: wifiPath,
    loaded: true,
    exports: {
      ...realWifi,
      async pollWifi(session, onStatus) {
        const status = pollState.status
        if (status) {
          session.wifi = status
          if (onStatus) onStatus(status)
        }
        return status
      },
    },
  }

  let definition = null
  const originalPage = global.Page
  global.Page = (page) => { definition = page }
  try {
    delete require.cache[modulePath]
    require(modulePath)
  } finally {
    global.Page = originalPage
    if (originalWorkspace) require.cache[workspacePath] = originalWorkspace
    else delete require.cache[workspacePath]
    if (originalWifi) require.cache[wifiPath] = originalWifi
    else delete require.cache[wifiPath]
  }

  const page = { ...definition, data: { ...definition.data } }
  page.setData = function setData(patch) { Object.assign(this.data, patch) }
  return page
}

function makeSession(wifi) {
  return {
    link: { kind: "bluetooth" },
    wifi,
    configureWifiCalls: [],
    wirelessCalls: [],
    statusCalls: 0,
    label() { return "LumenFolio" },
    async wifiStatus() {
      this.statusCalls += 1
      return this.wifi
    },
    async configureWifi(ssid, password) {
      this.configureWifiCalls.push({ ssid, password })
    },
    async wireless(form) {
      this.wirelessCalls.push(form)
      return this.wifi
    },
  }
}

async function testTapOpensEditorWithoutRequests() {
  const runtime = installRuntime()
  const session = makeSession({ configured: true, connected: true, ssid: "Home", ip: "192.168.1.8" })
  const current = { session }
  const page = loadFirmwarePage(current, { status: null })
  await page.loadWifi()
  const statusCalls = session.statusCalls

  assert.equal(page.data.wifiEditorOpen, false, "the edit fields must start closed")
  page.openWifiEditor()
  assert.equal(page.data.wifiEditorOpen, true, "tapping the current network opens the editor")
  assert.equal(page.data.wifiSsid, "Home")
  assert.equal(page.data.wifiPassword, "", "stored passwords are never prefilled")
  assert.equal(session.configureWifiCalls.length, 0, "opening must not write Wi-Fi")
  assert.equal(session.statusCalls, statusCalls, "opening must not issue another status request")

  page.setData({ wifiPassword: "temporary-secret" })
  page.closeWifiEditor()
  assert.equal(page.data.wifiEditorOpen, false)
  assert.equal(page.data.wifiPassword, "", "cancel clears the transient password")
  assert.equal(page.data.wifiSsid, "Home", "cancel restores the current network name")
  assert.equal(session.configureWifiCalls.length, 0, "cancel must not send a request")
  assert.equal(session.statusCalls, statusCalls, "cancel must not poll the device")
  assert.equal(session.wifi.ssid, "Home", "cancel leaves the device network unchanged")
  assert.equal(runtime.writes.length, 0, "Wi-Fi credentials must never be written to phone storage")
  assert.deepEqual(Object.keys(runtime.storage), [])
}

async function testConfirmedConnectionClosesEditor() {
  const runtime = installRuntime()
  const session = makeSession({ configured: true, connected: true, ssid: "Home", ip: "192.168.1.8" })
  const current = { session }
  const pollState = { status: null }
  const page = loadFirmwarePage(current, pollState)
  await page.loadWifi()
  page.openWifiEditor()
  page.setData({ wifiSsid: "NewNet", wifiPassword: "password8" })
  pollState.status = { configured: true, connected: true, ssid: "NewNet", ip: "192.168.4.9" }

  await page.saveWifi()
  assert.deepEqual(session.configureWifiCalls, [{ ssid: "NewNet", password: "password8" }])
  assert.equal(page.data.wifiEditorOpen, false, "connected status with IP closes the editor")
  assert.equal(page.data.wifiBusy, false)
  assert.equal(page.data.wifiPassword, "", "password is cleared after success")
  assert.equal(page.data.wifiError, "")
  assert.match(page.data.wifiMessage, /已连接 NewNet/)
  assert.equal(page.data.wifi.ssid, "NewNet")
  assert.equal(runtime.writes.length, 0, "saving Wi-Fi must not persist credentials in Mini Program storage")
}

async function testIncompleteOrFailedConnectionStaysOpen() {
  for (const status of [
    { configured: true, connected: true, ssid: "NewNet", ip: null },
    { configured: true, connected: false, ssid: "NewNet", reason: 202 },
    null,
  ]) {
    installRuntime()
    const session = makeSession({ configured: true, connected: true, ssid: "Home", ip: "192.168.1.8" })
    const page = loadFirmwarePage({ session }, { status })
    await page.loadWifi()
    page.openWifiEditor()
    page.setData({ wifiSsid: "NewNet", wifiPassword: "password8" })

    await page.saveWifi()
    assert.equal(page.data.wifiEditorOpen, true, "incomplete or failed connection keeps the editor open")
    assert.equal(page.data.wifiBusy, false)
    assert.match(page.data.wifiError, /失败|超时/)
    assert.equal(page.data.wifiMessage, "")
  }
}

function testHideClosesEditor() {
  installRuntime()
  const session = makeSession({ configured: true, connected: true, ssid: "Home", ip: "192.168.1.8" })
  const page = loadFirmwarePage({ session }, { status: null })
  page.setData({ wifiEditorOpen: true, wifiPassword: "temporary-secret", keyboardBottom: 300 })
  page.onHide()
  assert.equal(page.data.wifiEditorOpen, false)
  assert.equal(page.data.wifiPassword, "")
  assert.equal(page.data.keyboardBottom, 0)
  assert.equal(session.configureWifiCalls.length, 0)
}

async function testUsbDiskModeUsesBleAndShowsEjectGuidance() {
  installRuntime()
  const session = makeSession({
    configured: true, connected: true, ssid: "Home", ip: "192.168.1.8",
    usb_disk: false, usb_state: "disabled",
  })
  const page = loadFirmwarePage({ session }, { status: null })
  await page.loadWifi()
  assert.equal(page.data.usbDiskMode, 0)

  session.wifi = { ...session.wifi, usb_disk: true, usb_state: "waiting_host" }
  await page.selectUsbDiskMode({ currentTarget: { dataset: { mode: 1 } } })
  assert.deepEqual(session.wirelessCalls, ["usb_disk=1"])
  assert.equal(page.data.usbDiskMode, 1)
  assert.match(page.data.usbDiskMessage, /USB 握手/)

  session.wifi = { ...session.wifi, usb_disk: false, usb_state: "ejecting" }
  await page.selectUsbDiskMode({ currentTarget: { dataset: { mode: 0 } } })
  assert.deepEqual(session.wirelessCalls, ["usb_disk=1", "usb_disk=0"])
  assert.equal(page.data.usbDiskMode, 0)
  assert.match(page.data.usbDiskMessage, /安全弹出/)
}

Promise.resolve()
  .then(testTapOpensEditorWithoutRequests)
  .then(testConfirmedConnectionClosesEditor)
  .then(testIncompleteOrFailedConnectionStaysOpen)
  .then(testHideClosesEditor)
  .then(testUsbDiskModeUsesBleAndShowsEjectGuidance)
  .then(() => console.log("firmware-wifi-editor ok"))
