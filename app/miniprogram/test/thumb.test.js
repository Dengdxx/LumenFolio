const assert = require("node:assert/strict")
const zlib = require("node:zlib")
const { deflateZlib, inflateZlib } = require("../miniprogram/frame/zlib")
const { bmpFromThumb } = require("../miniprogram/frame/thumb")
const { FrameSession } = require("../miniprogram/frame/session")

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

function testZlibInflateVariants() {
  const sample = makePattern(80000)
  // 1. Node zlib 存储块 (level 0)
  const stored = zlib.deflateSync(sample, { level: 0 })
  assert.deepEqual(Buffer.from(inflateZlib(stored)), sample)

  // 2. Node zlib 固定霍夫曼
  const fixed = zlib.deflateSync(sample, { strategy: zlib.constants.Z_FIXED })
  assert.deepEqual(Buffer.from(inflateZlib(fixed)), sample)

  // 3. Node zlib 默认动态霍夫曼（与 ESP32 miniz 同类）
  const dynamic = zlib.deflateSync(sample)
  assert.deepEqual(Buffer.from(inflateZlib(dynamic, sample.length)), sample)

  // 4. 自研 deflateZlib <-> inflateZlib 往返
  const selfDeflated = deflateZlib(sample)
  assert.deepEqual(Buffer.from(inflateZlib(selfDeflated)), sample)

  // 5. 空数据与损坏校验异常
  assert.equal(inflateZlib(zlib.deflateSync(Buffer.alloc(0))).length, 0)
  const broken = Buffer.from(dynamic)
  broken[broken.length - 1] ^= 0xff
  assert.throws(() => inflateZlib(broken), /Adler-32/)
  assert.throws(() => inflateZlib(dynamic.subarray(0, dynamic.length - 10)), /截断|结束/)
  console.log("zlib inflate variants ok")
}

function testLth2MatchesLth1AndRaw() {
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

  // Build LTH1 (using literal PackBits block)
  const lth1 = new Uint8Array(260 + 1 + total)
  lth1.set([0x4c, 0x54, 0x48, 0x31, w, 0, h, 0], 0)
  for (let i = 0; i < palette.length; i += 1) {
    lth1[8 + i * 2] = palette[i] & 0xff
    lth1[8 + i * 2 + 1] = palette[i] >> 8
  }
  lth1[260] = total - 1
  lth1.set(indices, 261)

  // Build LTH2
  const compressed = zlib.deflateSync(indices)
  const lth2 = new Uint8Array(260 + compressed.length)
  lth2.set(lth1.subarray(0, 260), 0)
  lth2[3] = 0x32
  lth2.set(compressed, 260)

  const bmpRaw = Buffer.from(bmpFromThumb(raw.buffer, w, h))
  const bmp1 = Buffer.from(bmpFromThumb(lth1.buffer, w, h))
  const bmp2 = Buffer.from(bmpFromThumb(lth2.buffer, w, h))
  assert.deepEqual(bmp1, bmpRaw)
  assert.deepEqual(bmp2, bmpRaw)
  console.log("LTH2 matches LTH1 and raw ok")
}

async function testSessionLanFastPath() {
  let statusCalls = 0
  let thumbCalls = 0
  const bleLink = {
    kind: "bluetooth",
    closed: false,
    host: "",
    async request() { throw new Error("unexpected ble") },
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

  // 4 秒内连续请求跳过 status 探测
  await bleSession.thumbnail("sd", "a.bin", 2, "lth2")
  assert.equal(statusCalls, 0)
  assert.equal(thumbCalls, 1)

  // 若缓存通道报错，清掉 lanSession 并走 prepareWifi 重试一次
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
  console.log("session LAN fast-path ok")
}

async function main() {
  testZlibInflateVariants()
  testLth2MatchesLth1AndRaw()
  await testSessionLanFastPath()
}

main().catch((err) => {
  console.error(err)
  process.exit(1)
})
