const assert = require("node:assert/strict")
const { formatBattery, formatEnvironment, formatStatus, normalizeFrameName } = require("../miniprogram/frame/protocol")
const { FrameSession } = require("../miniprogram/frame/session")
const workspace = require("../miniprogram/frame/workspace")

global.wx = {
  getStorageSync: () => "",
  setStorageSync: () => {},
}

assert.equal(formatBattery({ battery_percent: 93, charge: "charging" }), "电量 93% · 充电中")
assert.equal(formatEnvironment({ temperature_c: 28.3, humidity_pct: 19 }), "28.3°C · 湿度 19%")
assert.equal(
  formatStatus({ battery_percent: 93, charge: "charging", temperature_c: 28.3, humidity_pct: 19 }),
  "电量 93% · 充电中 · 28.3°C · 湿度 19%",
)

async function testSessionStatusSync() {
  const bleRequests = []
  let battery = 78
  const bleSession = new FrameSession({
    kind: "bluetooth",
    host: "127.0.0.1",
    name: "LumenFolio",
    deviceId: "aa:bb:cc:dd:ee:02",
    async request(method, path) {
      bleRequests.push(`${method} ${path}`)
      return {
        status: 200,
        body: Buffer.from(JSON.stringify({
          id: "aa:bb:cc:dd:ee:00",
          battery_percent: battery,
          charge: "charging",
          temperature_c: 25.4,
          humidity_pct: 48,
        })),
      }
    },
    async close() {},
  })

  let notifications = 0
  const unsubscribe = workspace.subscribe(() => {
    notifications += 1
  })
  workspace.open(bleSession)
  const beforeCalls = notifications

  const [first, second] = await Promise.all([bleSession.liveStatus(), bleSession.liveStatus()])
  assert.equal(bleRequests.length, 1)
  assert.equal(first.battery_percent, 78)
  assert.equal(second.battery_percent, 78)
  assert.equal(bleSession.lastStatus.battery_percent, 78)
  assert.equal(bleSession.statusError, false)
  assert.ok(notifications > beforeCalls)

  // 借用 Wi-Fi 期间，lanSession 拿到的状态也必须回写到主会话
  const lanSession = new FrameSession({
    kind: "wifi",
    host: "192.168.1.20",
    port: 8080,
    name: "192.168.1.20",
    async request() {
      return {
        status: 200,
        body: Buffer.from(JSON.stringify({
          id: "aa:bb:cc:dd:ee:00",
          battery_percent: 82,
          charge: "charging",
          temperature_c: 26.0,
          humidity_pct: 45,
        })),
      }
    },
    async close() {},
  })
  bleSession.lanSession = lanSession
  bleSession.borrowingWifi = 1
  const viaLan = await bleSession.liveStatus()
  assert.equal(viaLan.battery_percent, 82)
  assert.equal(bleSession.lastStatus.battery_percent, 82)

  // 单次轮询异常时标记 statusError，但不抹掉已同步的 lastStatus
  bleSession.borrowingWifi = 0
  bleSession.link.request = async () => {
    throw new Error("timeout")
  }
  await assert.rejects(() => bleSession.liveStatus(), /timeout/)
  assert.equal(bleSession.statusError, true)
  assert.equal(bleSession.lastStatus.battery_percent, 82)

  unsubscribe()
  workspace.close()
}

async function testFrameOperations() {
  assert.equal(normalizeFrameName("new"), "new.bin")
  assert.equal(normalizeFrameName("new.bin"), "new.bin")
  assert.equal(normalizeFrameName(" NEW.BIN "), "NEW.BIN")
  assert.equal(normalizeFrameName("旅行.2026"), "旅行.2026.bin")
  assert.equal(normalizeFrameName("../bad"), "")
  assert.equal(normalizeFrameName("bad/name"), "")
  assert.equal(normalizeFrameName(".hidden"), "")
  assert.equal(normalizeFrameName("CON"), "")
  assert.equal(normalizeFrameName("a".repeat(91)), `${"a".repeat(91)}.bin`)
  assert.equal(normalizeFrameName("a".repeat(92)), "")

  const renameRequests = []
  const session = new FrameSession({
    kind: "wifi",
    host: "192.168.1.20",
    port: 8080,
    name: "192.168.1.20",
    async request(method, path, options) {
      renameRequests.push({ method, path, options })
      const body = JSON.parse(Buffer.from(options.body).toString("utf8"))
      assert.equal(body.name, "new.bin")
      return {
        status: 200,
        body: Buffer.from(JSON.stringify({ ok: true, id: "new.bin", name: "new.bin", references: [] })),
      }
    },
    async close() {},
  })
  const renamed = await session.renameFrame("sd", "old.bin", "new")
  assert.equal(renamed.id, "new.bin")
  assert.equal(renameRequests.length, 1)
  assert.equal(renameRequests[0].method, "POST")
  assert.equal(renameRequests[0].path, "/frames/rename")
  assert.deepEqual(renameRequests[0].options.query, { source: "sd" })

  await assert.rejects(() => session.renameFrame("sd", "old.bin", "LF-memo-1.bin"), /保留名称/)

  session.link.request = async () => ({ status: 409, body: Buffer.from("conflict\n") })
  await assert.rejects(() => session.renameFrame("sd", "old.bin", "new.bin"), /conflict/)

  await assert.rejects(() => session.renameFrame("sd", "old.bin", "../bad.bin"), /根目录/)
  await assert.rejects(() => session.renameFrame("wifi", "old.bin", "new.bin"), /当前画面不支持/)

  await assert.rejects(() => session.renameFrame("sd", "weather.bin", "new.bin"), /天气和小组件不能重命名/)
  const resetSession = new FrameSession({
    kind: "bluetooth",
    host: "127.0.0.1",
    name: "LumenFolio",
    deviceId: "aa:bb:cc:dd:ee:02",
    async request(method, path, options) {
      assert.equal(method, "POST")
      assert.equal(path, "/factory-reset")
      assert.equal(options.headers["X-Lumen-BLE"], "1")
      assert.deepEqual(JSON.parse(Buffer.from(options.body).toString()), { confirm: true })
      return {
        status: 200,
        body: Buffer.from(JSON.stringify({ ok: true, state: "rebooting", reboot_in_ms: 1500 })),
      }
    },
    async close() {},
  })
  const reset = await resetSession.factoryReset()
  assert.equal(reset.state, "rebooting")
  await assert.rejects(() => resetSession.renameFrame("wifi", "old.bin", "new.bin"), /当前画面不支持/)
}

Promise.all([testSessionStatusSync(), testFrameOperations()]).then(() => {
  console.log("status ok")
})
