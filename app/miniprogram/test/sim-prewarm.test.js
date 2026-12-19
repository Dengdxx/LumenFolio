const assert = require("node:assert/strict")
const http = require("node:http")
const { createSimulator } = require("../scripts/frame-sim")
const { watchFrames } = require("../miniprogram/frame/link")
const { FrameSession } = require("../miniprogram/frame/session")
const { bmpFromThumb } = require("../miniprogram/frame/thumb")
const workspace = require("../miniprogram/frame/workspace")

function installDevtoolsWx(baseUrl) {
  const storage = {}
  global.wx = {
    getSystemInfoSync: () => ({ platform: "devtools" }),
    getStorageSync: (key) => storage[key] || "",
    setStorageSync: (key, val) => { storage[key] = val },
    request(opts) {
      const target = new URL(opts.url)
      const body = opts.data
        ? (opts.data instanceof ArrayBuffer ? Buffer.from(opts.data) : Buffer.from(String(opts.data)))
        : null
      const headers = { ...(opts.header || {}) }
      if (body && !headers["Content-Length"]) headers["Content-Length"] = String(body.length)
      const req = http.request(target, { method: opts.method || "GET", headers }, (res) => {
        const chunks = []
        res.on("data", (c) => chunks.push(c))
        res.on("end", () => {
          const buf = Buffer.concat(chunks)
          const ab = buf.buffer.slice(buf.byteOffset, buf.byteOffset + buf.byteLength)
          opts.success({ statusCode: res.statusCode, header: res.headers, data: ab })
        })
      })
      req.on("error", (err) => opts.fail({ errMsg: err.message }))
      if (opts.timeout) req.setTimeout(opts.timeout, () => req.destroy(new Error("timeout")))
      if (body) req.write(body)
      req.end()
    },
  }
  storage["lumenfolio-sim-url"] = baseUrl
}

async function testAlreadyOpenedIgnored() {
  let stopped = false
  global.wx = {
    getSystemInfoSync: () => ({ platform: "ios" }),
    openBluetoothAdapter({ fail }) {
      fail({ errMsg: "openBluetoothAdapter:fail already opened" })
    },
    getConnectedBluetoothDevices({ success }) {
      success({ devices: [{ name: "LumenFolio", deviceId: "38:44:be:cf:25:8a" }] })
    },
    stopBluetoothDevicesDiscovery({ success }) {
      stopped = true
      if (success) success({})
    },
  }
  const found = []
  const watcher = watchFrames((list) => found.push(...list))
  await watcher.ready
  await watcher.stop()
  assert.equal(found.length, 1)
  assert.equal(found[0].deviceId, "38:44:be:cf:25:8a")
  assert.equal(stopped, true)
  console.log("already-opened ok")
}

async function testSimulatorEndToEnd() {
  const sim = createSimulator({ port: 0, wakeMs: 250, mv: 3990, charge: "idle" })
  await new Promise((resolve) => sim.server.listen(0, "127.0.0.1", resolve))
  const { port } = sim.server.address()
  const baseUrl = `http://127.0.0.1:${port}`

  try {
    installDevtoolsWx(baseUrl)
    const found = []
    const watcher = watchFrames((list) => found.push(...list))
    await watcher.ready
    await watcher.stop()
    assert.equal(found.length, 1)
    assert.equal(found[0].deviceId, "38:44:be:cf:25:8a")

    const session = FrameSession.bluetooth(found[0])
    const states = []
    const unsub = workspace.subscribe(() => {
      const cur = workspace.current()
      if (cur) states.push({ warm: cur.wifiWarmState, mv: cur.lastStatus && cur.lastStatus.battery_mv })
    })
    workspace.open(session)

    const initial = await session.liveStatus()
    assert.equal(initial.battery_mv, 3990)
    assert.equal(session.lastStatus.battery_percent, 84)

    const frames = await session.pictures("sd")
    assert.equal(frames.pictures.length, 3)

    const t0 = Date.now()
    const lan = await session.prewarmWifi()
    const elapsed = Date.now() - t0
    assert.ok(lan, "prewarmWifi should return ready lanSession")
    assert.equal(session.wifiWarmState, "ready")
    assert.ok(elapsed < 3000, `prewarm took too long: ${elapsed} ms`)
    assert.ok(states.some((s) => s.warm === "warming") && states.some((s) => s.warm === "ready"))

    const thumb = await session.thumbnail("sd", "Film 1.bin", 4, "rle")
    const bmp = bmpFromThumb(thumb.data, thumb.width, thumb.height)
    assert.ok(bmp.byteLength > 54)

    sim.state.mv = 3450
    const updated = await session.liveStatus()
    assert.equal(updated.battery_mv, 3450)
    assert.equal(session.lastStatus.battery_percent, 7)

    unsub()
    await session.close()
    console.log(`sim-prewarm ok (${elapsed} ms)`)
  } finally {
    sim.server.close()
  }
}

Promise.resolve()
  .then(testAlreadyOpenedIgnored)
  .then(testSimulatorEndToEnd)
