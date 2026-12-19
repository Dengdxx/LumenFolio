const test = require("node:test")
const assert = require("node:assert/strict")
const workspace = require("../miniprogram/frame/workspace")
const { FrameSession } = require("../miniprogram/frame/session")

function page(name) {
  let instance
  global.Page = (definition) => {
    instance = { ...definition, data: { ...definition.data } }
    instance.setData = (patch) => Object.assign(instance.data, patch)
  }
  const modulePath = require.resolve("../miniprogram/pages/" + name + "/index.js")
  delete require.cache[modulePath]
  require(modulePath)
  delete global.Page
  return instance
}

const store = new Map()
global.wx = {
  getStorageSync: (key) => store.get(key),
  setStorageSync: (key, value) => store.set(key, value),
  removeStorageSync: (key) => store.delete(key),
  switchTab() {},
}

test("地址失败后可重试，离开页面后旧请求不能接管新会话", async (t) => {
  const connect = page("connect")
  connect.onShow()
  connect.editAddress({ detail: { value: "127.0.0.1:1" } })
  const create = t.mock.method(FrameSession, "wifi", () => ({
    async status() { throw new Error("request:fail") },
    async close() {},
  }))
  await connect.connectWifi()
  assert.equal(connect.data.busy, false)
  assert.ok(connect.data.error)
  let complete
  create.mock.mockImplementation(() => ({
    status: () => new Promise(resolve => { complete = resolve }),
    async close() {},
  }))
  const pending = connect.connectWifi()
  connect.onHide()
  complete()
  await pending
  assert.equal(workspace.current(), null)
  assert.equal(connect.data.busy, false)
  connect.onUnload()
})

test("未配网时允许先设置网络，断开后清理后台组件和首页的旧网络", async (t) => {
  const connect = page("connect")
  const widgets = page("widgets")
  const session = {
    link: { kind: "bluetooth", deviceId: "test" },
    identity: "device",
    label: () => "Test",
    async status() {},
    async wifiStatus() { return { configured: false, connected: false } },
    async syncClock() {},
    async pictures() { return { pictures: [], next: "" } },
    prewarmWifi() {},
    close() {},
  }
  t.mock.method(FrameSession, "bluetooth", () => session)
  let prompt
  wx.showModal = (options) => { prompt = options }
  connect.onShow()
  await connect.connectBluetooth({ name: "Test" })
  assert.equal(prompt.confirmText, "设置网络")
  prompt.success({ confirm: true })
  assert.equal(connect.data.step, "deviceWifi")
  widgets.onShow()
  widgets.setData({ items: [{ id: "old" }], editing: "old", body: "private", kind: "memo" })
  widgets.onHide()
  connect.setData({ homeWifiMessage: "old", wifiPassword: "test" })
  workspace.close()
  assert.deepEqual(widgets.data.items, [])
  assert.equal(widgets.data.body, "")
  assert.equal(widgets.data.editing, "")
  assert.equal(connect.data.homeWifiMessage, "")
  assert.equal(connect.data.wifiPassword, "")
  connect.onUnload()
  widgets.onUnload()
})

test("重命名区分保留名称和可用中文名", () => {
  const gallery = page("gallery")
  for (const [value, valid] of [["  ", false], ["weather.bin", false], ["晚霞", true]]) {
    gallery.editRename({ detail: { value } })
    assert.equal(gallery.data.canRename, valid)
  }
})
