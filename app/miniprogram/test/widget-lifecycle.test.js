const test = require("node:test")
const assert = require("node:assert/strict")
const { FrameSession } = require("../miniprogram/frame/session")

function bufferOf(text) {
  const buffer = Buffer.from(String(text), "utf8")
  return buffer.buffer.slice(buffer.byteOffset, buffer.byteOffset + buffer.byteLength)
}

function makeSession(handler) {
  const requests = []
  const link = {
    kind: "bluetooth",
    host: "127.0.0.1",
    deviceId: "38:44:be:cf:25:8a",
    connected: true,
    closed: false,
    async request(method, requestPath, options = {}) {
      requests.push({ method, path: requestPath, query: options.query || {} })
      return handler(method, requestPath, options)
    },
    async close() {},
  }
  const session = new FrameSession(link)
  session.identity = "38:44:be:cf:25:88"
  session.transport = async () => session
  return { session, requests }
}

test("组件列表与移除使用独立接口", async () => {
  const { session, requests } = makeSession(async (method, requestPath) => {
    if (method === "GET" && requestPath === "/widgets") {
      return {
        status: 200,
        headers: {},
        body: bufferOf(JSON.stringify({
          available: true,
          widgets: [{
            id: "LF-memo-123.bin", kind: "memo", exists: true,
            has_user_content: true, registered: true, enabled: false, carousel: false,
          }],
        })),
      }
    }
    if (method === "DELETE" && requestPath === "/widget") {
      return { status: 204, headers: {}, body: bufferOf("") }
    }
    if (method === "POST" && requestPath === "/widget/register") {
      return { status: 200, headers: {}, body: bufferOf(JSON.stringify({ registered: true })) }
    }
    return { status: 404, headers: {}, body: bufferOf("") }
  })

  const listed = await session.widgets()
  assert.equal(listed.widgets[0].id, "LF-memo-123.bin")
  assert.equal(listed.widgets[0].enabled, false)
  await session.registerWidget("LF-memo-123.bin")
  await session.removeWidget("LF-memo-123.bin")
  assert.deepEqual(requests.map((item) => `${item.method} ${item.path}`), [
    "GET /widgets",
    "POST /widget/register",
    "DELETE /widget",
  ])
  assert.equal(requests[1].query.id, "LF-memo-123.bin")
  assert.equal(requests[2].query.source, "sd")
})

test("组件保存成功但登记失败时复用同一 ID 重试登记", async () => {
  let uploads = 0
  const { session, requests } = makeSession(async (method, requestPath) => {
    if (method === "POST" && requestPath === "/clock") {
      return { status: 200, headers: {}, body: bufferOf("{}") }
    }
    if (method === "POST" && requestPath === "/widget") {
      uploads += 1
      return {
        status: 500,
        headers: {},
        body: bufferOf(JSON.stringify({
          saved: true, registered: false, id: "LF-memo-123.bin",
          message: "组件已保存，但轮播登记失败，请重试",
        })),
      }
    }
    if (method === "POST" && requestPath === "/widget/register") {
      return { status: 200, headers: {}, body: bufferOf(JSON.stringify({ registered: true })) }
    }
    return { status: 404, headers: {}, body: bufferOf("") }
  })

  const result = await session.saveWidget(new ArrayBuffer(16), "LF-memo-123.bin", () => {})
  assert.equal(uploads, 1)
  assert.equal(result.saved, true)
  assert.equal(result.registered, true)
  assert.equal(result.id, "LF-memo-123.bin")
  assert.equal(requests.filter((item) => item.path === "/widget/register").length, 1)
})

test("关闭轮播的已登记组件仍出现在小组件列表", async () => {
  let instance
  global.Page = (definition) => {
    instance = { ...definition, data: { ...definition.data } }
    instance.setData = (patch) => Object.assign(instance.data, patch)
  }
  const modulePath = require.resolve("../miniprogram/pages/widgets/index.js")
  delete require.cache[modulePath]
  require(modulePath)
  delete global.Page

  const session = {
    async widgets() {
      return {
        available: true,
        widgets: [
          { id: "LF-memo.bin", kind: "memo", exists: true, has_user_content: false, registered: false, enabled: false, carousel: false, minutes: 0 },
          { id: "LF-memo-123.bin", kind: "memo", exists: true, has_user_content: true, registered: true, enabled: false, carousel: false, minutes: 0 },
          { id: "LF-countdown-456.bin", kind: "countdown", exists: true, has_user_content: true, registered: false, enabled: false, carousel: false, minutes: 0 },
          { id: "weather.bin", kind: "weather", exists: true, has_user_content: true, registered: true, enabled: false, carousel: false, minutes: 15 },
        ],
      }
    },
    async widget(id) {
      return { kind: id.includes("countdown") ? "countdown" : "memo", title: id, body: "内容", target: 0 }
    },
    async playlist() {
      return { weather: { enabled: false, minutes: 15 } }
    },
  }
  instance.pageSession = session
  instance.listTicket = 0
  await instance.loadItems()
  const ids = instance.data.items.map((item) => item.id)
  assert.deepEqual(ids, ["weather.bin", "LF-memo-123.bin", "LF-countdown-456.bin"])
  const memo = instance.data.items.find((item) => item.id === "LF-memo-123.bin")
  assert.equal(memo.rule.enabled, false)
  const countdown = instance.data.items.find((item) => item.id === "LF-countdown-456.bin")
  assert.equal(countdown.rule, null)
})
