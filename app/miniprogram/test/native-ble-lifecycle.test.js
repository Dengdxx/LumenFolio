const assert = require("node:assert/strict")
const { FrameLink, watchFrames } = require("../miniprogram/frame/link")

const SERVICE = "9FA16700-7E6B-4D75-89C4-5C79B25EAC01"
const WRITE = "9FA16701-7E6B-4D75-89C4-5C79B25EAC01"
const READ = "9FA16702-7E6B-4D75-89C4-5C79B25EAC01"
const DEVICE = "38:44:be:cf:25:8a"

function installNativeWx() {
  const calls = []
  const stateListeners = []
  const mtuListeners = []
  global.wx = {
    getSystemInfoSync: () => ({ platform: "android" }),
    openBluetoothAdapter(opts) {
      calls.push("adapter")
      setTimeout(opts.success, 0)
    },
    closeBLEConnection(opts) {
      calls.push("close")
      setTimeout(opts.success, 0)
    },
    createBLEConnection(opts) {
      calls.push("create")
      assert.equal(stateListeners.length, 0, "state listener must be attached only after setup")
      setTimeout(opts.success, 0)
    },
    getBLEDeviceServices(opts) {
      assert.equal(stateListeners.length, 0)
      setTimeout(() => opts.success({ services: [{ uuid: SERVICE }] }), 0)
    },
    getBLEDeviceCharacteristics(opts) {
      assert.equal(stateListeners.length, 0)
      setTimeout(() => opts.success({
        characteristics: [
          { uuid: WRITE, properties: { writeNoResponse: true } },
          { uuid: READ, properties: { read: true } },
        ],
      }), 0)
    },
    setBLEMTU(opts) {
      assert.equal(stateListeners.length, 0)
      setTimeout(() => opts.success({ mtu: 247 }), 0)
    },
    onBLEConnectionStateChange(callback) {
      stateListeners.push(callback)
    },
    offBLEConnectionStateChange(callback) {
      const index = stateListeners.indexOf(callback)
      if (index >= 0) stateListeners.splice(index, 1)
    },
    onBLEMTUChange(callback) {
      mtuListeners.push(callback)
    },
    offBLEMTUChange(callback) {
      const index = mtuListeners.indexOf(callback)
      if (index >= 0) mtuListeners.splice(index, 1)
    },
    onBLECharacteristicValueChange() {},
    offBLECharacteristicValueChange() {},
  }
  return { calls, stateListeners, mtuListeners }
}

async function testNativeConnectLifecycleAndGeneration() {
  const env = installNativeWx()
  const link = new FrameLink("bluetooth", { deviceId: DEVICE, name: "LumenFolio" })
  await link.ensureConnected()
  assert.equal(link.connected, true)
  assert.deepEqual(env.calls, ["adapter", "close", "create"], "fresh connection must clear a possible native handle first")
  assert.equal(env.stateListeners.length, 1)
  assert.equal(env.mtuListeners.length, 1)

  let keepaliveRequests = 0
  link.request = async (method, path) => {
    assert.equal(method, "GET")
    assert.equal(path, "/ota/status")
    keepaliveRequests += 1
    return { status: 200 }
  }
  link.lastBluetoothActivityAt = Date.now() - 9000
  assert.equal(await link.keepAliveTick(Date.now()), true)
  assert.equal(keepaliveRequests, 1)

  const oldListener = env.stateListeners[0]
  link.markDisconnected()
  assert.equal(link.connected, false)
  assert.equal(env.stateListeners.length, 0)
  assert.equal(env.mtuListeners.length, 0)

  await link.ensureConnected()
  assert.equal(env.stateListeners.length, 1)
  const currentListener = env.stateListeners[0]
  assert.notEqual(currentListener, oldListener)

  // 旧连接延迟投递的断连事件不能污染已经建立的新连接。
  oldListener({ deviceId: DEVICE, connected: false })
  assert.equal(link.connected, true)
  assert.equal(env.stateListeners.length, 1)

  currentListener({ deviceId: DEVICE, connected: false })
  assert.equal(link.connected, false)
  assert.equal(env.stateListeners.length, 0)
  await link.close()
  console.log("native BLE lifecycle and generation ok")
}

async function testStopCancelsDiscoveryBeforeItStarts() {
  let discoveries = 0
  global.wx = {
    getSystemInfoSync: () => ({ platform: "android" }),
    openBluetoothAdapter(opts) {
      setTimeout(opts.success, 20)
    },
    getConnectedBluetoothDevices(opts) {
      opts.success({ devices: [] })
    },
    onBluetoothDeviceFound() {},
    offBluetoothDeviceFound() {},
    startBluetoothDevicesDiscovery(opts) {
      discoveries += 1
      opts.success()
    },
    stopBluetoothDevicesDiscovery(opts) {
      opts.success()
    },
  }
  const watch = watchFrames(() => {})
  await watch.stop()
  await new Promise((resolve) => setTimeout(resolve, 40))
  assert.equal(discoveries, 0, "cancelled automatic discovery must not start later")
  await watch.ready
  console.log("scan cancellation ok")
}

Promise.resolve()
  .then(testNativeConnectLifecycleAndGeneration)
  .then(testStopCancelsDiscoveryBeforeItStarts)
  .then(() => console.log("native ble lifecycle ok"))
