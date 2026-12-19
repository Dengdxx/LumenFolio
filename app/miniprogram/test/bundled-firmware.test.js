const test = require("node:test")
const assert = require("node:assert/strict")
const { createHash, randomBytes } = require("node:crypto")
const { FrameSession } = require("../miniprogram/frame/session")
const { sha256 } = require("../miniprogram/frame/sha256")
const { release, updateInfo, unpack } = require("../miniprogram/frame/firmware")
const { inspectFirmware } = require("../miniprogram/frame/protocol")
const source = require("../../../main/release.json")

const target = { version: "0.3.10", build: 3010, hardware: "Board1", project: "LumenFolio", size: 2000000, imageId: "new" }
const older = { project: "LumenFolio", version: "0.3.9", hardware: "Board1", build: 3009, image_id: "old" }

test("升级提示按数字比较，兼容旧 Board1；同版本、新版本和跨硬件不推送", () => {
  const available = patch => !!updateInfo({ ...older, ...patch }, target).available
  assert.ok(available({}))
  assert.ok(available({ version: "0.3.10-dev", hardware: undefined, build: undefined }))
  for (const patch of [
    { version: "0.3.10" }, { version: "0.4.0" }, { version: "unknown" }, { project: "Other" },
    { hardware: "Board2" }, { build: 3010 }, { pending_verify: true }, { capacity: 1000 }, { image_id: "new" },
  ]) assert.equal(available(patch), false)
})

test("完整镜像 SHA-256 覆盖尾块边界", () => {
  for (const length of [0, 1, 55, 56, 63, 64, 65, 120, 128]) {
    const input = Uint8Array.from(randomBytes(length))
    assert.equal(sha256(input.buffer), createHash("sha256").update(input).digest("hex"))
  }
})

function bundledImage() {
  global.wx = { base64ToArrayBuffer: text => Uint8Array.from(Buffer.from(text, "base64")).buffer }
  return unpack(require("../miniprogram/ota-a/image"), require("../miniprogram/ota-b/image"))
}

test("内置分包解压结果匹配完整摘要、发布清单和项目镜像头", () => {
  const image = bundledImage()
  for (const key of Object.keys(source)) assert.deepEqual(release[key], source[key])
  assert.equal(inspectFirmware(image).imageId, release.imageId)
  assert.equal(inspectFirmware(image).version, release.version)
  assert.equal(createHash("sha256").update(new Uint8Array(image)).digest("hex"), release.sha256)
  assert.throws(() => unpack(require("../miniprogram/ota-b/image"), require("../miniprogram/ota-a/image")))
})

test("升级前重新读取状态，电量保护、刷屏、换板和已升级都阻止上传", async () => {
  const image = bundledImage()
  let uploads = 0
  const session = new FrameSession({ kind: "wifi", request: async () => { uploads++ } })
  for (const patch of [{ power_mode: "protect", charge: "idle" }, { display_state: "busy" },
    { hardware: "other" }, { version: release.version }, { usb_state: "connected" }]) {
    session.status = async () => ({ project: release.project, version: "0.0.1", hardware: release.hardware, ...patch })
    await assert.rejects(session.sendFirmware(image, () => {}, release))
  }
  assert.equal(uploads, 0)
})

test("上传回执丢失后只核对目标分区，不重发镜像", async () => {
  let uploads = 0
  const session = new FrameSession({ kind: "wifi", request: async () => {
    uploads++
    throw new Error("response lost")
  } })
  session.status = async () => uploads ? {
    ...release, image_id: release.imageId, running_partition: "ota_0", ready: true, phase: "idle",
  } : {
    project: release.project, hardware: release.hardware, version: "0.0.1", update_partition: "ota_0",
  }
  assert.equal(await session.sendFirmware(bundledImage(), () => {}, release), release.version)
  assert.equal(uploads, 1)
})
