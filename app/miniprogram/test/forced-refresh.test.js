const assert = require("node:assert/strict")
const { FrameSession } = require("../miniprogram/frame/session")

/**
 * 强制刷新与外部变更的回归。
 *
 * 读缓存没有到期时间，只在写操作后失效。相框换卡、别的客户端上传、
 * 或者相框自己改了内容之后，缓存里的清单和容量已经过期，
 * 必须能显式重取；但已经在途的那一次读取仍然复用，
 * 免得蓝牙只有一条通道时被并发请求挤掉。
 */
function bufferOf(text) {
  const buffer = Buffer.from(String(text), "utf8")
  return buffer.buffer.slice(buffer.byteOffset, buffer.byteOffset + buffer.byteLength)
}

function makeSession() {
  const link = {
    kind: "bluetooth",
    host: "127.0.0.1",
    deviceId: "38:44:be:cf:25:8a",
    connected: true,
    closed: false,
    async request(method, requestPath) {
      return { status: 200, headers: {}, body: bufferOf(JSON.stringify({ available: true, frames: [] })) }
    },
    async close() {},
  }
  const session = new FrameSession(link)
  session.identity = "38:44:be:cf:25:88"
  return session
}

async function testRefreshPicksUpExternalChange() {
  const session = makeSession()
  let listed = "old.bin"
  session.readPictures = () => Promise.resolve({ pictures: [{ id: listed }], next: "" })

  const before = await session.pictures("sd")
  assert.equal(before.pictures[0].id, "old.bin", "the first read returns the current list")

  // 别的客户端往相框里传了一张图，缓存里的清单已经过期。
  listed = "new.bin"
  const after = await session.refreshPictures("sd")
  assert.equal(after.pictures[0].id, "new.bin", `a forced refresh must return the new list, got ${after.pictures[0].id}`)
  console.log("forced refresh picks up an external change ok")
}

async function testForcedRefreshSkipsTheCache() {
  const session = makeSession()
  let calls = 0
  session.readPictures = () => {
    calls += 1
    return Promise.resolve({ pictures: [{ id: `p${calls}.bin` }], next: "" })
  }

  await session.pictures("sd")
  assert.equal(calls, 1, "the list is read once")
  await session.refreshPictures("sd")
  assert.equal(calls, 2, `a forced refresh must read again, got ${calls} calls`)
  console.log("forced refresh skips the cache ok")
}

async function testForcedRefreshReusesTheInflightRequest() {
  const session = makeSession()
  let calls = 0
  let release = null
  session.readPictures = () => {
    calls += 1
    return new Promise((resolve) => {
      release = () => resolve({ pictures: [{ id: "pending.bin" }], next: "" })
    })
  }

  // 先发一次并挂住。
  const pending = session.pictures("sd")
  await new Promise((resolve) => setTimeout(resolve, 10))
  // 强制刷新时，正在路上的那次就是最近的一次，直接复用。
  // 这里不能就地 await：复用返回的正是那个还没结束的请求。
  const forced = session.refreshPictures("sd")
  assert.equal(calls, 1, `a forced refresh must reuse the inflight request, got ${calls} calls`)
  release()
  assert.equal((await pending).pictures[0].id, "pending.bin", "the inflight read resolves normally")
  assert.equal((await forced).pictures[0].id, "pending.bin", "the forced refresh shares the inflight result")
  console.log("forced refresh reuses the inflight request ok")
}

async function testForcedRefreshRefetchesCapacity() {
  const session = makeSession()
  let usage = "1 MB/2 MB"
  session.readStorage = () => Promise.resolve({ sd: usage, sdMounted: true })

  const before = await session.storage()
  assert.equal(before.sd, "1 MB/2 MB", "the first read returns the current capacity")

  // 换卡之后容量变了。
  usage = "3 MB/8 MB"
  const after = await session.refreshStorage()
  assert.equal(after.sd, "3 MB/8 MB", `a forced refresh must return the new capacity, got ${after.sd}`)
  console.log("forced refresh refetches the capacity ok")
}

async function testForcedRefreshKeepsOtherKeys() {
  const session = makeSession()
  session.readPictures = (source, after) => Promise.resolve({ pictures: [{ id: `${after || "first"}.bin` }], next: "" })

  // 先把第一页和第二页都缓存住。
  await session.pictures("sd")
  await session.pictures("sd", "cursor-1")

  // 强制刷新第一页，不该把第二页的缓存一起清掉。
  await session.refreshPictures("sd")
  const second = await session.pictures("sd", "cursor-1")
  assert.equal(second.pictures[0].id, "cursor-1.bin", "refreshing one cursor must not drop the other cursor's cache")
  console.log("forced refresh keeps the other cursors ok")
}

Promise.resolve()
  .then(testRefreshPicksUpExternalChange)
  .then(testForcedRefreshSkipsTheCache)
  .then(testForcedRefreshReusesTheInflightRequest)
  .then(testForcedRefreshRefetchesCapacity)
  .then(testForcedRefreshKeepsOtherKeys)
  .then(() => console.log("forced-refresh ok"))
