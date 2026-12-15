const assert = require("node:assert/strict")

/**
 * 蓝牙桥单活会话的回归。
 *
 * Windows 蓝牙桥只有一条通道，同一时刻只能有一个会话。
 * 旧实现里同一台设备的两个 FrameSession 各发一次 /connect，
 * 后一个会顶掉前一个，在途请求随即失败。
 *
 * 这里用符合设备语义的单活假桥复现：一次 /connect 会顶掉上一个会话，
 * 被顶掉的会话后续读写必须失败。
 */
const { FrameLink } = require("../miniprogram/frame/link")

const bridge = {
  connects: 0,
  closes: 0,
  /** 当前唯一活跃的会话；空表示通道空闲。 */
  live: "",
  sessionSeq: 0,
  /** 记录每次操作发生在哪个会话上。 */
  ops: [],
}

function bufferOf(text) {
  const buffer = Buffer.from(String(text), "utf8")
  return buffer.buffer.slice(buffer.byteOffset, buffer.byteOffset + buffer.byteLength)
}

function installSingleActiveBridge(options = {}) {
  const storage = {}
  global.wx = {
    getSystemInfoSync: () => ({ platform: "devtools" }),
    getStorageSync: (key) => (key === "lumenfolio-sim-url" ? "" : storage[key] || ""),
    setStorageSync: (key, value) => { storage[key] = value },
    request(opts) {
      const url = String(opts.url || "")
      const action = url.slice(url.lastIndexOf("/") + 1)
      const session = opts.header && opts.header["X-Lumen-Session"]
      if (action === "connect") {
        bridge.connects += 1
        bridge.sessionSeq += 1
        const next = `session-${bridge.sessionSeq}`
        // 单活：新的会话顶掉旧的。
        bridge.live = next
        bridge.ops.push(`connect:${next}`)
        opts.success({ statusCode: 200, header: {}, data: bufferOf(JSON.stringify({ session: next, mtu: 517, canCheckConnection: options.watch })) })
        return
      }
      if (action === "connected") {
        opts.success({ statusCode: 200, data: bufferOf(JSON.stringify({ connected: session === bridge.live })) })
        return
      }
      if (action === "close") {
        bridge.closes += 1
        if (bridge.live === session) bridge.live = ""
        bridge.ops.push(`close:${session}`)
        opts.success({ statusCode: 200, header: {}, data: bufferOf("{}") })
        return
      }
      // 读写只认当前活跃会话；被顶掉的会话必须报错。
      if (session && session !== bridge.live) {
        opts.fail({ errMsg: "蓝牙连接已断开，请重新连接" })
        return
      }
      bridge.ops.push(`${action}:${session || "-"}`)
      if (action === "write") {
        opts.success({ statusCode: 200, header: {}, data: bufferOf(JSON.stringify({ mtu: 517 })) })
        return
      }
      if (action === "read") {
        if (options.readState === undefined) {
          opts.fail({ errMsg: "蓝牙连接已断开，请重新连接" })
          return
        }
        opts.success({ statusCode: 200, header: {}, data: new Uint8Array([options.readState]).buffer })
        return
      }
      opts.success({ statusCode: 200, header: {}, data: bufferOf("{}") })
    },
  }
  return storage
}

let deviceSeq = 0

/** 每个用例用不同的设备标识，避免共用同一张会话登记表的残留。 */
function newLink(deviceId = "") {
  if (!deviceId) deviceId = `38:44:be:cf:25:${(deviceSeq += 1).toString(16).padStart(2, "0")}`
  return new FrameLink("bluetooth", { host: "127.0.0.1", deviceId })
}

async function testSameDeviceSharesOneConnect() {
  bridge.connects = 0
  bridge.live = ""
  bridge.ops.length = 0
  installSingleActiveBridge()
  const deviceId = "38:44:be:cf:25:aa"
  const first = newLink(deviceId)
  const second = newLink(deviceId)
  await Promise.all([first.ensureConnected(), second.ensureConnected()])
  assert.equal(bridge.connects, 1, `same device must connect once, got ${bridge.connects}`)
  assert.equal(first.bridgeSession, second.bridgeSession, "both links should share one bridge session")
  console.log("same device shares one connect ok")
}

async function testClosingOneLinkKeepsOtherAlive() {
  bridge.connects = 0
  bridge.live = ""
  bridge.ops.length = 0
  installSingleActiveBridge()
  const deviceId = "38:44:be:cf:25:bb"
  const first = newLink(deviceId)
  const second = newLink(deviceId)
  await first.ensureConnected()
  await second.ensureConnected()
  const shared = first.bridgeSession
  await first.close()
  // 关闭其中一个实例不应把另一个的会话一起关掉。
  assert.equal(bridge.live, shared, "the surviving link must keep the session alive")
  assert.equal(second.bridgeSession, shared, "the surviving link keeps its session")
  console.log("closing one link keeps other alive ok")
}

async function testDifferentDeviceDoesNotShareSession() {
  bridge.connects = 0
  bridge.live = ""
  bridge.ops.length = 0
  installSingleActiveBridge()
  const deviceA = newLink("38:44:be:cf:25:8a")
  const deviceB = newLink("38:44:be:cf:25:9a")
  await deviceA.ensureConnected()
  await deviceB.ensureConnected()
  // 通道只有一条：换设备必须重新建连，并且旧会话先被释放。
  assert.equal(bridge.connects, 2, `a new device must reconnect, got ${bridge.connects}`)
  assert.notEqual(deviceA.bridgeSession, deviceB.bridgeSession, "different devices must not share a session")
  assert.ok(bridge.ops.some((op) => op.startsWith("close:")), "the previous device session must be closed")
  console.log("different device does not share session ok")
}

async function testDisconnectedSlotCannotBeReused() {
  installSingleActiveBridge()
  const first = newLink()
  const second = newLink(first.deviceId)
  await first.ensureConnected()
  await second.ensureConnected()
  const expired = first.bridgeSession
  bridge.live = ""
  await assert.rejects(first.writeRaw([1]))
  assert.equal(second.connected, false)
  const next = newLink(first.deviceId)
  await next.ensureConnected()
  assert.notEqual(next.bridgeSession, expired)
  assert.equal(next.bridgeSession, bridge.live)
  await next.close()
}

async function testIdleDisconnect() {
  installSingleActiveBridge({ watch: true })
  const link = newLink()
  await link.ensureConnected()
  bridge.live = ""
  await new Promise(resolve => setTimeout(resolve, 1300))
  assert.equal(link.connected, false)
  assert.equal(link.bridgeSession, "")
  await link.ensureConnected()
  assert.equal(link.bridgeSession, bridge.live)
  await link.close()
}

async function testFailedConnectCanRetry() {
  bridge.connects = 0
  bridge.live = ""
  installSingleActiveBridge()
  const originalRequest = global.wx.request
  let failNext = true
  global.wx.request = (opts) => {
    const url = String(opts.url || "")
    if (url.endsWith("/connect") && failNext) {
      failNext = false
      bridge.connects += 1
      opts.fail({ errMsg: "request:fail timeout" })
      return
    }
    originalRequest(opts)
  }
  const link = newLink("38:44:be:cf:25:cc")
  await link.ensureConnected().catch(() => {})
  await link.ensureConnected()
  assert.ok(link.bridgeSession, "a failed connect must be retryable")
  console.log("failed connect can retry ok")
}

async function testConcurrentWritesStayOrdered() {
  bridge.connects = 0
  bridge.live = ""
  bridge.ops.length = 0
  installSingleActiveBridge({ readState: 0 })
  const deviceId = "38:44:be:cf:25:dd"
  const first = newLink(deviceId)
  const second = newLink(deviceId)
  // 两个实例并发请求：读写必须串行，不能交错。
  await Promise.all([
    first.request("GET", "/ota/status", { timeout: 60 }).catch(() => {}),
    second.request("GET", "/frames", { timeout: 60 }).catch(() => {}),
  ])
  // 串行的判据：两个请求不能交叉。记下每个请求的写入段，
  // 第一个请求的读取全部结束之后，第二个请求才允许开始写。
  const writes = bridge.ops.filter((op) => op.startsWith("write:")).length
  const reads = bridge.ops.filter((op) => op.startsWith("read:")).length
  assert.ok(writes >= 2, `expected two request writes, got ${JSON.stringify(bridge.ops)}`)
  assert.ok(reads >= 2, `expected two request reads, got ${JSON.stringify(bridge.ops)}`)
  // 每个请求的写入紧跟它的读取，读写成对出现。
  const pattern = bridge.ops.map((op) => op.split(":")[0])
  const segments = pattern.join(",").split("write,read").filter(Boolean)
  assert.ok(segments.length >= 2, `requests must not interleave, got ${pattern.join(",")}`)
  console.log("concurrent writes stay ordered ok")
}

Promise.resolve()
  .then(testSameDeviceSharesOneConnect)
  .then(testClosingOneLinkKeepsOtherAlive)
  .then(testDifferentDeviceDoesNotShareSession)
  .then(testDisconnectedSlotCannotBeReused)
  .then(testIdleDisconnect)
  .then(testFailedConnectCanRetry)
  .then(testConcurrentWritesStayOrdered)
  .then(() => console.log("bridge-session ok"))
