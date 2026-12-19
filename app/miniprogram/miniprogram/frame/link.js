/**
 * 一台相框的一次会话。Wi-Fi 和蓝牙都到达同一套 HTTP 接口。
 *
 * 蓝牙把一次 HTTP 请求拆成带响应的 GATT 写：1 打开、2 传数据、3 关闭。
 * 相框的读写特征都要求加密。系统是否完成 Just Works 配对由手机决定，
 * 这里不另造配对流程；连接失败时把原因交回页面。
 */

const { binaryHeaders, decodeHttp, decodeText, isComplete, requestPath } = require("./http")

const SERVICE = "9FA16700-7E6B-4D75-89C4-5C79B25EAC01"
const WRITE = "9FA16701-7E6B-4D75-89C4-5C79B25EAC01"
const READ = "9FA16702-7E6B-4D75-89C4-5C79B25EAC01"
const STATUS = "9FA16703-7E6B-4D75-89C4-5C79B25EAC01"
const GAP_SERVICE = "00001800-0000-1000-8000-00805F9B34FB"
const GAP_NAME = "00002A00-0000-1000-8000-00805F9B34FB"
const OPEN = 1
const DATA = 2
const CLOSE = 3
const BURST_DATA = 4
const BURST_COMMIT = 5
const BURST_WINDOW = 8
const BURST_CAP = 16384
const WAIT = 0
const BYTES = 1
const END = 2
const SOCKET_ERROR = 3
const ADAPTER_TIMEOUT = 5000
const CONNECT_TIMEOUT = 15000
const DISCOVERY_TIMEOUT = 8000
const MTU_TIMEOUT = 3000
const BLE_KEEPALIVE_TICK_MS = 3000
const BLE_KEEPALIVE_IDLE_MS = 8000

function isDevtools() {
  try {
    return typeof wx !== "undefined" && Boolean(wx.getSystemInfoSync) &&
      wx.getSystemInfoSync().platform === "devtools"
  } catch {
    return false
  }
}

// 只有显式指定测试服务时才使用离线仿真。
function simBaseUrl() {
  return String(wx.getStorageSync && wx.getStorageSync("lumenfolio-sim-url") || "").replace(/\/+$/, "")
}

async function gattRequest(action, session = "", body, timeout = 38000, signal = null) {
  const result = await wifiRequest("POST", `http://127.0.0.1:17863/${action}`, {
    headers: { "X-Lumen-Gatt": "1", "X-Lumen-Session": session }, body, timeout, signal,
  }).catch((error) => {
    if (signal && signal.aborted) throw cancelError("已取消请求")
    const msg = String((error && error.message) || "")
    if (/timeout/i.test(msg)) {
      throw new Error(action === "read" ? "相框没有在时限内返回完整数据" : "蓝牙操作超时，请检查配对窗口")
    }
    throw new Error("蓝牙桥无响应，请检查电脑上的 frame-ble.py")
  })
  if (result.status !== 200) throw new Error(JSON.parse(decodeText(result.body)).error || "蓝牙桥请求失败")
  return action === "read" ? new Uint8Array(result.body) : JSON.parse(decodeText(result.body))
}

function bluetoothIdFromBaseMac(mac) {
  const parts = String(mac || "").trim().toLowerCase().split(":")
  if (parts.length !== 6) throw new Error("相框标识无效")
  const last = Number.parseInt(parts[5], 16)
  if (!Number.isFinite(last) || last > 253) throw new Error("相框标识无效")
  parts[5] = (last + 2).toString(16).padStart(2, "0")
  return parts.join(":")
}

async function openBluetoothCentral() {
  try {
    await withTimeout(
      promisify("openBluetoothAdapter", { mode: "central" }),
      ADAPTER_TIMEOUT,
      "打开手机蓝牙超时",
    )
  } catch (error) {
    const msg = String((error && (error.errMsg || error.message)) || "")
    if (!/already opened/i.test(msg)) throw error
  }
}

function promisify(method, options) {
  return new Promise((resolve, reject) => {
    wx[method]({
      ...options,
      success: resolve,
      fail: (error) => reject(Object.assign(new Error(error.errMsg || "蓝牙操作失败"), error)),
    })
  })
}

function withTimeout(promise, ms, message) {
  let timer = null
  const timeout = new Promise((resolve, reject) => {
    timer = setTimeout(() => reject(new Error(message)), ms)
  })
  return Promise.race([promise, timeout]).then(
    (value) => {
      clearTimeout(timer)
      return value
    },
    (error) => {
      clearTimeout(timer)
      throw error
    },
  )
}

function cancelError(message = "已取消上传") {
  const error = new Error(message)
  error.cancelled = true
  return error
}

function delay(ms) {
  return new Promise((resolve) => setTimeout(resolve, ms))
}

/** 同一条 GATT 链路同时只跑一个请求，和相框一次只收一个连接一致。 */
class Mutex {
  constructor() {
    this.tail = Promise.resolve()
    this.pending = 0
  }

  run(action) {
    this.pending += 1
    const run = this.tail.then(action, action)
    this.tail = run.then(
      () => { this.pending -= 1 },
      () => { this.pending -= 1 },
    )
    return run
  }
}

/**
 * Windows 蓝牙桥的会话登记表。
 *
 * 桥只有一条通道，同一时刻只能有一个会话。两个 FrameSession 指向同一台相框时，
 * 第二个会发一次 /connect 把第一个的会话顶掉，导致在途请求失败。
 *
 * 这里按设备登记会话：同一台设备复用同一个会话并计数，
 * 换设备时先释放旧会话，避免两个设备的请求串到同一条通道上。
 */
const bridgeSlots = new Map()
/** 按设备串行化请求：同一台相框的读写必须排队，否则共用会话时报文会交错。 */
const bridgeDeviceQueues = new Map()
/** 建连与释放的全局锁，避免两个设备同时抢通道。 */
const bridgeSlotLock = new Mutex()

function bridgeDeviceQueue(deviceId) {
  const key = String(deviceId || "")
  let queue = bridgeDeviceQueues.get(key)
  if (!queue) {
    queue = new Mutex()
    bridgeDeviceQueues.set(key, queue)
  }
  return queue
}

/** 释放某个设备上的一个使用者；没有使用者了才真正关闭会话。 */
async function releaseBridgeSlot(deviceId, session, link) {
  const slot = bridgeSlots.get(String(deviceId || ""))
  if (!slot || slot.session !== session) return
  if (link) slot.links.delete(link)
  if (slot.links.size > 0) return
  clearTimeout(slot.timer)
  bridgeSlots.delete(String(deviceId || ""))
  await gattRequest("close", session).catch(() => {})
}

// Windows 桥不转发微信原生的断连事件。每台设备仅监视一次，迟到的结果不能关闭新会话。
function watchBridgeSlot(key, slot) {
  slot.timer = setTimeout(async () => {
    if (bridgeSlots.get(key) !== slot) return
    const state = await gattRequest("connected", slot.session, undefined, 1800).catch(() => null)
    if (bridgeSlots.get(key) !== slot) return
    slot.misses = state ? 0 : slot.misses + 1
    if (state?.connected === false || slot.misses >= 2) {
      bridgeSlots.delete(key)
      for (const link of slot.links) link.markDisconnected()
      return
    }
    watchBridgeSlot(key, slot)
  }, 1000)
}

/**
 * 取得该设备的桥会话；必要时建一次。
 *
 * 同一台设备已有活跃会话时直接复用，不会再发 /connect；
 * 通道被别的设备占用时先释放旧的，保证不会出现两个设备共用一条通道。
 *
 * @param {string} deviceId
 * @returns {Promise<{session: string, mtu: number}>}
 */
async function acquireBridgeSlot(deviceId) {
  const key = String(deviceId || "")
  const existing = bridgeSlots.get(key)
  if (existing && existing.session) {
    return { session: existing.session, mtu: existing.mtu, statusNotify: existing.statusNotify }
  }
  return bridgeSlotLock.run(async () => {
    const again = bridgeSlots.get(key)
    if (again && again.session) {
      return { session: again.session, mtu: again.mtu, statusNotify: again.statusNotify }
    }
    // 通道只有一条：别的设备还在用时先释放它，避免请求串线。
    for (const [otherKey, slot] of [...bridgeSlots.entries()]) {
      if (otherKey === key || !slot.session) continue
      clearTimeout(slot.timer)
      bridgeSlots.delete(otherKey)
      for (const link of slot.links) link.markDisconnected()
      await gattRequest("close", slot.session).catch(() => {})
    }
    const info = await gattRequest("connect", "", textBytes(deviceId))
    const slot = { session: info.session, mtu: info.mtu, statusNotify: info.statusNotify, links: new Set(), misses: 0 }
    bridgeSlots.set(key, slot)
    if (info.canCheckConnection) watchBridgeSlot(key, slot)
    return { session: info.session, mtu: info.mtu, statusNotify: info.statusNotify }
  })
}

class FrameLink {
  /**
   * @param {"wifi"|"bluetooth"} kind
   * @param {{host?: string, port?: number, name?: string, deviceId?: string}} target
   */
  constructor(kind, target) {
    this.kind = kind
    this.host = target.host || ""
    this.port = target.port || 8080
    this.name = target.name || this.host
    this.deviceId = target.deviceId || ""
    this.serviceId = ""
    this.writeId = ""
    this.readId = ""
    this.maxWrite = 20
    this.canBurst = false
    this.connected = kind === "wifi"
    this.queue = new Mutex()
    /** 已到达但还没被读取消费的特征值，保持到达顺序。 */
    this.received = []
    /** 正在等下一次读取的 resolver；同一时刻最多一个。 */
    this.waiter = null
    /** onBLECharacteristicValueChange 的回调，非空表示监听已注册。 */
    this.onValue = null
    /** onBLEConnectionStateChange 的回调。 */
    this.onState = null
    this.onMtu = null
    this.onConnectionChange = null
    this.lastReadState = -1
    this.readCount = 0
    this.lastBluetoothActivityAt = 0
    this.keepaliveTimer = null
    this.keepalivePending = null
    this.connectionGeneration = 0
    this.closed = false
  }

  markDisconnected(generation) {
    if (generation !== undefined && generation !== this.connectionGeneration) return false
    this.connectionGeneration += 1
    this.stopKeepalive()
    this.detachConnectionListener()
    this.detachMtuListener()
    // 删除失效的共享会话后再通知页面，避免重连取到同一个失效编号。
    const key = String(this.deviceId || "")
    const slot = this.bridgeSession && bridgeSlots.get(key)
    if (slot && slot.session === this.bridgeSession) {
      clearTimeout(slot.timer)
      bridgeSlots.delete(key)
      for (const link of slot.links) {
        if (link !== this && link.bridgeSession === slot.session) link.markDisconnected()
      }
    }
    const changed = this.connected || Boolean(this.bridgeSession)
    this.connected = false
    this.bridgeSession = ""
    if (changed && this.onConnectionChange) this.onConnectionChange(false)
    return changed
  }

  base() {
    return `http://${this.host}:${this.port}`
  }

  async close() {
    this.closed = true
    this.connectionGeneration += 1
    this.stopReader()
    this.stopKeepalive()
    if (this.kind !== "bluetooth" || !this.deviceId) return
    if (isDevtools()) {
      const session = this.bridgeSession
      if (session) await releaseBridgeSlot(this.deviceId, session, this)
      this.bridgeSession = ""
      this.connected = false
      return
    }
    await promisify("closeBLEConnection", { deviceId: this.deviceId }).catch(() => {})
    this.connected = false
  }

  attachConnectionListener(generation = this.connectionGeneration) {
    if (this.onState || !wx.onBLEConnectionStateChange) return
    this.onState = (result) => {
      if (result.deviceId !== this.deviceId || result.connected) return
      if (generation !== this.connectionGeneration) return
      this.markDisconnected(generation)
    }
    wx.onBLEConnectionStateChange(this.onState)
  }

  detachConnectionListener() {
    if (this.onState && wx.offBLEConnectionStateChange) wx.offBLEConnectionStateChange(this.onState)
    this.onState = null
  }

  detachMtuListener() {
    if (this.onMtu && wx.offBLEMTUChange) wx.offBLEMTUChange(this.onMtu)
    this.onMtu = null
  }

  stopKeepalive() {
    if (this.keepaliveTimer) clearInterval(this.keepaliveTimer)
    this.keepaliveTimer = null
  }

  startKeepalive() {
    this.stopKeepalive()
    if (this.kind !== "bluetooth" || !this.deviceId || isDevtools()) return
    this.lastBluetoothActivityAt = Date.now()
    const generation = this.connectionGeneration
    const timer = setInterval(() => {
      if (generation !== this.connectionGeneration) {
        this.stopKeepalive()
        return
      }
      this.keepAliveTick().catch(() => {})
    }, BLE_KEEPALIVE_TICK_MS)
    if (timer && typeof timer.unref === "function") timer.unref()
    this.keepaliveTimer = timer
  }

  /**
   * 手机侧 BLE 监督超时约 30 秒。页面在做 Wi-Fi 预览、传输或暂停状态轮询时，
   * 传输层仍需独立发送最小业务心跳，避免链路在“小程序还开着”时被系统回收。
   */
  async keepAliveTick(now = Date.now()) {
    if (this.closed || !this.connected || this.kind !== "bluetooth" || !this.deviceId || isDevtools()) {
      return false
    }
    if (this.keepalivePending || (this.queue && this.queue.pending > 0)) return false
    if (now - this.lastBluetoothActivityAt < BLE_KEEPALIVE_IDLE_MS) return false
    this.lastBluetoothActivityAt = now
    this.keepalivePending = this.request("GET", "/ota/status", { timeout: 8000 })
    try {
      await this.keepalivePending
      return true
    } catch {
      return false
    } finally {
      this.keepalivePending = null
      this.lastBluetoothActivityAt = Date.now()
    }
  }

  /**
   * @param {"GET"|"POST"|"DELETE"} method
   * @param {string} path
   * @param {{query?: Record<string, string>, body?: ArrayBuffer, headers?: Record<string, string>, timeout?: number}} [options]
   */
  request(method, path, options = {}) {
    const query = Object.entries(options.query || {})
      .filter(([, value]) => value !== undefined && value !== "")
      .map(([key, value]) => `${encodeURIComponent(key)}=${encodeURIComponent(value)}`)
      .join("&")
    const url = `${this.base()}${path}${query ? `?${query}` : ""}`
    if (this.kind === "wifi") return wifiRequest(method, url, options)
    // 开发工具的蓝牙桥按设备串行：多个 FrameSession 指向同一台相框时，
    // 共用一条队列，读写才不会交错。
    const queue = isDevtools() ? bridgeDeviceQueue(this.deviceId) : this.queue
    return queue.run(() => this.bluetoothRequest(method, url, options))
  }

  /**
   * 向 Windows 蓝牙桥建一次会话。
   *
   * 桥只保留一个会话，所以同一台设备的并发建连共用同一个 in-flight promise，
   * 不同 FrameSession 也复用同一个桥会话，不会互相顶掉。
   *
   * @returns {Promise<{session: string, mtu: number}>}
   */
  bridgeConnect() {
    if (!this.connectPending) {
      const task = acquireBridgeSlot(this.deviceId).then((info) => {
        this.bridgeSession = info.session
        const slot = bridgeSlots.get(String(this.deviceId || ""))
        if (slot) slot.links.add(this)
        return info
      }).finally(() => {
        if (this.connectPending === task) this.connectPending = null
      })
      this.connectPending = task
    }
    return this.connectPending
  }

  /**
   * Wi-Fi 上传文件时使用 uploadFile，微信只在这个接口提供真实字节进度。
   * @param {string} path
   * @param {string} filePath
   * @param {{query?: Record<string, string>, headers?: Record<string, string>, expectedBytes?: number, timeout?: number, onUpload?: (sent: number, total: number) => void}} [options]
   */
  upload(path, filePath, options = {}) {
    if (this.kind !== "wifi") return Promise.reject(new Error("只有 Wi-Fi 上传支持文件进度"))
    const query = Object.entries(options.query || {})
      .filter(([, value]) => value !== undefined && value !== "")
      .map(([key, value]) => `${encodeURIComponent(key)}=${encodeURIComponent(value)}`)
      .join("&")
    return wifiUpload(`${this.base()}${path}${query ? `?${query}` : ""}`, filePath, options)
  }

  /** 本地桥长轮询只等通知，不持有 GATT 请求锁。旧桥继续用定时状态读取。 */
  async watchBridge(session) {
    this.statusNotify = true
    while (!this.closed && this.bridgeSession === session) {
      try {
        const event = await gattRequest("events", session, undefined, 25000)
        if (event.changed && this.bridgeSession === session && this.onStatusHint) this.onStatusHint()
      } catch {
        if (this.bridgeSession === session) this.statusNotify = false
        break
      }
    }
  }

  async ensureConnected() {
    if (this.closed) throw new Error("蓝牙会话已关闭")
    if (this.connected && (this.writeId || isDevtools())) return
    if (isDevtools()) {
      if (!simBaseUrl()) {
        const info = await this.bridgeConnect()
        if (this.closed) {
          await releaseBridgeSlot(this.deviceId, info.session, this)
          throw new Error("蓝牙会话已关闭")
        }
        if (!this.name) this.name = "相框 (Windows BLE)"
        this.maxWrite = Math.min(512, info.mtu - 3)
        this.canBurst = true
        this.bridgeSession = info.session
        this.connected = true
        if (info.statusNotify) this.watchBridge(info.session)
        if (this.onConnectionChange) this.onConnectionChange(true)
        return
      }
      await wifiRequest("GET", `${simBaseUrl()}/ota/status`, { timeout: 2500 }).catch(() => {
        throw new Error("未检测到本地仿真服务，请先运行 node app/miniprogram/scripts/frame-sim.js")
      })
      this.connected = true
      return
    }
    console.log("[ble] open adapter")
    await openBluetoothCentral()
    if (this.closed) throw new Error("蓝牙会话已关闭")
    const generation = (this.connectionGeneration += 1)
    // 首次进入小程序、旧页面已销毁或上次连接在半途失败时，手机系统可能仍保留
    // 一条旧 BLE 链路。先清掉残留句柄，也避免旧连接的延迟断连事件命中新链路。
    this.stopKeepalive()
    this.detachConnectionListener()
    this.detachMtuListener()
    this.connected = false
    this.writeId = ""
    this.readId = ""
    this.serviceId = ""
    try {
      const closedStale = await promisify("closeBLEConnection", { deviceId: this.deviceId })
        .then(() => true, () => false)
      if (closedStale) await delay(80)
      console.log("[ble] connect", this.deviceId)
      await withTimeout(
        promisify("createBLEConnection", { deviceId: this.deviceId, timeout: CONNECT_TIMEOUT }),
        CONNECT_TIMEOUT,
        "连接相框超时，请忽略手机里的旧设备后重试",
      )
      console.log("[ble] discovering services")
      const services = await withTimeout(
        promisify("getBLEDeviceServices", { deviceId: this.deviceId }),
        DISCOVERY_TIMEOUT,
        "读取蓝牙服务超时",
      )
      // 扫描响应可能没带名字；连接后从 GAP 设备名特征补一次，避免界面只剩通用“相框”。
      if (!this.name || this.name === "相框" || this.name === "未命名相框") {
        try {
          const gap = (services.services || []).find((item) => item.uuid.toUpperCase() === GAP_SERVICE)
          if (gap) {
            const gapChars = await withTimeout(
              promisify("getBLEDeviceCharacteristics", { deviceId: this.deviceId, serviceId: gap.uuid }),
              DISCOVERY_TIMEOUT,
              "读取蓝牙设备名超时",
            )
            const nameChar = (gapChars.characteristics || []).find((item) => item.uuid.toUpperCase() === GAP_NAME)
            if (nameChar) {
              const result = await withTimeout(
                promisify("readBLECharacteristicValue", {
                  deviceId: this.deviceId,
                  serviceId: gap.uuid,
                  characteristicId: nameChar.uuid,
                }),
                DISCOVERY_TIMEOUT,
                "读取蓝牙设备名超时",
              )
              const name = decodeText(result && result.value).trim()
              if (name) this.name = name
            }
          }
        } catch {}
      }
      const service = (services.services || []).find((item) => item.uuid.toUpperCase() === SERVICE)
      if (!service) throw new Error("这台设备没有相框服务")
      this.serviceId = service.uuid
      const found = await withTimeout(
        promisify("getBLEDeviceCharacteristics", {
          deviceId: this.deviceId,
          serviceId: this.serviceId,
        }),
        DISCOVERY_TIMEOUT,
        "读取蓝牙特征超时",
      )
      const characteristic = (id) => (found.characteristics || []).find((item) => item.uuid.toUpperCase() === id)
      const write = characteristic(WRITE)
      const read = characteristic(READ)
      if (!write || !read) throw new Error("相框的蓝牙通道不完整")
      this.writeId = write.uuid
      this.readId = read.uuid
      this.canBurst = Boolean(write.properties && write.properties.writeNoResponse)
      console.log("[ble] channel", this.writeId, this.readId, "burst=", this.canBurst)
      const platform = wx.getSystemInfoSync ? wx.getSystemInfoSync().platform : ""
      if (wx.onBLEMTUChange && !this.onMtu) {
        this.onMtu = (res) => {
          if (generation === this.connectionGeneration && res && res.deviceId === this.deviceId && res.MTU > 23) {
            this.maxWrite = Math.min(512, res.MTU - 3)
          }
        }
        wx.onBLEMTUChange(this.onMtu)
      }
      if (wx.setBLEMTU && platform !== "ios") {
        let negotiated = await withTimeout(
          promisify("setBLEMTU", { deviceId: this.deviceId, mtu: 512 }),
          MTU_TIMEOUT,
          "协商蓝牙 MTU 超时",
        ).catch(() => null)
        if (!negotiated || !(negotiated.mtu > 23)) {
          negotiated = await withTimeout(
            promisify("setBLEMTU", { deviceId: this.deviceId, mtu: 247 }),
            MTU_TIMEOUT,
            "协商蓝牙 MTU 超时",
          ).catch(() => null)
        }
        const mtu = negotiated && negotiated.mtu
        if (mtu > 23) this.maxWrite = Math.min(512, mtu - 3)
        console.log("[ble] mtu", mtu || 23)
      } else if (wx.getBLEMTU) {
        const info = await withTimeout(
          promisify("getBLEMTU", { deviceId: this.deviceId, writeType: "write" }),
          MTU_TIMEOUT,
          "读取蓝牙 MTU 超时",
        ).catch(() => null)
        const mtu = info && info.mtu
        if (mtu > 23) this.maxWrite = Math.min(512, mtu - 3)
        console.log("[ble] ios mtu", mtu || 23)
      }
      if (this.closed || generation !== this.connectionGeneration) throw new Error("蓝牙会话已关闭")
      const status = characteristic(STATUS)
      this.statusNotify = false
      if (status && status.properties?.notify && wx.notifyBLECharacteristicValueChange) {
        this.startReader()
        this.statusNotify = await withTimeout(promisify("notifyBLECharacteristicValueChange", {
          deviceId: this.deviceId, serviceId: this.serviceId, characteristicId: status.uuid, state: true,
        }), 1800, "订阅状态超时").then(() => true, () => false)
      }
      if (this.closed || generation !== this.connectionGeneration) throw new Error("蓝牙会话已关闭")
      this.attachConnectionListener(generation)
      this.connected = true
      this.lastBluetoothActivityAt = Date.now()
      this.startKeepalive()
      if (this.onConnectionChange) this.onConnectionChange(true)
      console.log("[ble] ready")
    } catch (error) {
      this.stopKeepalive()
      this.detachConnectionListener()
      this.detachMtuListener()
      this.connected = false
      this.writeId = ""
      this.readId = ""
      this.serviceId = ""
      await promisify("closeBLEConnection", { deviceId: this.deviceId }).catch(() => {})
      throw error
    }
  }

  async bluetoothRequest(method, url, options) {
    if (options.signal && options.signal.aborted) throw cancelError()
    await this.ensureConnected()
    this.lastBluetoothActivityAt = Date.now()
    if (options.signal && options.signal.aborted) throw cancelError()
    if (isDevtools() && !this.bridgeSession) {
      return wifiRequest(method, `${simBaseUrl()}${requestPath(url)}`, options)
    }
    // 取消必须能真正掐断底层读取：否则取消预取后，旧的请求还会把相框的读取队列占住。
    const signal = options.signal
    if (signal) {
      const previousCancel = signal.cancel
      const cancel = () => {
        this.cancelRead()
        if (typeof previousCancel === "function") previousCancel()
      }
      signal.cancel = cancel
      this.cancelSignal = cancel
    }
    // 请求串行执行，开始前还留在队列里的值只可能属于上一次已中断的读取。
    this.received.length = 0
    const body = options.body || new ArrayBuffer(0)
    const header = binaryHeaders({ Host: `${this.host}:${this.port}`, Connection: "close", ...(options.headers || {}) }, body)
    if (body.byteLength) header["Content-Length"] = String(body.byteLength)
    const head = `${method} ${requestPath(url)} HTTP/1.1\r\n${
      Object.entries(header).map(([key, value]) => `${key}: ${value}`).join("\r\n")
    }\r\n\r\n`
    const payload = join(textBytes(head), body)
    console.log("[ble] request", method, requestPath(url).split("?")[0], payload.byteLength)
    await this.write([OPEN])
    try {
      await this.writePayload(payload, options.onUpload, options.signal)
      const response = await this.readResponse(options.timeout || 20000, options.signal)
      await this.write([CLOSE]).catch(() => { this.markDisconnected() })
      console.log("[ble] response", response.status)
      return response
    } catch (error) {
      if (this.connected) {
        await this.write([CLOSE]).catch(() => { this.markDisconnected() })
      }
      if (error && /蓝牙通道中断/.test(error.message || "")) this.markDisconnected()
      throw error
    } finally {
      this.lastBluetoothActivityAt = Date.now()
      if (signal && signal.cancel === this.cancelSignal) {
        signal.cancel = null
        this.cancelSignal = null
      }
    }
  }

  /**
   * 结束当前一次读取。
   *
   * 微信没有可中断的 GATT 读，只能让等待者立即以取消失败收场；
   * 已经发到相框的字节无法撤回，但客户端不再等待，也不会再触发后续回调。
   */
  cancelRead() {
    const waiter = this.waiter
    this.waiter = null
    if (waiter) waiter(null, cancelError())
  }

  /** 小包直接走可靠 ATT Write；大载荷启用分窗 writeNoResponse + 长度核对确认，掉包时单窗回退重传。 */
  async writePayload(payload, onUpload, signal) {
    const chunk = Math.max(1, this.maxWrite - 1)
    let lastProgress = 0
    const checkCancelled = () => {
      if (signal && signal.aborted) throw cancelError()
    }
    const report = (sent) => {
      if (onUpload && (sent === payload.byteLength || Date.now() - lastProgress >= 500)) {
        lastProgress = Date.now()
        onUpload(sent, payload.byteLength)
      }
    }
    const writeReliableRange = async (start, end) => {
      for (let offset = start; offset < end; offset += chunk) {
        checkCancelled()
        const size = Math.min(chunk, end - offset)
        await this.write([DATA, ...new Uint8Array(payload, offset, size)])
        report(offset + size)
      }
    }
    if (!this.canBurst || payload.byteLength <= chunk * 2) {
      await writeReliableRange(0, payload.byteLength)
      return
    }

    const burstChunk = Math.max(1, this.maxWrite - 2)
    let burstFailures = 0
    let offset = 0
    while (offset < payload.byteLength) {
      checkCancelled()
      if (!this.canBurst) {
        await writeReliableRange(offset, payload.byteLength)
        return
      }
      const windowLimit = Math.min(BURST_WINDOW * burstChunk, BURST_CAP)
      const windowBytes = Math.min(payload.byteLength - offset, windowLimit)
      const count = Math.ceil(windowBytes / burstChunk)
      try {
        for (let seq = 0; seq < count; seq += 1) {
          checkCancelled()
          const partOffset = offset + seq * burstChunk
          const partSize = Math.min(burstChunk, offset + windowBytes - partOffset)
          const pkt = new Uint8Array(partSize + 2)
          pkt[0] = BURST_DATA
          pkt[1] = seq
          pkt.set(new Uint8Array(payload, partOffset, partSize), 2)
          await this.writeRaw(pkt, "writeNoResponse", false)
        }
        checkCancelled()
        await this.writeRaw(
          [BURST_COMMIT, count, windowBytes & 0xff, (windowBytes >> 8) & 0xff],
          "write",
          false,
        )
        burstFailures = 0
        offset += windowBytes
        report(offset)
      } catch (error) {
        if ((error && error.cancelled) || !this.connected || this.closed) throw error
        burstFailures += 1
        await this.write([BURST_COMMIT, 0, 0, 0])
        await writeReliableRange(offset, offset + windowBytes)
        offset += windowBytes
        if (burstFailures >= 2) this.canBurst = false
      }
    }
  }

  writeRaw(bytes, writeType = "write", dropOnError = true) {
    const buffer = bytes instanceof Uint8Array
      ? (bytes.byteOffset === 0 && bytes.byteLength === bytes.buffer.byteLength ? bytes.buffer : bytes.slice().buffer)
      : Uint8Array.from(bytes).buffer
    if (this.bridgeSession) {
      return gattRequest("write", this.bridgeSession, buffer).then((info) => {
        if (info.mtu >= 23) this.maxWrite = Math.min(512, info.mtu - 3)
      }).catch((error) => {
        if (dropOnError) this.markDisconnected()
        throw error
      })
    }
    return withTimeout(
      promisify("writeBLECharacteristicValue", {
        deviceId: this.deviceId,
        serviceId: this.serviceId,
        characteristicId: this.writeId,
        value: buffer,
        writeType,
      }),
      15000,
      "蓝牙写入超时，请靠近相框后重试",
    ).catch((error) => {
      if (dropOnError) {
        this.markDisconnected()
        promisify("closeBLEConnection", { deviceId: this.deviceId }).catch(() => {})
      }
      throw error
    })
  }

  write(bytes) {
    return this.writeRaw(bytes, "write", true)
  }

  async readResponse(timeout, signal = null) {
    const deadline = Date.now() + timeout
    const chunks = []
    while (Date.now() < deadline) {
      if (signal && signal.aborted) throw cancelError("已取消请求")
      const value = await this.readPacket(deadline - Date.now(), signal)
      if (!value) throw new Error("相框没有在时限内返回完整数据")
      const state = value[0]
      this.readCount += 1
      if (state !== this.lastReadState || this.readCount <= 3) {
        console.log("[ble] read", this.readCount, "state", state, "len", value.byteLength)
        this.lastReadState = state
      }
      if (state === BYTES) {
        chunks.push(value.subarray(1))
        const buffer = join(...chunks)
        if (isComplete(buffer)) return decodeHttp(buffer)
      } else if (state === WAIT) await delay(20)
      else if (state === END) return decodeHttp(join(...chunks))
      else if (state === SOCKET_ERROR) throw new Error("相框的本地服务没有响应")
      else throw new Error("相框的蓝牙通道中断")
    }
    throw new Error("相框没有在时限内返回完整数据")
  }

  /**
   * 读一次特征。微信把内容交给 onBLECharacteristicValueChange，
   * 读接口的成功回调只表示这一轮结束，值仍从事件回调交付。
   * @returns {Promise<Uint8Array|null>}
   */
  readPacket(waitMs, signal = null) {
    if (this.closed) return Promise.reject(new Error("相框连接已关闭"))
    if (this.bridgeSession) {
      return gattRequest("read", this.bridgeSession, undefined, waitMs, signal).catch((error) => {
        if (/蓝牙连接已断开|蓝牙桥无响应|unreachable|could not read characteristic/i.test((error && error.message) || "")) {
          this.markDisconnected()
        }
        throw error
      })
    }
    if (this.received.length) return Promise.resolve(this.received.shift())
    this.startReader()
    return new Promise((resolve, reject) => {
      let settled = false
      const finish = (value, error) => {
        if (settled) return
        settled = true
        clearTimeout(timer)
        if (this.waiter === finish) this.waiter = null
        if (error) reject(error)
        else resolve(value)
      }
      const timer = setTimeout(() => finish(null), Math.max(1, waitMs))
      this.waiter = finish
      promisify("readBLECharacteristicValue", {
        deviceId: this.deviceId,
        serviceId: this.serviceId,
        characteristicId: this.readId,
      }).catch((error) => finish(null, error))
    })
  }

  /** 一次会话只注册一次读取事件；回调把值直接交给等待者，没有等待者就排队。 */
  startReader() {
    if (this.onValue) return
    this.onValue = (result) => {
      if (result.deviceId && !sameId(result.deviceId, this.deviceId)) return
      if (sameId(result.characteristicId, STATUS)) {
        if (this.onStatusHint) this.onStatusHint()
        return
      }
      if (!sameId(result.characteristicId, this.readId) || !result.value || !result.value.byteLength) return
      const value = new Uint8Array(result.value)
      const waiter = this.waiter
      if (waiter) {
        this.waiter = null
        waiter(value)
      } else {
        this.received.push(value)
      }
    }
    wx.onBLECharacteristicValueChange(this.onValue)
  }

  stopReader() {
    this.stopKeepalive()
    if (this.onValue && wx.offBLECharacteristicValueChange) wx.offBLECharacteristicValueChange(this.onValue)
    this.onValue = null
    this.detachConnectionListener()
    this.detachMtuListener()
    this.received.length = 0
    const waiter = this.waiter
    this.waiter = null
    if (waiter) waiter(null)
  }
}

function wifiRequest(method, url, options) {
  const signal = options.signal
  if (signal && signal.aborted) return Promise.reject(cancelError("已取消请求"))
  return new Promise((resolve, reject) => {
    const task = wx.request({
      url,
      method,
      data: options.body,
      header: binaryHeaders(options.headers, options.body),
      responseType: "arraybuffer",
      timeout: options.timeout || 20000,
      enableHttp2: false,
      success: (result) => resolve({
        status: result.statusCode,
        headers: result.header || {},
        body: result.data instanceof ArrayBuffer ? result.data : textBytes(JSON.stringify(result.data || "")),
      }),
      fail: (error) => reject(signal && signal.aborted ? cancelError("已取消请求") : new Error(error.errMsg || "无法连接相框")),
      complete: () => { if (signal && signal.cancel === cancel) signal.cancel = null },
    })
    // 只覆盖属于自己的取消钩子，避免抹掉上层（蓝牙传输）已经装好的取消逻辑。
    const cancel = task && task.abort ? () => task.abort() : null
    if (signal && cancel) signal.cancel = cancel
    if (options.onUpload && task && task.onProgressUpdate) {
      task.onProgressUpdate((event) => options.onUpload(event.totalBytesSent, event.totalBytesExpectedToSend))
    }
  })
}

function wifiUpload(url, filePath, options) {
  if (options.signal && options.signal.aborted) return Promise.reject(cancelError())
  return new Promise((resolve, reject) => {
    let settled = false
    const task = wx.uploadFile({
      url,
      filePath,
      name: "frame",
      header: options.headers || {},
      timeout: options.timeout || 180000,
      success: (result) => {
        settled = true
        resolve({
          status: result.statusCode,
          headers: result.header || {},
          body: textBytes(result.data || ""),
        })
      },
      fail: (error) => {
        settled = true
        if (options.signal && options.signal.aborted) reject(cancelError())
        else reject(new Error(error.errMsg || "Wi-Fi 上传中断"))
      },
    })
    if (options.signal && task) {
      options.signal.cancel = () => {
        if (!settled && task.abort) task.abort()
      }
    }
    if (options.onUpload && task && task.onProgressUpdate) {
      task.onProgressUpdate((event) => {
        const total = event.totalBytesExpectedToSend || options.expectedBytes || 0
        options.onUpload(event.totalBytesSent || 0, total)
      })
    }
  })
}

function sameId(left, right) {
  return String(left || "").toUpperCase() === String(right || "").toUpperCase()
}

/** 微信基础库不一定提供 TextEncoder，按 UTF-8 编码中文文件名与设置。 */
function textBytes(value) {
  const encoded = encodeURIComponent(value)
  const bytes = []
  for (let i = 0; i < encoded.length; i++) {
    if (encoded[i] === "%") {
      bytes.push(parseInt(encoded.slice(i + 1, i + 3), 16))
      i += 2
    } else {
      bytes.push(encoded.charCodeAt(i))
    }
  }
  return Uint8Array.from(bytes).buffer
}

function join(...parts) {
  const size = parts.reduce((total, part) => total + part.byteLength, 0)
  const out = new Uint8Array(size)
  let offset = 0
  parts.forEach((part) => {
    out.set(new Uint8Array(part), offset)
    offset += part.byteLength
  })
  return out.buffer
}

/**
 * 只发现正在广播相框服务的设备，不列出周围其他蓝牙。
 * 系统设置占住连接后相框不再广播；配对由系统在本次连接时弹出。
 * @param {(devices: {name: string, deviceId: string}[]) => void} onFound
 */
function watchFrames(onFound) {
  const seen = new Map()
  let listening = null
  let stopped = false
  const deliver = (devices) => {
    let changed = false
    ;(devices || []).forEach((device) => {
      const name = device.name || device.localName || ""
      const existing = seen.get(device.deviceId)
      if (existing) {
        if (!existing.name && name) {
          existing.name = name
          changed = true
        }
        return
      }
      seen.set(device.deviceId, { name, deviceId: device.deviceId })
      changed = true
    })
    if (changed) {
      const list = [...seen.values()].map((item) => ({ ...item, name: item.name || "未命名相框" }))
      console.log("[ble] devices", list)
      onFound(list)
    }
  }
  const ready = (async () => {
    if (isDevtools()) {
      if (!simBaseUrl()) {
        const devices = await gattRequest("scan")
        if (!stopped) deliver(devices)
        return
      }
      const response = await wifiRequest("GET", `${simBaseUrl()}/ota/status`, { timeout: 2500 }).catch(() => {
        throw new Error("未检测到本地仿真服务，请先运行 node app/miniprogram/scripts/frame-sim.js")
      })
      if (response.status !== 200) throw new Error(`本地仿真服务返回 HTTP ${response.status}`)
      let id = ""
      try {
        id = JSON.parse(decodeText(response.body)).id || ""
      } catch {}
      deliver([{ name: "相框 (本地仿真)", deviceId: bluetoothIdFromBaseMac(id) }])
      return
    }
    console.log("[ble] scan")
    await openBluetoothCentral()
    if (stopped) return
    for (const service of [SERVICE, SERVICE.toLowerCase()]) {
      if (stopped) return
      const found = await promisify("getConnectedBluetoothDevices", { services: [service] }).catch(() => ({ devices: [] }))
      deliver(found.devices)
    }
    if (stopped || seen.size) return
    listening = (result) => deliver(result.devices)
    wx.onBluetoothDeviceFound(listening)
    if (stopped) {
      wx.offBluetoothDeviceFound(listening)
      listening = null
      return
    }
    try {
      await promisify("startBluetoothDevicesDiscovery", {
        services: [SERVICE],
        allowDuplicatesKey: false,
        powerLevel: "high",
      })
    } catch (error) {
      if (listening) wx.offBluetoothDeviceFound(listening)
      listening = null
      if (stopped) return
      throw error
    }
    if (stopped) {
      await promisify("stopBluetoothDevicesDiscovery", {}).catch(() => {})
      return
    }
    console.log("[ble] scanning")
  })()
  return {
    ready,
    stop() {
      console.log("[ble] scan stop")
      stopped = true
      if (isDevtools()) return Promise.resolve()
      if (listening) wx.offBluetoothDeviceFound(listening)
      return promisify("stopBluetoothDevicesDiscovery", {}).catch(() => {})
    },
  }
}

module.exports = { FrameLink, watchFrames, textBytes }
