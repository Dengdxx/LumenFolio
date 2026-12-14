const assert = require("node:assert/strict")
const { formatBattery, formatEnvironment, formatStatus } = require("../miniprogram/frame/protocol")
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

async function testFormatStorage() {
  const session = new FrameSession({
    kind: "wifi",
    host: "192.168.1.20",
    port: 8080,
    name: "192.168.1.20",
    async request(method, path) {
      assert.equal(method, "POST")
      assert.equal(path, "/frames/format")
      return {
        status: 200,
        body: Buffer.from(JSON.stringify({ sd: { used_bytes: 16384, total_bytes: 16000000000 } })),
      }
    },
    async close() {},
  })
  const formatted = await session.formatStorage()
  assert.equal(formatted.sdMounted, true)
  assert.equal(formatted.sd, "16 KB/16000 MB（0.0%）")

  session.link.request = async () => ({ status: 409, body: Buffer.from("SD 卡有画面正在等待送屏\n") })
  await assert.rejects(() => session.formatStorage(), /正在等待送屏/)

  session.link.request = async () => ({ status: 404, body: Buffer.from("") })
  await assert.rejects(() => session.formatStorage(), /升级相框固件/)
}

Promise.all([testSessionStatusSync(), testFormatStorage()]).then(() => {
  console.log("status ok")
})
