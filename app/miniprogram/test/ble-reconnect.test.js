const assert = require("node:assert/strict")
const { FrameLink } = require("../miniprogram/frame/link")

/** 微信在 responseType: "arraybuffer" 下返回二进制体，桥的 JSON 也走这条路径。 */
function toArrayBuffer(text) {
  const buffer = Buffer.from(String(text), "utf8")
  return buffer.buffer.slice(buffer.byteOffset, buffer.byteOffset + buffer.byteLength)
}

/**
 * Windows 蓝牙桥只保留一个会话，因此并发建连必须共用同一个 in-flight promise。
 * 这里用假桥统计 /connect 次数，验证并发请求不会互相顶掉会话。
 */
function installBridgeWx(options = {}) {
  const state = {
    connects: 0,
    writes: [],
    reads: [],
    connectDelayMs: options.connectDelayMs || 0,
    session: "session-1",
    onConnect: options.onConnect,
  }
  const storage = {}
  global.wx = {
    getSystemInfoSync: () => ({ platform: "devtools" }),
    // 空的仿真地址表示走 Windows 蓝牙桥，而不是本地仿真服务。
    getStorageSync: (key) => (key === "lumenfolio-sim-url" ? "" : storage[key] || ""),
    setStorageSync: (key, value) => { storage[key] = value },
    request(opts) {
      const url = String(opts.url || "")
      const action = url.slice(url.lastIndexOf("/") + 1)
      const settle = (status, data) => {
        opts.success({ statusCode: status, header: {}, data })
      }
      if (action === "connect") {
        state.connects += 1
        const finish = () => {
          if (state.onConnect) state.onConnect(state.connects)
          settle(200, toArrayBuffer(JSON.stringify({ session: state.session, mtu: 517 })))
        }
        if (state.connectDelayMs) setTimeout(finish, state.connectDelayMs)
        else finish()
        return
      }
      if (action === "write") {
        state.writes.push(opts.data)
        settle(200, toArrayBuffer(JSON.stringify({ mtu: 517 })))
        return
      }
      if (action === "read") {
        state.reads.push(opts.data)
        // 读取一直返回等待态，直到测试显式结束。
        settle(200, new Uint8Array([0]).buffer)
        return
      }
      settle(200, toArrayBuffer(JSON.stringify({})))
    },
  }
  return state
}

async function testConcurrentRequestsShareOneConnect() {
  const bridge = installBridgeWx({ connectDelayMs: 5 })
  const link = new FrameLink("bluetooth", { host: "127.0.0.1", deviceId: "38:44:be:cf:25:8a" })
  // 三个请求同时发起：ensureConnected 必须只建一次会话。
  const requests = [
    link.request("GET", "/ota/status", { timeout: 50 }),
    link.request("GET", "/frames", { timeout: 50 }),
    link.request("GET", "/frames/storage", { timeout: 50 }),
  ]
  await Promise.all(requests.map((task) => task.catch(() => {})))
  assert.equal(bridge.connects, 1, `expected a single /connect, got ${bridge.connects}`)
  console.log("concurrent connect dedup ok")
}

async function testFailedConnectDoesNotLeaveStalePending() {
  const bridge = installBridgeWx()
  const originalRequest = global.wx.request
  // 第一次建连失败，第二次必须能重新发起，而不是复用已失败的 promise。
  global.wx.request = (opts) => {
    const url = String(opts.url || "")
    if (url.endsWith("/connect")) {
      bridge.connects += 1
      opts.fail({ errMsg: "request:fail timeout" })
      return
    }
    return originalRequest(opts)
  }
  const link = new FrameLink("bluetooth", { host: "127.0.0.1", deviceId: "38:44:be:cf:25:8a" })
  await link.request("GET", "/ota/status", { timeout: 50 }).catch(() => {})
  await link.request("GET", "/ota/status", { timeout: 50 }).catch(() => {})
  assert.equal(bridge.connects, 2, `expected a retry after failure, got ${bridge.connects}`)
  global.wx.request = originalRequest
  console.log("failed connect retry ok")
}

async function testCancelStopsWaitingForBleRead() {
  const bridge = installBridgeWx()
  const link = new FrameLink("bluetooth", { host: "127.0.0.1", deviceId: "38:44:be:cf:25:8a" })
  const signal = { aborted: false, cancel: null }
  const pending = link.request("GET", "/frame/thumb", { timeout: 60000, signal })
  // 读取会一直返回等待态，所以取消钩子必须留在 signal 上。
  await new Promise((resolve) => setTimeout(resolve, 50))
  assert.equal(typeof signal.cancel, "function", "BLE request should expose a cancel hook")
  signal.aborted = true
  signal.cancel()
  await assert.rejects(pending, (error) => error.cancelled === true)
  console.log("ble cancel ok")
}

async function testTwoSessionsShareOneBridgeSlot() {
  const bridge = installBridgeWx()
  // 蓝牙桥只保留一个会话：第二个连接会顶掉第一个，旧会话随即失效。
  const first = new FrameLink("bluetooth", { host: "127.0.0.1", deviceId: "38:44:be:cf:25:8a" })
  const second = new FrameLink("bluetooth", { host: "127.0.0.1", deviceId: "38:44:be:cf:25:8a" })
  await first.request("GET", "/ota/status", { timeout: 50 }).catch(() => {})
  const afterFirst = bridge.connects
  await second.request("GET", "/ota/status", { timeout: 50 }).catch(() => {})
  assert.equal(bridge.connects, afterFirst + 1, "a second session must open its own bridge slot")
  console.log("two sessions each connect once ok")
}

async function testFailedConnectDoesNotLoop() {
  const bridge = installBridgeWx()
  const originalRequest = global.wx.request
  // 设备不可达时建连失败：必须只尝试一次，不能形成重连风暴。
  global.wx.request = (opts) => {
    const url = String(opts.url || "")
    if (url.endsWith("/connect")) {
      bridge.connects += 1
      opts.fail({ errMsg: "request:fail timeout" })
      return
    }
    return originalRequest(opts)
  }
  const link = new FrameLink("bluetooth", { host: "127.0.0.1", deviceId: "38:44:be:cf:25:8a" })
  await link.request("GET", "/ota/status", { timeout: 50 }).catch(() => {})
  assert.equal(bridge.connects, 1, `expected one connect attempt, got ${bridge.connects}`)
  global.wx.request = originalRequest
  console.log("failed connect single attempt ok")
}

Promise.resolve()
  .then(testConcurrentRequestsShareOneConnect)
  .then(testFailedConnectDoesNotLeaveStalePending)
  .then(testCancelStopsWaitingForBleRead)
  .then(testTwoSessionsShareOneBridgeSlot)
  .then(testFailedConnectDoesNotLoop)
  .then(() => console.log("ble-reconnect ok"))
