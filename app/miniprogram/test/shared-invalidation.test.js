const assert = require("node:assert/strict")
const { FrameSession } = require("../miniprogram/frame/session")

/**
 * 跨通道失效状态的回归。
 *
 * 蓝牙会话与局域网会话指向同一台相框，共用缓存与在途请求表；
 * 失效状态也必须一起共享，否则两边的世代计数会各走各的，
 * 旧的在途结果仍旧会写回缓存并污染界面。
 *
 * 断言一律落在真实的结果上：每次都用可控的延迟 Promise 让旧请求晚于
 * 失效返回，直接比较两次读取拿到的清单内容，
 * 不比较计数器这类可能同为 undefined 而空过的内部字段。
 */
function bufferOf(text) {
  const buffer = Buffer.from(String(text), "utf8")
  return buffer.buffer.slice(buffer.byteOffset, buffer.byteOffset + buffer.byteLength)
}

function makeLink(tag) {
  return {
    kind: tag === "lan" ? "wifi" : "bluetooth",
    host: "127.0.0.1",
    deviceId: "38:44:be:cf:25:8a",
    connected: true,
    closed: false,
    tag,
    async request(method, requestPath) {
      return { status: 200, headers: {}, body: bufferOf(JSON.stringify({ available: true, frames: [] })) }
    },
    async close() {},
  }
}

/** 造一对指向同一台相框的会话，走真实的 acceptLan 路径。 */
function makePair() {
  const ble = new FrameSession(makeLink("ble"))
  const lan = new FrameSession(makeLink("lan"))
  ble.identity = "38:44:be:cf:25:88"
  ble.acceptLan(lan, { identity: "38:44:be:cf:25:88" })
  return { ble, lan }
}

/** 造一个可以手动放行的延迟读取，返回放行函数。 */
function delayedRead(pictureId) {
  let release = null
  const read = () => new Promise((resolve) => {
    release = () => resolve({ pictures: [{ id: pictureId }], next: "" })
  })
  return { read, release: () => release() }
}

async function testOldLanResultCannotReplaceBleCache() {
  const { ble, lan } = makePair()
  const old = delayedRead("old.bin")
  lan.readPictures = old.read
  ble.readPictures = () => Promise.resolve({ pictures: [{ id: "new.bin" }], next: "" })

  // 局域网的请求先挂住。
  const pending = lan.pictures("sd")
  await new Promise((resolve) => setTimeout(resolve, 10))
  // 蓝牙这边失效，世代必须一起前进。
  ble.invalidateReads()

  // 失效之后，蓝牙侧取到的是新结果。
  const fresh = await ble.pictures("sd")
  assert.equal(fresh.pictures[0].id, "new.bin", `the fresh read must return the new list, got ${fresh.pictures[0].id}`)

  // 旧的局域网请求这时才回来。
  old.release()
  await pending

  // 旧结果不能替换缓存。
  const after = await ble.pictures("sd")
  assert.equal(after.pictures[0].id, "new.bin", `a stale LAN result must not replace the cache, got ${after.pictures[0].id}`)
  console.log("old LAN result cannot replace the BLE cache ok")
}

async function testOldBleResultCannotReplaceLanCache() {
  const { ble, lan } = makePair()
  const old = delayedRead("old.bin")
  ble.readPictures = old.read
  lan.readPictures = () => Promise.resolve({ pictures: [{ id: "new.bin" }], next: "" })

  const pending = ble.pictures("sd")
  await new Promise((resolve) => setTimeout(resolve, 10))
  // 局域网这边失效，蓝牙侧的在途结果同样必须作废。
  lan.invalidateReads()

  const fresh = await lan.pictures("sd")
  assert.equal(fresh.pictures[0].id, "new.bin", `the fresh read must return the new list, got ${fresh.pictures[0].id}`)

  old.release()
  await pending

  const after = await lan.pictures("sd")
  assert.equal(after.pictures[0].id, "new.bin", `a stale BLE result must not replace the cache, got ${after.pictures[0].id}`)
  console.log("old BLE result cannot replace the LAN cache ok")
}

async function testCapacityIsSharedAndRefetched() {
  const { ble, lan } = makePair()
  ble.readStorage = () => Promise.resolve({ sd: "ble", sdMounted: true })
  lan.readStorage = () => Promise.resolve({ sd: "lan", sdMounted: true })

  const first = await ble.storage()
  assert.equal(first.sd, "ble", "the first read comes from the requesting side")
  // 两条通道指向同一台相框，容量只取一次。
  const shared = await lan.storage()
  assert.equal(shared.sd, "ble", `the capacity must be shared between channels, got ${shared.sd}`)

  // 失效之后，局域网侧要能重新取到自己的容量。
  ble.invalidateReads()
  const second = await lan.storage()
  assert.equal(second.sd, "lan", `the capacity must be refetched after invalidation, got ${second.sd}`)
  console.log("capacity is shared and refetched ok")
}

async function testPaginationSharesTheSameCursorOnly() {
  const { ble, lan } = makePair()
  const seen = []
  ble.readPictures = (source, after) => {
    seen.push(`ble:${after}`)
    return Promise.resolve({ pictures: [{ id: `${after || "first"}.bin` }], next: "" })
  }
  lan.readPictures = (source, after) => {
    seen.push(`lan:${after}`)
    return Promise.resolve({ pictures: [{ id: `${after || "first"}.bin` }], next: "" })
  }
  await ble.pictures("sd")
  await lan.pictures("sd", "cursor-1")
  await ble.pictures("sd", "cursor-1")
  // 同一游标只取一次，不同游标各取一次。
  assert.equal(seen.filter((item) => item.endsWith(":cursor-1")).length, 1, "the same cursor must be fetched once")
  assert.equal(seen.filter((item) => item.endsWith(":")).length, 1, "the first page must be fetched once")
  console.log("pagination shares the same cursor only ok")
}

Promise.resolve()
  .then(testOldLanResultCannotReplaceBleCache)
  .then(testOldBleResultCannotReplaceLanCache)
  .then(testCapacityIsSharedAndRefetched)
  .then(testPaginationSharesTheSameCursorOnly)
  .then(() => console.log("shared-invalidation ok"))
