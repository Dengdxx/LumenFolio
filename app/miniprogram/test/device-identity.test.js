const test = require("node:test")
const assert = require("node:assert/strict")
const { watchFrames } = require("../miniprogram/frame/link")
const { FrameSession, rememberAddress, rememberedAddress, forgetAddress } = require("../miniprogram/frame/session")
const workspace = require("../miniprogram/frame/workspace")

function installWx({ devices = [], storage = {} } = {}) {
  global.wx = {
    getSystemInfoSync: () => ({ platform: "android" }),
    getStorageSync: (key) => (key in storage ? storage[key] : ""),
    setStorageSync: (key, value) => { storage[key] = value },
    removeStorageSync: (key) => { delete storage[key] },
    openBluetoothAdapter(opts) { setTimeout(opts.success, 0) },
    getConnectedBluetoothDevices(opts) { setTimeout(() => opts.success({ devices }), 0) },
    stopBluetoothDevicesDiscovery(opts) { if (opts.success) opts.success({}) },
    onBluetoothDeviceFound() {},
    offBluetoothDeviceFound() {},
  }
  return storage
}

function fakeLink(kind = "bluetooth", status = {}) {
  return {
    kind,
    host: kind === "wifi" ? "192.168.1.10" : "127.0.0.1",
    name: "相框",
    deviceId: "AA:BB:CC:DD:EE:02",
    connected: true,
    closed: false,
    requests: [],
    async request(method, path, options = {}) {
      this.requests.push({ method, path, options })
      if (path === "/ota/status") {
        return {
          status: 200,
          body: Buffer.from(JSON.stringify({
            id: "aa:bb:cc:dd:ee:00",
            version: "0.4.0",
            ...status,
          })),
        }
      }
      if (path === "/device/name") {
        const text = Buffer.from(options.body).toString("utf8")
        const body = (options.headers["Content-Type"] || "").includes("json")
          ? JSON.parse(text)
          : { name: decodeURIComponent(text.replace(/^name=/, "").replace(/\+/g, " ")) }
        return { status: 200, body: Buffer.from(JSON.stringify({ ok: true, device_name: body.name })) }
      }
      return { status: 404, body: Buffer.from("{}") }
    },
    async close() { this.closed = true },
  }
}

test("watchFrames 只按服务发现，不依赖 LumenFolio 名称前缀", async () => {
  installWx({ devices: [{ name: "书房相框", deviceId: "AA:BB:CC:DD:EE:02" }] })
  const found = []
  const watcher = watchFrames((list) => found.push(...list))
  await watcher.ready
  await watcher.stop()
  assert.equal(found.length, 1)
  assert.equal(found[0].name, "书房相框")
  assert.equal(found[0].deviceId, "AA:BB:CC:DD:EE:02")
})

test("watchFrames 对没有广播名称的设备给出占位名", async () => {
  installWx({ devices: [{ deviceId: "AA:BB:CC:DD:EE:02" }] })
  const found = []
  const watcher = watchFrames((list) => found.push(...list))
  await watcher.ready
  await watcher.stop()
  assert.equal(found.length, 1)
  assert.equal(found[0].name, "未命名相框")
})

test("同名多设备仍按 deviceId 区分", async () => {
  installWx({
    devices: [
      { name: "相框", deviceId: "AA:BB:CC:DD:EE:02" },
      { name: "相框", deviceId: "AA:BB:CC:DD:EE:12" },
    ],
  })
  const found = []
  const watcher = watchFrames((list) => found.push(...list))
  await watcher.ready
  await watcher.stop()
  assert.deepEqual(found.map((item) => item.deviceId).sort(), ["AA:BB:CC:DD:EE:02", "AA:BB:CC:DD:EE:12"])
})

test("Wi-Fi 地址按唯一设备 ID 分开记忆，并兼容旧版单地址", () => {
  const storage = installWx()
  storage["lumenfolio-frame"] = "192.168.1.30"
  assert.equal(rememberedAddress("aa:bb:cc:dd:ee:00"), "192.168.1.30")

  rememberAddress("aa:bb:cc:dd:ee:00", "192.168.1.10")
  rememberAddress("aa:bb:cc:dd:ee:10", "192.168.1.20")
  assert.equal(rememberedAddress("aa:bb:cc:dd:ee:00"), "192.168.1.10")
  assert.equal(rememberedAddress("aa:bb:cc:dd:ee:10"), "192.168.1.20")
  assert.equal(rememberedAddress("aa:bb:cc:dd:ee:20"), "", "未知设备不能借用其他设备的地址")
  assert.equal(rememberedAddress(), "192.168.1.20", "旧版无身份调用仍读取最后地址")
})

test("恢复出厂只清除目标设备的 Wi-Fi 地址记忆", () => {
  const storage = installWx()
  rememberAddress("aa:bb:cc:dd:ee:00", "192.168.1.10")
  rememberAddress("aa:bb:cc:dd:ee:10", "192.168.1.20")
  forgetAddress("aa:bb:cc:dd:ee:00")
  assert.equal(rememberedAddress("aa:bb:cc:dd:ee:00"), "")
  assert.equal(rememberedAddress("aa:bb:cc:dd:ee:10"), "192.168.1.20")
  assert.equal(storage["lumenfolio-frame"], "192.168.1.20")
})

test("状态接口的 device_name 优先作为会话名称，旧固件回退链路名称", async () => {
  installWx()
  const named = new FrameSession(fakeLink("bluetooth", { device_name: "书房相框" }))
  await named.status()
  assert.equal(named.label(), "书房相框")

  const legacy = new FrameSession(fakeLink("bluetooth"))
  await legacy.status()
  assert.equal(legacy.label(), "相框")
})

test("renameDevice 通过可信蓝牙接口改名并同步历史记录", async () => {
  const storage = installWx()
  const link = fakeLink("bluetooth", { device_name: "书房相框" })
  const session = new FrameSession(link)
  await session.status()
  storage.lastFrame = {
    identity: session.identity,
    deviceId: link.deviceId,
    name: "书房相框",
  }

  const result = await session.renameDevice("新名字")
  assert.equal(result, "新名字")
  assert.equal(session.label(), "新名字")
  assert.equal(storage.lastFrame.name, "新名字")
  const request = link.requests.find((item) => item.path === "/device/name")
  assert.equal(request.method, "POST")
  assert.equal(request.options.headers["X-Lumen-BLE"], "1")
  assert.equal(request.options.headers["Content-Type"], "application/x-www-form-urlencoded")
  assert.equal(Buffer.from(request.options.body).toString("utf8"), "name=%E6%96%B0%E5%90%8D%E5%AD%97")
})

test("renameDevice 兼容只接受 JSON 的固件实现", async () => {
  installWx()
  const link = fakeLink("bluetooth")
  const original = link.request.bind(link)
  link.request = async (method, path, options = {}) => {
    if (path === "/device/name" && (options.headers["Content-Type"] || "").includes("form")) {
      link.requests.push({ method, path, options })
      return { status: 400, body: Buffer.from("{}") }
    }
    return original(method, path, options)
  }
  const session = new FrameSession(link)
  await session.status()
  assert.equal(await session.renameDevice("新名字"), "新名字")
  const requests = link.requests.filter((item) => item.path === "/device/name")
  assert.equal(requests.length, 2)
  assert.deepEqual(JSON.parse(Buffer.from(requests[1].options.body).toString("utf8")), { name: "新名字" })
})

test("renameDevice 对旧固件和 Wi-Fi 会话给出明确错误", async () => {
  installWx()
  const wifi = new FrameSession(fakeLink("wifi"))
  wifi.link.request = async () => ({ status: 403, body: Buffer.from("{}") })
  await assert.rejects(() => wifi.renameDevice("新名字"), /只能通过蓝牙修改设备名称/)

  const legacy = new FrameSession(fakeLink("bluetooth"))
  legacy.link.request = async () => ({ status: 404, body: Buffer.from("{}") })
  await assert.rejects(() => legacy.renameDevice("新名字"), /请升级相框固件/)
})

test("workspace 历史记录保存状态接口返回的 device_name", () => {
  const storage = installWx()
  const session = {
    identity: "aa:bb:cc:dd:ee:00",
    link: { kind: "bluetooth", deviceId: "AA:BB:CC:DD:EE:02", name: "相框" },
    lastStatus: { device_name: "书房相框" },
    syncClock: async () => {},
    close() {},
  }
  workspace.open(session)
  assert.equal(storage.lastFrame.name, "书房相框")
  assert.equal(storage.lastFrame.identity, "aa:bb:cc:dd:ee:00")
  workspace.close()
})
