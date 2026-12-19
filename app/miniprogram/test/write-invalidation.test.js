const assert = require("node:assert/strict")
const path = require("node:path")
const { FrameSession } = require("../miniprogram/frame/session")

/**
 * 鍐欏悗绔嬪嵆閲嶈涓庡彇娑堥浂璇锋眰鐨勫洖褰掋€? *
 * 娓呭崟鍜屽閲忓彧鍦ㄥ啓鎿嶄綔鎴愬姛鍚庡け鏁堬紱澶辫触涓嶈兘娓呮帀宸叉湁鍐呭锛? * 鐢ㄦ埛鍙栨秷鏇翠笉鑳藉彂鍑哄崗璁姹傘€? */
function bufferOf(text) {
  const buffer = Buffer.from(String(text), "utf8")
  return buffer.buffer.slice(buffer.byteOffset, buffer.byteOffset + buffer.byteLength)
}

function makeSession(operation) {
  const requests = []
  let resolvedOperation = operation
  const decodeBody = (value) => JSON.parse(Buffer.from(value).toString("utf8"))
  const link = {
    kind: "bluetooth",
    host: "127.0.0.1",
    deviceId: "38:44:be:cf:25:8a",
    connected: true,
    closed: false,
    async request(method, requestPath, options = {}) {
      requests.push(`${method} ${requestPath}`)
      if (requestPath === "/frames/rename") assert.deepEqual(options.query, { source: "sd" })
      if (requestPath.startsWith("/frames/storage")) {
        return { status: 200, headers: {}, body: bufferOf(JSON.stringify({ sd: { used_bytes: 1, total_bytes: 2 } })) }
      }
      if (requestPath.startsWith("/frames") && requestPath !== "/frames/rename") {
        return { status: 200, headers: {}, body: bufferOf(JSON.stringify({ available: true, frames: [{ id: "a.bin" }] })) }
      }
      return typeof resolvedOperation === "function"
        ? resolvedOperation(method, requestPath)
        : resolvedOperation
    },
    async close() {},
  }
  const session = new FrameSession(link)
  session.identity = "38:44:be:cf:25:88"
  return { session, requests, setOperation(next) { resolvedOperation = next } }
}

async function readOnce(session) {
  await session.pictures("sd")
  await session.storage()
}

function readCount(requests, before) {
  return requests.slice(before).filter((request) => request.startsWith("GET /frames")).length
}

async function testRemoveInvalidatesThenRereads() {
  const { session, requests, setOperation } = makeSession({})
  setOperation({ status: 204, headers: {}, body: bufferOf("") })
  await readOnce(session)
  const before = requests.length
  await session.remove("sd", "a.bin")
  assert.equal(session.cachedRead("pictures:sd:"), null, "a successful remove must invalidate the list")
  await readOnce(session)
  assert.equal(readCount(requests, before), 2, "remove must force an immediate list and capacity re-read")
  console.log("remove invalidates then rereads ok")
}

async function testRenameInvalidatesThenRereads() {
  const { session, requests, setOperation } = makeSession({})
  await readOnce(session)
  const before = requests.length
  setOperation((method, requestPath) => requestPath.startsWith("/frames/rename") ? {
    status: 200,
    headers: {},
    body: bufferOf(JSON.stringify({ ok: true, id: "new.bin", name: "new.bin", references: [] })),
  } : { status: 404, headers: {}, body: bufferOf("") })
  await session.renameFrame("sd", "a.bin", "new.bin")
  assert.equal(session.cachedRead("pictures:sd:"), null, "a successful rename must invalidate the list")
  await readOnce(session)
  assert.equal(readCount(requests, before), 2, "rename must force an immediate list and capacity re-read")
  console.log("rename invalidates then rereads ok")
}

async function testResetInvalidatesThenRereads() {
  const { session, requests, setOperation } = makeSession({})
  await readOnce(session)
  const before = requests.length
  setOperation((method, requestPath) => requestPath.startsWith("/factory-reset") ? {
    status: 200,
    headers: {},
    body: bufferOf(JSON.stringify({ ok: true, state: "rebooting", reboot_in_ms: 1500 })),
  } : { status: 404, headers: {}, body: bufferOf("") })
  await session.factoryReset()
  assert.equal(session.cachedRead("pictures:sd:"), null, "a successful reset must invalidate the list")
  await readOnce(session)
  assert.equal(readCount(requests, before), 2, "reset must force an immediate list and capacity re-read")
  console.log("reset invalidates then rereads ok")
}

async function testFailedWriteKeepsCache() {
  const cases = [
    ["remove", (session) => session.remove("sd", "a.bin")],
    ["rename", (session) => session.renameFrame("sd", "a.bin", "new.bin")],
    ["reset", (session) => session.factoryReset()],
  ]
  for (const [name, action] of cases) {
    const { session, setOperation } = makeSession({})
    setOperation((method, requestPath) => requestPath.startsWith("/frames/storage") || (requestPath.startsWith("/frames") && requestPath !== "/frames/rename")
      ? { status: 200, headers: {}, body: bufferOf(JSON.stringify({ available: true, frames: [{ id: "a.bin" }] })) }
      : { status: 409, headers: {}, body: bufferOf("conflict\n") })
    await readOnce(session)
    await assert.rejects(action(session), /conflict/)
    assert.ok(session.cachedRead("pictures:sd:"), `${name} failure must keep the cached list`)
  }
  console.log("failed writes keep cache ok")
}

async function testCancelRemoveSendsNothing() {
  const calls = []
  const session = {
    identity: "38:44:be:cf:25:88",
    link: { kind: "bluetooth" },
    async remove() { calls.push("remove") },
  }
  const workspacePath = require.resolve("../miniprogram/frame/workspace")
  const originalWorkspace = require.cache[workspacePath]
  require.cache[workspacePath] = { id: workspacePath, filename: workspacePath, loaded: true, exports: { current: () => session } }
  const modulePath = path.resolve(__dirname, "../miniprogram/pages/gallery/index.js")
  let definition = null
  const originalPage = global.Page
  const originalWx = global.wx
  global.wx = { showModal(options) { options.success({ confirm: false }) } }
  global.Page = (def) => { definition = def }
  try {
    delete require.cache[modulePath]
    require(modulePath)
  } finally {
    global.Page = originalPage
    if (originalWorkspace) require.cache[workspacePath] = originalWorkspace
    else delete require.cache[workspacePath]
    global.wx = originalWx
  }
  const page = { data: { pictures: [{ id: "a.bin", name: "a", removable: true }], selected: "a.bin" }, setData(patch) { Object.assign(this.data, patch) } }
  Object.assign(page, definition)
  page.remove()
  await new Promise((resolve) => setTimeout(resolve, 20))
  assert.deepEqual(calls, [], "cancel must not send a remove request")
  assert.equal(page.data.busy, false, "cancel must not leave the page busy")
  console.log("cancel remove sends nothing ok")
}

Promise.resolve()
  .then(testRemoveInvalidatesThenRereads)
  .then(testRenameInvalidatesThenRereads)
  .then(testResetInvalidatesThenRereads)
  .then(testFailedWriteKeepsCache)
  .then(testCancelRemoveSendsNothing)
  .then(() => console.log("write-invalidation ok"))
