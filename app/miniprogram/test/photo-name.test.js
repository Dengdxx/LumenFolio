const assert = require("node:assert/strict")
const {
  frameNameError,
  isProtectedFrameName,
  normalizeFrameName,
} = require("../miniprogram/frame/protocol")
const { FrameSession } = require("../miniprogram/frame/session")

global.wx = {
  getStorageSync: () => "",
  setStorageSync: () => {},
}

assert.equal(normalizeFrameName("旅行"), "旅行.bin")
assert.equal(normalizeFrameName("天津 + 夏天🌦"), "天津 + 夏天🌦.bin")
assert.equal(normalizeFrameName("旅行.2026"), "旅行.2026.bin")
assert.equal(normalizeFrameName("a".repeat(91)), `${"a".repeat(91)}.bin`)
assert.equal(normalizeFrameName("a".repeat(92)), "")
assert.equal(normalizeFrameName("汉".repeat(30)), `${"汉".repeat(30)}.bin`)
assert.equal(normalizeFrameName("汉".repeat(31)), "")
assert.equal(normalizeFrameName("bad/name"), "")
assert.equal(normalizeFrameName("bad\\name"), "")
assert.equal(normalizeFrameName("bad:name"), "")
assert.equal(normalizeFrameName("bad*name"), "")
assert.equal(normalizeFrameName("bad?name"), "")
assert.equal(normalizeFrameName("bad\"name"), "")
assert.equal(normalizeFrameName("bad<name"), "")
assert.equal(normalizeFrameName("bad>name"), "")
assert.equal(normalizeFrameName("bad|name"), "")
assert.equal(normalizeFrameName("bad\u0001name"), "")
assert.equal(normalizeFrameName("CON"), "")
assert.equal(normalizeFrameName("com1"), "")
assert.equal(normalizeFrameName("lpt9"), "")
assert.equal(normalizeFrameName("lumenfolio-upload.tmp"), "")
assert.equal(normalizeFrameName("a\uD800b"), "")
assert.equal(normalizeFrameName(""), "")

assert.equal(isProtectedFrameName("weather.bin"), true)
assert.equal(isProtectedFrameName("WEATHER.BIN"), true)
assert.equal(isProtectedFrameName("LF-calendar.bin"), true)
assert.equal(isProtectedFrameName("LF-memo-1700000000000.bin"), true)
assert.equal(isProtectedFrameName("LF-anything.bin"), true)
assert.equal(isProtectedFrameName("lf-anything.bin"), true)
assert.equal(isProtectedFrameName("旅行.bin"), false)
assert.equal(isProtectedFrameName("Film 1.bin"), false)

assert.equal(frameNameError(""), "")
assert.equal(frameNameError("旅行"), "")
assert.equal(frameNameError("bad/name"), "请缩短名称，并去掉特殊字符")
assert.equal(frameNameError("LF-anything"), "这个名称已保留给相框组件")
assert.equal(frameNameError("weather"), "这个名称已保留给相框组件")

async function testUploadNaming() {
  const calls = []
  const session = new FrameSession({
    kind: "wifi",
    host: "192.168.1.20",
    port: 8080,
    name: "192.168.1.20",
    async request() {
      return { status: 200, body: Buffer.from("{}") }
    },
    async close() {},
  })
  session.requireStorage = () => {}
  session.transport = async () => ({
    link: session.link,
    async syncClock() {},
    async allFrameIds() { return ["Film 1.bin", "Film 9.bin"] },
    async sendFrame(frame, source, name, progress, widget, options) {
      calls.push({ source, name, widget, options })
      return "ok"
    },
  })

  await session.uploadFrame(new ArrayBuffer(0), "sd", "旅行.bin", null, { exactName: true })
  assert.equal(calls[0].source, "sd")
  assert.equal(calls[0].name, "旅行.bin")
  assert.equal(calls[0].widget, false)
  assert.equal(calls[0].options.exactName, true)
  assert.equal(calls[0].options.film, undefined)

  await session.uploadFrame(new ArrayBuffer(0), "sd", "Film 1.bin", null, { film: true, exactName: true })
  assert.equal(calls[1].name, "Film 10.bin")
  assert.equal(calls[1].options.exactName, true)
}

async function testChineseGalleryAndRename() {
  const requests = []
  const session = new FrameSession({
    kind: "wifi",
    host: "192.168.1.20",
    port: 8080,
    name: "192.168.1.20",
    async request(method, path, options) {
      requests.push({ method, path, options })
      if (path === "/frames") {
        return {
          status: 200,
          body: Buffer.from(JSON.stringify({
            available: true,
            frames: [{ id: "旅行 1.bin", name: "旅行 1.bin", enabled: true, minutes: 0 }],
            next: "旅行 1.bin",
          })),
        }
      }
      if (path === "/frames/rename") {
        return {
          status: 200,
          body: Buffer.from(JSON.stringify({
            ok: true, id: "旅行 2.bin", name: "旅行 2.bin", references: [],
          })),
        }
      }
      return { status: 200, body: Buffer.from("{}") }
    },
    async close() {},
  })
  session.requireStorage = () => {}

  const page = await session.pictures("sd", "旅行 0.bin")
  assert.equal(page.pictures[0].id, "旅行 1.bin")
  assert.equal(page.next, "旅行 1.bin")
  assert.equal(requests[0].path, "/frames")
  assert.equal(requests[0].options.query.after, "旅行 0.bin")

  const renamed = await session.renameFrame("sd", "旅行 1.bin", "旅行 2.bin")
  assert.equal(renamed.id, "旅行 2.bin")
  assert.equal(requests[1].path, "/frames/rename")
  const body = JSON.parse(Buffer.from(requests[1].options.body).toString("utf8"))
  assert.equal(body.id, "旅行 1.bin")
  assert.equal(body.name, "旅行 2.bin")
}

Promise.all([testUploadNaming(), testChineseGalleryAndRename()])
  .then(() => console.log("photo name ok"))
