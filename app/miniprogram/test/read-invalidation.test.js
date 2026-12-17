const assert = require("node:assert/strict")
const { FrameSession } = require("../miniprogram/frame/session")

/**
 * 读缓存失效的回归。
 *
 * 列表与容量会被缓存供页面重建时复用，但写操作之后必须立即失效：
 * 上传、重命名、删除、组件推送、恢复出厂与主动刷新之后，
 * 旧的缓存和在途结果都不能再污染列表与容量。
 */
const requests = []

function bufferOf(text) {
  const buffer = Buffer.from(String(text), "utf8")
  return buffer.buffer.slice(buffer.byteOffset, buffer.byteOffset + buffer.byteLength)
}

function makeSession(options = {}) {
  requests.length = 0
  const link = {
    kind: "bluetooth",
    host: "127.0.0.1",
    deviceId: "38:44:be:cf:25:8a",
    connected: true,
    closed: false,
    async request(method, requestPath, opts = {}) {
      const query = Object.entries(opts.query || {})
        .map(([key, value]) => `${key}=${value}`)
        .join("&")
      const full = `${requestPath}${query ? `?${query}` : ""}`
      requests.push(`${method} ${full}`)
      if (full.startsWith("/frames/storage")) {
        return { status: 200, headers: {}, body: bufferOf(JSON.stringify({ sd: { used_bytes: 1, total_bytes: 2 } })) }
      }
      if (full.startsWith("/frames")) {
        if (options.hangFrames) await new Promise((resolve) => options.hangFrames.push(resolve))
        const frames = (options.frames || [{ id: "a.bin" }]).map((item) => ({ id: item.id }))
        return { status: 200, headers: {}, body: bufferOf(JSON.stringify({ available: true, frames })) }
      }
      if (full.startsWith("/frame/transfer")) {
        return { status: 202, headers: {}, body: bufferOf(JSON.stringify({ id: "transfer-1" })) }
      }
      if (full.startsWith("/playlist")) {
        return { status: 200, headers: {}, body: bufferOf(JSON.stringify({ enabled: true })) }
      }
      if (full.startsWith("/widget")) {
        return { status: 200, headers: {}, body: bufferOf(JSON.stringify({ id: "widget-1" })) }
      }
      if (full.startsWith("/clock")) {
        return { status: 200, headers: {}, body: bufferOf("{}") }
      }
      if (full.startsWith("/frame/display")) {
        return { status: 202, headers: {}, body: bufferOf("") }
      }
      if (full.startsWith("/frame")) {
        return { status: 204, headers: {}, body: bufferOf("") }
      }
      return { status: 200, headers: {}, body: bufferOf("{}") }
    },
    async close() {},
  }
  const session = new FrameSession(link)
  session.identity = "38:44:be:cf:25:88"
  return session
}

async function testListIsCachedAndReused() {
  const session = makeSession()
  const first = await session.pictures("sd")
  const second = await session.pictures("sd")
  assert.equal(requests.filter((r) => r.startsWith("GET /frames")).length, 1, "the list should be fetched once")
  assert.deepEqual(second, first, "the cached list should be reused")
  console.log("list is cached and reused ok")
}

async function testRemoveInvalidatesListAndCapacity() {
  const session = makeSession()
  await session.pictures("sd")
  await session.storage()
  const before = requests.length
  await session.remove("sd", "a.bin")
  await session.pictures("sd")
  await session.storage()
  const after = requests.length - before
  // 删除之后列表与容量都要重新取。
  assert.ok(after >= 3, `remove must invalidate list and capacity, got ${after} requests`)
  console.log("remove invalidates list and capacity ok")
}

async function testPlaylistInvalidatesList() {
  const session = makeSession()
  await session.pictures("sd")
  const before = requests.filter((r) => r.startsWith("GET /frames")).length
  await session.playlist({ order: ["a.bin"] })
  await session.pictures("sd")
  const after = requests.filter((r) => r.startsWith("GET /frames")).length
  assert.ok(after > before, "changing the playlist must invalidate the list")
  console.log("playlist invalidates list ok")
}

async function testUploadInvalidatesBeforeSending() {
  const session = makeSession()
  await session.pictures("sd")
  assert.ok(session.cachedRead("pictures:sd:"), "the list should be cached before the upload")
  const frame = new Uint8Array([1, 2, 3, 4]).buffer
  // 上传会等待写屏回执，这里只需要确认缓存已被失效。
  await session.sendFrame(frame, "sd", "photo.bin", null, false, { exactName: true }).catch(() => {})
  assert.equal(session.cachedRead("pictures:sd:"), null, "the upload must invalidate the cached list")
  console.log("upload invalidates before sending ok")
}

async function testLateResultDoesNotRepopulateCache() {
  const hangFrames = []
  const session = makeSession({ hangFrames })
  // 第一次请求悬而未决。
  const pending = session.pictures("sd")
  await new Promise((resolve) => setTimeout(resolve, 10))
  // 期间发生了一次写操作。
  session.invalidateReads()
  // 旧请求这时才回来。
  hangFrames.forEach((resolve) => resolve())
  await pending
  assert.equal(session.cachedRead("pictures:sd:"), null, "a late result must not repopulate the cache")
  console.log("late result does not repopulate cache ok")
}

async function testExplicitInvalidateIsExposed() {
  const session = makeSession()
  await session.pictures("sd")
  assert.ok(session.cachedRead("pictures:sd:"), "the list should be cached")
  // Worker2 的恢复出厂流程用这个入口失效，不另写一套。
  session.invalidateReads()
  assert.equal(session.cachedRead("pictures:sd:"), null, "invalidateReads must clear the cache")
  console.log("explicit invalidate is exposed ok")
}

async function testPaginationIsNotSharedAcrossCursors() {
  const session = makeSession()
  await session.pictures("sd")
  await session.pictures("sd", "cursor-1")
  const frames = requests.filter((r) => r.startsWith("GET /frames"))
  assert.equal(frames.length, 2, "different cursors must be fetched separately")
  console.log("pagination is not shared across cursors ok")
}

async function testStorageGenerationInvalidatesCaches() {
  const session = makeSession()
  session.recordStatus({ storage_generation: 0 })
  await session.pictures("sd")
  assert.ok(session.cachedRead("pictures:sd:"), "the list should be cached before remount")
  session.recordStatus({ storage_generation: 1 })
  assert.equal(session.cachedRead("pictures:sd:"), null, "a new SD mount generation must invalidate the list")
  console.log("storage generation invalidates caches ok")
}

Promise.resolve()
  .then(testListIsCachedAndReused)
  .then(testRemoveInvalidatesListAndCapacity)
  .then(testPlaylistInvalidatesList)
  .then(testUploadInvalidatesBeforeSending)
  .then(testLateResultDoesNotRepopulateCache)
  .then(testExplicitInvalidateIsExposed)
  .then(testPaginationIsNotSharedAcrossCursors)
  .then(testStorageGenerationInvalidatesCaches)
  .then(() => console.log("read-invalidation ok"))
