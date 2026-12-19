const test = require("node:test")
const assert = require("node:assert/strict")
const { clearMiniProgramCaches } = require("../miniprogram/frame/local-cache")
const { FrameSession } = require("../miniprogram/frame/session")

function installWx(storage, files) {
  const removedFiles = []
  global.wx = {
    env: { USER_DATA_PATH: "/user" },
    getStorageSync: (key) => (key in storage ? storage[key] : ""),
    setStorageSync: (key, value) => { storage[key] = value },
    removeStorageSync: (key) => { delete storage[key] },
    getStorageInfoSync: () => ({ keys: Object.keys(storage) }),
    getFileSystemManager: () => ({
      readdirSync: () => files.slice(),
      unlink: ({ filePath }) => {
        removedFiles.push(filePath)
        const name = filePath.split("/").pop()
        const index = files.indexOf(name)
        if (index >= 0) files.splice(index, 1)
      },
    }),
  }
  return removedFiles
}

test("恢复出厂清空小程序全部本地缓存和预览文件", () => {
  const storage = {
    lastFrame: { identity: "aa:bb:cc:dd:ee:00" },
    "lumenfolio-frame": "192.168.1.10",
    "lumenfolio-frame-addresses": { "aa:bb:cc:dd:ee:00": "192.168.1.10" },
    "lf-gallery-v1:aa:bb:cc:dd:ee:00": { pictures: [] },
    "lf-current-v1:aa:bb:cc:dd:ee:00": { current: "old.bin" },
    "lf-uploaded-v1:aa:bb:cc:dd:ee:00": { id: "old.bin" },
    "lf-covers-v1": [{ identity: "aa:bb:cc:dd:ee:00", key: "old", path: "/user/frame-thumb-1-2.bmp" }],
    "lumenfolio-thumb-cache-v1": [{ key: "old", path: "/user/frame-thumb-1-2.bmp" }],
    "lumenfolio-sim-url": "http://127.0.0.1:8080",
  }
  const files = ["frame-thumb-1-2.bmp", "lumen-upload-3-4.bin", "keep.txt"]
  const removedFiles = installWx(storage, files)

  clearMiniProgramCaches()

  assert.deepEqual(Object.keys(storage), [])
  assert.deepEqual(removedFiles.sort(), ["/user/frame-thumb-1-2.bmp", "/user/lumen-upload-3-4.bin"])
  assert.deepEqual(files, ["keep.txt"])
})

test("连接后读到恢复出厂完成状态时也会清空旧缓存", () => {
  const storage = {
    lastFrame: { identity: "aa:bb:cc:dd:ee:00", name: "旧名称" },
    "lf-gallery-v1:aa:bb:cc:dd:ee:00": { pictures: [{ id: "old.bin" }] },
    "lf-current-v1:aa:bb:cc:dd:ee:00": { current: "old.bin" },
  }
  installWx(storage, ["frame-thumb-1-2.bmp"])
  const link = {
    kind: "bluetooth",
    deviceId: "AA:BB:CC:DD:EE:02",
    connected: true,
    onStatusHint: null,
    onConnectionChange: null,
  }
  const session = new FrameSession(link)
  session.identity = "aa:bb:cc:dd:ee:00"

  session.recordStatus({
    display_result: "factory-reset-ok",
    factory_reset_epoch: 1,
    current_frame: "old.bin",
    mounted: true,
    gallery_version: 1,
    card_id: 1,
    usb_revision: 1,
    device_name: "LumenFolio",
  })

  assert.equal(storage.lastFrame, undefined)
  assert.equal(storage["lf-gallery-v1:aa:bb:cc:dd:ee:00"], undefined)
  assert.equal(storage["lf-current-v1:aa:bb:cc:dd:ee:00"], undefined)
})

test("同一恢复出厂次数重连或重新编译不会重复清空缓存", () => {
  const storage = {
    "lumenfolio-reset-epoch-aa:bb:cc:dd:ee:00": 1,
    "lf-gallery-v1:aa:bb:cc:dd:ee:00": { pictures: [{ id: "new.bin" }] },
  }
  installWx(storage, [])
  const link = {
    kind: "bluetooth",
    deviceId: "AA:BB:CC:DD:EE:02",
    connected: true,
    onStatusHint: null,
    onConnectionChange: null,
  }
  const session = new FrameSession(link)
  session.identity = "aa:bb:cc:dd:ee:00"

  session.recordStatus({
    display_result: "factory-reset-ok",
    factory_reset_epoch: 1,
    current_frame: "new.bin",
    mounted: true,
    gallery_version: 1,
    card_id: 1,
    usb_revision: 1,
  })

  assert.deepEqual(storage["lf-gallery-v1:aa:bb:cc:dd:ee:00"], { pictures: [{ id: "new.bin" }] })
  assert.equal(storage["lumenfolio-reset-epoch-aa:bb:cc:dd:ee:00"], 1)
})
