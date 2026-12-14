const assert = require("node:assert/strict")
const zlib = require("node:zlib")
const { deflateZlib, inflateZlib } = require("../miniprogram/frame/zlib")
const { bmpFromThumb, loadThumbIndex, saveThumbIndex } = require("../miniprogram/frame/thumb")
const { FrameSession } = require("../miniprogram/frame/session")
const { encode, encodeThumbLth2, appendThumbTrailer, stripThumbTrailer, PANEL_WIDTH, PANEL_HEIGHT } = require("../miniprogram/frame/dither")

function makePattern(size) {
  const out = Buffer.allocUnsafe(size)
  let x = 0x12345678
  for (let i = 0; i < size; i += 1) {
    if (i % 17 < 9) {
      out[i] = (i >> 5) % 126
    } else {
      x = (x * 1664525 + 1013904223) >>> 0
      out[i] = (x >>> 24) % 126
    }
  }
  return out
}

function decodeBmpRgbPixels(bmpBuf) {
  const buf = Buffer.from(bmpBuf)
  assert.equal(buf.toString("ascii", 0, 2), "BM")
  const offset = buf.readUInt32LE(10)
  const w = buf.readInt32LE(18)
  const h = buf.readInt32LE(22)
  const bpp = buf.readUInt16LE(28)
  const out = Buffer.allocUnsafe(w * h * 3)
  if (bpp === 24) {
    const stride = Math.ceil((w * 3) / 4) * 4
    for (let y = 0; y < h; y += 1) {
      const row = offset + (h - 1 - y) * stride
      buf.copy(out, y * w * 3, row, row + w * 3)
    }
    return out
  }
  assert.equal(bpp, 8)
  const stride = Math.ceil(w / 4) * 4
  for (let y = 0; y < h; y += 1) {
    const row = offset + (h - 1 - y) * stride
    for (let x = 0; x < w; x += 1) {
      const idx = buf[row + x]
      const pal = 54 + idx * 4
      const dst = (y * w + x) * 3
      out[dst] = buf[pal]
      out[dst + 1] = buf[pal + 1]
      out[dst + 2] = buf[pal + 2]
    }
  }
  return out
}

function testZlibInflateVariants() {
  const sample = makePattern(80000)
  const stored = zlib.deflateSync(sample, { level: 0 })
  assert.deepEqual(Buffer.from(inflateZlib(stored)), sample)

  const fixed = zlib.deflateSync(sample, { strategy: zlib.constants.Z_FIXED })
  assert.deepEqual(Buffer.from(inflateZlib(fixed)), sample)

  const dynamic = zlib.deflateSync(sample)
  assert.deepEqual(Buffer.from(inflateZlib(dynamic, sample.length)), sample)

  const selfDeflated = deflateZlib(sample)
  assert.deepEqual(Buffer.from(inflateZlib(selfDeflated)), sample)

  assert.equal(inflateZlib(zlib.deflateSync(Buffer.alloc(0))).length, 0)
  const broken = Buffer.from(dynamic)
  broken[broken.length - 1] ^= 0xff
  assert.throws(() => inflateZlib(broken), /Adler-32/)
  assert.throws(() => inflateZlib(dynamic.subarray(0, dynamic.length - 10)), /截断|结束/)
  console.log("zlib inflate variants ok")
}

function testLth2MatchesLth1AndRawAs8BitBmp() {
  const w = 12
  const h = 8
  const total = w * h
  const palette = [0x0000, 0xffff, 0xffe0, 0xf800, 0x001f, 0x07e0]
  const indices = new Uint8Array(total)
  const raw = new Uint8Array(total * 2)
  for (let i = 0; i < total; i += 1) {
    const idx = i % 6
    indices[i] = idx
    const rgb = palette[idx]
    raw[i * 2] = rgb & 0xff
    raw[i * 2 + 1] = rgb >> 8
  }

  const lth1 = new Uint8Array(260 + 1 + total)
  lth1.set([0x4c, 0x54, 0x48, 0x31, w, 0, h, 0], 0)
  for (let i = 0; i < palette.length; i += 1) {
    lth1[8 + i * 2] = palette[i] & 0xff
    lth1[8 + i * 2 + 1] = palette[i] >> 8
  }
  lth1[260] = total - 1
  lth1.set(indices, 261)

  const compressed = zlib.deflateSync(indices)
  const lth2 = new Uint8Array(260 + compressed.length)
  lth2.set(lth1.subarray(0, 260), 0)
  lth2[3] = 0x32
  lth2.set(compressed, 260)

  const bmpRaw = bmpFromThumb(raw.buffer, w, h)
  const bmp1 = bmpFromThumb(lth1.buffer, w, h)
  const bmp2 = bmpFromThumb(lth2.buffer, w, h)
  assert.equal(Buffer.from(bmp1).readUInt16LE(28), 8)
  assert.equal(Buffer.from(bmp2).readUInt16LE(28), 8)
  assert.deepEqual(Buffer.from(bmp1), Buffer.from(bmp2))
  assert.deepEqual(decodeBmpRgbPixels(bmp1), decodeBmpRgbPixels(bmpRaw))
  assert.deepEqual(decodeBmpRgbPixels(bmp2), decodeBmpRgbPixels(bmpRaw))
  console.log("LTH2 8-bit BMP matches LTH1 and raw pixels ok")
}

function testBinEmbeddedTrailerRoundTrip() {
  const full = new Uint8Array(PANEL_WIDTH * PANEL_HEIGHT)
  for (let y = 0; y < PANEL_HEIGHT; y += 1) {
    const color = Math.floor((y / PANEL_HEIGHT) * 6) % 6
    full.fill(color, y * PANEL_WIDTH, (y + 1) * PANEL_WIDTH)
  }
  const baseBuf = encode(full, { compress: true })
  const withThumb = encode(full, { compress: true, thumb: true })
  const lth2 = encodeThumbLth2(full)
  assert.equal(Buffer.from(withThumb).toString("ascii", withThumb.byteLength - 4), "LTHF")
  const trailerLen = Buffer.from(withThumb).readUInt32LE(withThumb.byteLength - 8)
  assert.equal(trailerLen, lth2.length)
  assert.equal(withThumb.byteLength, baseBuf.byteLength + lth2.length + 8)
  assert.deepEqual(Buffer.from(appendThumbTrailer(baseBuf, lth2)), Buffer.from(withThumb))

  // 蓝牙上传剥离尾部应精确还原主帧
  assert.deepEqual(Buffer.from(stripThumbTrailer(withThumb)), Buffer.from(baseBuf))
  assert.deepEqual(Buffer.from(stripThumbTrailer(baseBuf)), Buffer.from(baseBuf))

  // 验证内嵌的 LTH2 可被直接解码为 8-bit 600x800 BMP
  const embeddedLth2 = new Uint8Array(withThumb, baseBuf.byteLength, lth2.length)
  const bmp = bmpFromThumb(embeddedLth2, 600, 800)
  assert.equal(bmp.byteLength, 1078 + 600 * 800)
  console.log("bin embedded LTHF trailer round-trip ok")
}

async function testSessionLanFastPath() {
  let statusCalls = 0
  let thumbCalls = 0
  let bleBodyLen = 0
  const bleLink = {
    kind: "bluetooth",
    closed: false,
    host: "",
    async request(method, path, opts) {
      if (path === "/clock") return { status: 200, body: new Uint8Array() }
      if (path === "/frame/transfer" && method === "POST") {
        bleBodyLen = opts.body.byteLength
        return { status: 202, body: Buffer.from('{"id":1}') }
      }
      if (path === "/frame/transfer" && method === "GET") {
        return { status: 200, body: Buffer.from('{"stage":"done"}') }
      }
      throw new Error(`unexpected ble ${method} ${path}`)
    },
  }
  const lanLink = {
    kind: "wifi",
    closed: false,
    host: "192.168.1.103",
    async request(method, path) {
      if (path === "/ota/status") {
        statusCalls += 1
        return { status: 200, body: new Uint8Array() }
      }
      if (path === "/frame/thumb") {
        thumbCalls += 1
        if (thumbCalls === 2) throw new Error("socket reset")
        return { status: 200, body: new Uint8Array([1, 2, 3, 4]) }
      }
      throw new Error(`unexpected ${method} ${path}`)
    },
  }
  const bleSession = new FrameSession(bleLink)
  const lanSession = new FrameSession(lanLink)
  bleSession.lanSession = lanSession
  bleSession.lastLanOkAt = Date.now()

  await bleSession.thumbnail("sd", "a.bin", 2, "lth2")
  assert.equal(statusCalls, 0)
  assert.equal(thumbCalls, 1)

  let prepared = 0
  bleSession.prepareWifi = async () => {
    prepared += 1
    bleSession.lanSession = lanSession
    bleSession.lastLanOkAt = Date.now()
    return lanSession
  }
  await bleSession.thumbnail("sd", "b.bin", 2, "lth2")
  assert.equal(prepared, 1)
  assert.equal(thumbCalls, 3)

  // 蓝牙 sendFrame 必须自动剥离 LTHF 尾部
  const dummyFrame = Buffer.concat([Buffer.from("EPD2"), Buffer.alloc(12), Buffer.from("ABCD"), Buffer.from("LTH2\x58\x02\x20\x03"), Buffer.alloc(260), Buffer.from("\x0c\x01\x00\x00LTHF")])
  dummyFrame.writeUInt32LE(4, 12)
  await bleSession.sendFrame(dummyFrame.buffer.slice(dummyFrame.byteOffset, dummyFrame.byteOffset + dummyFrame.byteLength), "sd", "Film 1.bin", null, false, { exactName: true })
  assert.equal(bleBodyLen, 20)
  console.log("session LAN fast-path & BLE trailer strip ok")
}

async function testLanIdleAlignmentAndThumbIndex() {
  let probeStatusCalls = 0
  let thumbCalls = 0
  let failProbe = true
  const bleSession = new FrameSession({
    kind: "bluetooth",
    host: "127.0.0.1",
    deviceId: "38:44:be:cf:25:8a",
    async request() { throw new Error("unexpected ble") },
  })
  assert.equal(bleSession.lanIdleWindowMs(), 6000)
  bleSession.lastStatus = { wifi_idle_ms: 0 }
  assert.equal(bleSession.lanIdleWindowMs(), 25000)
  bleSession.lastStatus = { wifi_idle_ms: 10000 }
  assert.equal(bleSession.lanIdleWindowMs(), 8200)
  bleSession.lastStatus = { wifi_idle_ms: 3000 }
  assert.equal(bleSession.lanIdleWindowMs(), 1200)

  const staleLan = new FrameSession({
    kind: "wifi",
    host: "192.168.1.103",
    port: 8080,
    async request(method, path) {
      if (path === "/ota/status") {
        probeStatusCalls += 1
        if (failProbe) throw new Error("timeout")
        return { status: 200, body: Buffer.from(JSON.stringify({ id: "38:44:be:cf:25:88", wifi_idle_ms: 10000 })) }
      }
      if (path === "/frame/thumb") {
        thumbCalls += 1
        return { status: 200, body: new Uint8Array([9, 8, 7]) }
      }
      throw new Error(`unexpected ${method} ${path}`)
    },
  })
  const freshLan = new FrameSession({
    kind: "wifi",
    host: "192.168.1.103",
    port: 8080,
    async request(method, path) {
      if (path === "/frame/thumb") {
        thumbCalls += 1
        return { status: 200, body: new Uint8Array([1, 2, 3]) }
      }
      throw new Error(`unexpected ${method} ${path}`)
    },
  })
  bleSession.identity = "38:44:be:cf:25:88"
  bleSession.lanSession = staleLan
  bleSession.lastLanOkAt = Date.now() - 2000 // > 1200ms protect window
  let woke = 0
  bleSession.prepareWifi = async () => {
    woke += 1
    bleSession.lanSession = freshLan
    bleSession.lastLanOkAt = Date.now()
    return freshLan
  }
  const res1 = await bleSession.thumbnail("sd", "x.bin", 2, "lth2")
  assert.equal(probeStatusCalls, 1)
  assert.equal(woke, 1)
  assert.equal(thumbCalls, 1)
  assert.deepEqual(Array.from(res1.data), [1, 2, 3])

  // 若快速探活成功，应直接复用原 lanSession 而无需唤醒
  failProbe = false
  bleSession.lanSession = staleLan
  bleSession.lastLanOkAt = Date.now() - 2000
  const res2 = await bleSession.thumbnail("sd", "y.bin", 2, "lth2")
  assert.equal(probeStatusCalls, 2)
  assert.equal(woke, 1)
  assert.equal(thumbCalls, 2)
  assert.deepEqual(Array.from(res2.data), [9, 8, 7])

  // 验证缩略图索引持久化及失效文件剔除
  const store = {}
  const prevWx = global.wx
  global.wx = {
    getStorageSync: (k) => store[k],
    setStorageSync: (k, v) => { store[k] = v },
    getFileSystemManager: () => ({
      accessSync(p) { if (!String(p).includes("good")) throw new Error("ENOENT") },
    }),
  }
  try {
    const idx = new Map([["dev::a.bin::1", "/tmp/good-a.bmp"], ["dev::b.bin::1", "/tmp/missing-b.bmp"]])
    saveThumbIndex(idx)
    const loaded = loadThumbIndex()
    assert.equal(loaded.size, 1)
    assert.equal(loaded.get("dev::a.bin::1"), "/tmp/good-a.bmp")
  } finally {
    global.wx = prevWx
  }
  console.log("lan idle alignment & persistent thumb index ok")
}

async function testCancelPrefetchPreservesLan() {
  const previousWx = global.wx
  let attempts = 0
  const signal = { aborted: false }
  global.wx = {
    request({ fail, complete }) {
      attempts += 1
      return { abort() { fail({ errMsg: "request:fail abort" }); complete() } }
    },
  }
  try {
    const session = new FrameSession({ kind: "bluetooth" })
    const lan = FrameSession.wifi("192.168.1.103")
    session.lanSession = lan
    session.lastLanOkAt = Date.now()
    const task = session.thumbnail("sd", "a.bin", 2, "lth2", signal)
    await Promise.resolve()
    signal.aborted = true
    signal.cancel()
    await assert.rejects(task, { cancelled: true })
    assert.equal(attempts, 1)
    assert.equal(session.lanSession, lan)
    assert.equal(session.previewBusy, 0)
  } finally {
    global.wx = previousWx
  }
}

async function testPreviewAfterBridgeLoss() {
  const previousWx = global.wx
  const id = "38:44:be:cf:25:88"
  let reported = id
  let probes = 0
  const session = new FrameSession({
    kind: "bluetooth",
    connected: false,
    async request() { throw new Error("蓝牙桥无响应") },
  })
  session.identity = id
  global.wx = {
    getStorageSync: () => "192.168.1.103",
    request({ url, success, fail }) {
      assert.equal(url, "http://192.168.1.103:8080/ota/status")
      probes += 1
      if (!reported) return fail({ errMsg: "request:fail timeout" })
      success({ statusCode: 200, data: { id: reported } })
    },
  }
  try {
    const [a, b] = await Promise.all([session.transport(true), session.transport(true)])
    assert.equal(a, b)
    assert.equal(probes, 1)
    assert.equal(session.statusError, true)
    session.lastLanOkAt = 0
    await Promise.all([session.transport(true), session.transport(true)])
    assert.equal(probes, 2)
    session.lanSession = null
    reported = "38:44:be:cf:25:99"
    await assert.rejects(session.transport(true), /不一致/)
    assert.equal(session.lanSession, null)
    reported = null
    await assert.rejects(session.transport(true), /蓝牙桥无响应/)
  } finally {
    global.wx = previousWx
  }
}

function testColdLaunchKeepsIndexedThumbs() {
  const previousWx = global.wx
  const previousApp = global.App
  const removed = []
  const root = "wxfile://usr"
  let app
  global.App = (definition) => { app = definition }
  global.wx = {
    env: { USER_DATA_PATH: root },
    getStorageSync: () => [{ key: "frame::a.bin::1", path: `${root}/frame-thumb-1-1.bmp` }],
    getFileSystemManager: () => ({
      readdir: ({ success }) => success({ files: ["frame-thumb-1-1.bmp", "frame-thumb-1-2.bmp", "unrelated.bmp"] }),
      unlink: ({ filePath }) => removed.push(filePath),
    }),
  }
  try {
    require("../miniprogram/app")
    app.onLaunch()
    assert.deepEqual(removed, [`${root}/frame-thumb-1-2.bmp`])
  } finally {
    global.wx = previousWx
    global.App = previousApp
  }
}

async function main() {
  testColdLaunchKeepsIndexedThumbs()
  testZlibInflateVariants()
  testLth2MatchesLth1AndRawAs8BitBmp()
  testBinEmbeddedTrailerRoundTrip()
  await testSessionLanFastPath()
  await testPreviewAfterBridgeLoss()
  await testCancelPrefetchPreservesLan()
  await testLanIdleAlignmentAndThumbIndex()
}

main().catch((err) => {
  console.error(err)
  process.exit(1)
})
