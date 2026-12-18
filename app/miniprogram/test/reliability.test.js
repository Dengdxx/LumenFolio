const test = require("node:test")
const assert = require("node:assert/strict")
const { FrameSession } = require("../miniprogram/frame/session")
const workspace = require("../miniprogram/frame/workspace")

function loadPage(name) {
  let page
  global.Page = definition => { page = definition }
  require("../miniprogram/pages/" + name + "/index")
  page.setData = changes => Object.assign(page.data, changes)
  return page
}

test("恢复出厂第二次确认前切换相框，两个设备都不写入", () => {
  let writes = 0
  let confirm
  global.wx = { showModal: options => { confirm = options.success }, showToast() {} }
  const page = loadPage("firmware")
  let current = { link: { kind: "bluetooth" }, identity: "A", factoryReset() { writes++ } }
  workspace.current = () => current
  page.confirmFactoryReset()
  confirm({ confirm: true })
  current = { ...current, identity: "B" }
  confirm({ confirm: true })
  assert.equal(writes, 0)
})

function otaImage() {
  const image = new ArrayBuffer(288)
  const data = Buffer.from(image)
  data[0] = 233
  data.writeUInt32LE(0xabcd5432, 32)
  data.write("same", 48)
  data.write("LumenFolio", 80)
  data.fill(0xaa, 176, 208)
  return image
}

test("OTA 显示初始化失败时即使旧固件上报就绪也停止确认", async () => {
  const session = new FrameSession({ kind: "wifi", request: async () => ({ status: 200, body: Buffer.from("{}") }) })
  session.status = async () => ({
    update_partition: "ota_0", running_partition: "ota_0", project: "LumenFolio",
    version: "same", ready: true, image_id: "aa".repeat(32), pending_verify: true, display_state: "dead",
  })
  session.confirm = () => assert.fail("确认了显示初始化失败的固件")
  await assert.rejects(session.sendFirmware(otaImage(), () => {}), /显示初始化失败/)
})

test("OTA 同版本不同构建不得确认", async () => {
  const image = otaImage()
  const session = new FrameSession({ kind: "wifi", request: async () => ({ status: 200, body: Buffer.from("{}") }) })
  session.status = async () => ({
    update_partition: "ota_0", running_partition: "ota_0", project: "LumenFolio",
    version: "same", ready: true, image_id: "bb".repeat(32), pending_verify: true,
  })
  session.confirm = () => assert.fail("确认了不匹配的固件")
  await assert.rejects(session.sendFirmware(image, () => {}), /不一致/)
})

test("换图后清除旧预览，上一台设备分页不能回填", async () => {
  const page = loadPage("gallery")
  let finish
  const a = {
    identity: "A", refreshStorage: async () => ({ sd: {} }),
    refreshPictures: async () => ({ pictures: [{ id: "a.bin", revision: "2" }], next: "p" }),
    pictures: () => new Promise(resolve => { finish = resolve }),
  }
  let current = a
  workspace.current = () => current
  Object.assign(page.data, { selected: "a.bin", preview: "old.bmp", pictures: [{ id: "a.bin", revision: "1" }] })
  await page.refreshWifi(a, a, true)
  assert.equal(page.data.preview, "")
  const pending = page.more()
  current = { identity: "B" }
  page.data.pictures = [{ id: "b.bin" }]
  finish({ pictures: [{ id: "old.bin" }] })
  await pending
  assert.deepEqual(page.data.pictures, [{ id: "b.bin" }])
})

test("刷新使后页失效，上传完成再次淘汰并行读，空模板免等回执", async () => {
  let generation = 1
  let finish
  const session = new FrameSession({ kind: "bluetooth", request: () => new Promise(resolve => { finish = resolve }) })
  session.readPictures = async () => ({ pictures: [generation] })
  await session.pictures("sd", "p")
  generation++
  await session.refreshPictures("sd")
  assert.deepEqual((await session.pictures("sd", "p")).pictures, [2])
  const sending = session.sendFrame(new ArrayBuffer(10), "sd", "LF-calendar.bin", () => {}, true)
  await session.pictures("sd")
  generation++
  finish({ status: 202, body: Buffer.from(JSON.stringify({ id: 0, queued: false })) })
  assert.deepEqual(await sending, { queued: false })
  assert.deepEqual((await session.pictures("sd")).pictures, [3])
})
