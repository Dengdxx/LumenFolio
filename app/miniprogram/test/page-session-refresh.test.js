const assert = require("node:assert/strict")
const path = require("node:path")

function installRuntime() {
  const storage = {}
  global.wx = {
    getStorageSync: (key) => storage[key] || "",
    setStorageSync: (key, value) => { storage[key] = value },
    removeStorageSync: (key) => { delete storage[key] },
    showToast() {},
    switchTab() {},
    pageScrollTo() {},
  }
}

function loadPage(relativePath, workspace, session) {
  const workspacePath = require.resolve("../miniprogram/frame/workspace")
  const modulePath = path.resolve(__dirname, relativePath)
  const originalWorkspace = require.cache[workspacePath]
  require.cache[workspacePath] = {
    id: workspacePath,
    filename: workspacePath,
    loaded: true,
    exports: {
      current: () => workspace.session,
      subscribe: () => () => {},
      notify() {},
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
  }
  const page = { ...definition, data: { ...definition.data } }
  page.setData = function setData(patch) { Object.assign(this.data, patch) }
  return page
}

function makeSession() {
  return {
    link: { kind: "bluetooth" },
    lastStatus: null,
    label() { return "测试相框" },
    async playlist() { return { enabled: true, minutes: 10 } },
    async wifiStatus() {
      return {
        configured: true, connected: true, ssid: "Home", ip: "192.168.1.8",
        usb_disk: false, usb_state: "disabled", standby_mode: 0,
      }
    },
    async storage() { return { sdMounted: true } },
  }
}

async function testFirmwarePageFollowsSessionChanges() {
  installRuntime()
  const session = makeSession()
  const status = {
    version: "0.4.0", project: "LumenFolio", hardware: "Board1", build: 4000,
    image_id: "current", device_name: "测试相框", mounted: true, usb_state: "disabled",
    display_state: "idle", weather_busy: false, pending_frame: "", charge: "charging",
    power_mode: "normal", rtc: 0, battery_percent: 80,
  }
  session.lastStatus = status
  const workspace = { session: null }
  const page = loadPage("../miniprogram/pages/firmware/index.js", workspace, session)

  page.onFrameStatus(null, null, false)
  assert.equal(page.data.connected, false)
  assert.equal(page.data.upgradeBlockReason, "未连接相框")

  workspace.session = session
  page.onFrameStatus(session, status, false)
  await new Promise((resolve) => setTimeout(resolve, 0))
  assert.equal(page.data.connected, true)
  assert.equal(page.data.connectionKind, "bluetooth")
  assert.equal(page.data.upgradeBlocked, false)
  assert.equal(page.data.wifi.ssid, "Home")

  workspace.session = null
  page.onFrameStatus(null, null, false)
  assert.equal(page.data.connected, false)
  assert.equal(page.data.upgradeBlocked, true)
  assert.equal(page.data.upgradeBlockReason, "未连接相框")
}

async function testComposePageFollowsSessionChanges() {
  installRuntime()
  const session = makeSession()
  const workspace = { session: null }
  const page = loadPage("../miniprogram/pages/compose/index.js", workspace, session)

  page.onFrameStatus(null, null, false)
  assert.equal(page.data.connected, false)
  assert.equal(page.data.sdMounted, false)

  workspace.session = session
  page.onFrameStatus(session, { mounted: true }, false)
  await new Promise((resolve) => setTimeout(resolve, 0))
  assert.equal(page.data.connected, true)
  assert.equal(page.data.label, "测试相框")
  assert.equal(page.data.sdMounted, true)

  workspace.session = null
  page.onFrameStatus(null, null, false)
  assert.equal(page.data.connected, false)
  assert.equal(page.data.label, "离线")
  assert.equal(page.data.sdMounted, false)
}

async function testGalleryPageFollowsSessionChanges() {
  installRuntime()
  const session = makeSession()
  session.identity = "aa:bb:cc:dd:ee:00"
  session.lastStatus = {
    mounted: true, gallery_version: 1, card_id: 1, usb_revision: 1,
  }
  session.lanSession = null
  session.prewarmWifi = async () => ({})
  session.pictures = async () => ({ pictures: [], next: "" })
  session.storage = async () => ({ sd: "0 / 32 GB", sdMounted: true })
  const workspace = { session: null }
  const page = loadPage("../miniprogram/pages/gallery/index.js", workspace, session)

  page.onShow()
  assert.equal(page.data.connected, false)

  workspace.session = session
  page.onFrameStatus(session, session.lastStatus, false)
  await new Promise((resolve) => setTimeout(resolve, 0))
  assert.equal(page.data.connected, true)

  workspace.session = null
  page.onFrameStatus(null, null, false)
  assert.equal(page.data.connected, false)
}

async function main() {
  await testFirmwarePageFollowsSessionChanges()
  await testComposePageFollowsSessionChanges()
  await testGalleryPageFollowsSessionChanges()
  console.log("page session refresh ok")
}

main().catch((error) => {
  console.error(error)
  process.exit(1)
})
