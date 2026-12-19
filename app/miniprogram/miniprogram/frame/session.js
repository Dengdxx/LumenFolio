const { diskBusy } = require("./live")
/** 相框会话上的取景、图库和固件操作。页面不拼 HTTP。 */

const { formatStatus, formatUsage, frameFileName, identityFromBluetooth, inspectFirmware, isProtectedFrameName, nextFilmName, normalizeFrameName, parseMac } = require("./protocol")
const { stripThumbTrailer } = require("./dither")
const { decodeText } = require("./http")
const { FrameLink, textBytes } = require("./link")
const weatherService = require("./weather")
const { updateInfo } = require("./firmware")
const localCache = require("./local-cache")

const STORAGE = "lumenfolio-frame"

function json(body) {
  const text = decodeText(body)
  return text ? JSON.parse(text) : {}
}

function fail(status, body, fallback) {
  const text = decodeText(body).trim()
  const error = new Error(text || fallback || `相框返回 HTTP ${status}`)
  error.status = status
  return error
}

/**
 * 只读状态的共享表。
 *
 * 缓存、在途请求与失效世代必须放在同一份里：分开的话，
 * 共享缓存的两条通道会各记各的世代，旧的在途结果照样写回缓存。
 *
 * 世代按键分开记（versions），不共用一个全局计数：列表与容量常常同时刷新，
 * 共用一个计数会让后一次刷新把前一次刚取回的结果判成过期，白白重取一遍。
 *
 * @returns {{cache: Map<string, any>, inflight: Map<string, any>, versions: Map<string, number>}}
 */
function createReadState() {
  return { cache: new Map(), inflight: new Map(), versions: new Map() }
}

class FrameSession {
  constructor(link) {
    this.link = link
    this.lanSession = null
    this.lastLanOkAt = 0
    this.borrowingWifi = 0
    this.previewBusy = 0
    /**
     * 只读状态的共享表。
     *
     * 同一台相框的蓝牙会话与局域网会话共用一份：缓存、在途请求和失效世代
     * 必须一起走，否则两边的世代计数会各走各的，旧的在途结果仍旧会写回缓存。
     */
    this.readState = createReadState()
    this.onTransferState = null
    this.lastStatus = null
    this.lastStatusAt = 0
    this.statusError = false
    this.statusPending = null
    this.wifiWarmState = link.kind === "wifi" ? "ready" : "idle"
    this.lanAddress = link.kind === "wifi" ? link.host : ""
    this.closed = false
    if (this.link && typeof this.link === "object") {
      this.link.onStatusHint = () => {
        if (!this.closed && this.onStatusHint) this.onStatusHint()
      }
      this.link.onConnectionChange = (connected) => {
        if (this.closed) return
        const nextError = !connected
        if (!connected || this.statusError !== nextError) {
          this.statusError = nextError
          this.notifyState()
        }
      }
    }
  }

  notifyState() {
    if (this.onTransferState) this.onTransferState()
  }

  /**
   * 共用同一条只读请求的在途结果。
   *
   * 页面切换或并发刷新时，相同的 GET 会并发打到相框，蓝桥只有一条通道时
   * 后一条会挤掉前一条。这里按 key 复用同一个 promise。
   *
   * @param {string} key
   * @param {() => Promise<any>} run
   */
  shareRead(key, run) {
    const existing = this.readState.inflight.get(key)
    if (existing) return existing
    // 记录发起时的世代：失效后旧的在途结果回来时不再写入缓存。
    const version = this.readVersion(key)
    const task = run().finally(() => {
      if (this.readState.inflight.get(key) === task) this.readState.inflight.delete(key)
    })
    task.version = version
    this.readState.inflight.set(key, task)
    return task
  }

  /**
   * 在途请求回来后写入缓存；世代已经变过就丢弃这次结果。
   *
   * @param {string} key
   * @param {any} value
   * @param {number} version
   */
  cacheReadAt(key, value, version) {
    if (version !== this.readVersion(key)) return value
    this.readState.cache.set(key, value)
    return value
  }

  /**
   * 某个键当前的失效世代。
   *
   * 键没有被单独失效过时世代为 0；每失效一次前进一格。
   *
   * @param {string} key
   * @returns {number}
   */
  readVersion(key) {
    return this.readState.versions.get(key) || 0
  }

  /**
   * 让某个键的旧结果作废。
   *
   * 世代前进后，失效之前发出的在途请求即使回来，也不再写入缓存。
   *
   * @param {string} key
   */
  bumpReadVersion(key) {
    this.readState.versions.set(key, this.readVersion(key) + 1)
  }

  /**
   * 记住刚刚取到的列表，供页面重建后直接复用。
   *
   * 页面被换掉再重建时，新页面会重新拉一次列表；蓝牙只有一条通道时，
   * 这条重复请求会把还在途的旧请求挤掉。
   *
   * 只缓存"只读且随时会变"之外的结果：列表与容量必须能被失效，
   * 所以缓存条目没有到期时间，只有显式失效。任何写操作都必须先失效。
   *
   * @param {string} key
   * @param {any} value
   */
  cacheRead(key, value) {
    this.readState.cache.set(key, value)
    return value
  }

  /**
   * 取用最近一次取到的列表；没有就返回 null。
   *
   * @param {string} key
   * @returns {any}
   */
  cachedRead(key) {
    return this.readState.cache.has(key) ? this.readState.cache.get(key) : null
  }

  /**
   * 失效缓存与在途结果。
   *
   * 上传、重命名、删除、组件推送、恢复出厂与主动刷新之后都要调用，
   * 否则旧的在途结果会晚到并污染列表与容量。Worker2 的恢复出厂流程
   * 也用这个入口失效，避免各自重复实现。
   *
   * @param {string} [key] 只失效指定条目；不给就全部失效。
   */
  invalidateReads(key = "") {
    if (key) {
      // 世代前进：这个键的旧结果回来后不会再写缓存。
      this.bumpReadVersion(key)
      this.readState.cache.delete(key)
      this.readState.inflight.delete(key)
      return
    }
    // 整体失效：在途的每个键都要前进世代，否则旧的结果照样会写回缓存。
    for (const pendingKey of this.readState.inflight.keys()) this.bumpReadVersion(pendingKey)
    this.readState.cache.clear()
    this.readState.inflight.clear()
  }

  recordStatus(status) {
    const previousGeneration = this.lastStatus ? Number(this.lastStatus.storage_generation) : NaN
    const nextGeneration = Number(status && status.storage_generation)
    const changed = this.lastStatus && status && ["gallery_version", "card_id", "usb_revision", "mounted"]
      .some(key => status[key] != null && status[key] !== this.lastStatus[key])
    if (changed || (Number.isFinite(previousGeneration) && Number.isFinite(nextGeneration) &&
        previousGeneration !== nextGeneration)) {
      this.invalidateReads()
    }
    if (changed || !this.lastStatus || status?.current_frame !== this.lastStatus.current_frame ||
        status?.usb_state !== this.lastStatus.usb_state) {
      require("./gallery-cache").rememberCurrent(this.identity, status)
    }
    const resetEpoch = Number(status?.factory_reset_epoch) || 0
    const resetDetected = status?.display_result === "factory-reset-ok" && (
      resetEpoch > 0
        ? resetEpoch > localCache.handledResetEpoch(this.identity)
        : Boolean(this.lastStatus && this.lastStatus.display_result !== "factory-reset-ok")
    )
    if (resetDetected) {
      localCache.clearMiniProgramCaches()
      if (resetEpoch > 0) localCache.rememberResetEpoch(this.identity, resetEpoch)
      this.invalidateReads()
    }
    this.lastStatus = status
    this.lastStatusAt = Date.now()
    this.statusError = this.link.kind === "bluetooth" && this.link.connected === false
    this.syncDeviceName(status)
    this.notifyState()
    return status
  }

  /** 状态接口的 device_name 是设备独立名称；旧固件没有该字段时继续用链路名称。 */
  syncDeviceName(status) {
    const name = status && typeof status.device_name === "string" ? status.device_name.trim() : ""
    if (!name) return
    if (this.link.kind === "bluetooth") this.link.name = name
    if (!this.identity || typeof wx === "undefined" || !wx.getStorageSync) return
    const saved = wx.getStorageSync("lastFrame")
    if (saved && saved.identity === this.identity && saved.name !== name) {
      wx.setStorageSync("lastFrame", { ...saved, name })
    }
  }

  /** 读取最新状态；SD 重新挂载导致代次变化时返回 true，并已失效图库缓存。 */
  async checkStorageGeneration(timeout) {
    const before = this.lastStatus ? Number(this.lastStatus.storage_generation) : NaN
    const status = await this.liveStatus(timeout)
    const after = Number(status && status.storage_generation)
    return Number.isFinite(before) && Number.isFinite(after) && before !== after
  }

  setWifiWarmState(state, address = "") {
    if (this.wifiWarmState === state && (!address || this.lanAddress === address)) return
    this.wifiWarmState = state
    if (address) this.lanAddress = address
    else if (state !== "ready") this.lanAddress = ""
    this.notifyState()
  }

  activeKind() {
    return this.link.kind === "wifi" || this.borrowingWifi > 0 ? "wifi" : "bluetooth"
  }

  liveStatus(timeout) {
    if (this.statusPending) return this.statusPending
    const task = (async () => {
      try {
        if (this.borrowingWifi > 0 && this.lanSession) {
          const status = await this.lanSession.status(timeout)
          return this.recordStatus(status)
        }
        return await this.status(timeout)
      } catch (error) {
        this.statusError = true
        this.notifyState()
        throw error
      } finally {
        if (this.statusPending === task) this.statusPending = null
      }
    })()
    this.statusPending = task
    return task
  }

  static wifi(address) {
    const trimmed = String(address || "").trim()
    const wrapped = trimmed.includes(":") ? trimmed : `${trimmed}:8080`
    const split = wrapped.lastIndexOf(":")
    const host = wrapped.slice(0, split)
    const port = Number(wrapped.slice(split + 1))
    if (!host || port < 1 || port > 65535) throw new Error("相框地址无效")
    return new FrameSession(new FrameLink("wifi", { host, port, name: host }))
  }

  static bluetooth(device) {
    return new FrameSession(new FrameLink("bluetooth", {
      host: "127.0.0.1",
      name: device.name || "未命名相框",
      deviceId: device.deviceId,
    }))
  }

  label() {
    const name = this.lastStatus && typeof this.lastStatus.device_name === "string"
      ? this.lastStatus.device_name.trim() : ""
    if (name) return name
    return this.link.kind === "bluetooth" ? this.link.name : this.link.host
  }

  close() {
    this.closed = true
    this.onStatusHint = null
    this.lanSession = null
    this.statusPending = null
    this.wifiWarmState = "idle"
    this.lanAddress = ""
    return this.link.close()
  }

  async status(timeout) {
    const response = await this.link.request("GET", "/ota/status", { timeout })
    if (response.status < 200 || response.status >= 300) throw fail(response.status, response.body, "读不到相框状态")
    const status = json(response.body)
    const reported = parseMac(status.id)
    if (this.link.kind === "bluetooth") {
      const expected = identityFromBluetooth(this.link.deviceId)
      if (reported && expected && reported !== expected) throw new Error("连上了另一台相框")
    }
    if (this.identity && this.identity !== reported) throw new Error("相框地址已变化，请重新连接")
    this.identity = reported
    return this.recordStatus({ ...status, summary: formatStatus(status), identity: reported })
  }

  /** 可信蓝牙改名；固件返回 device_name，并同步到当前会话和历史记录。 */
  async renameDevice(name) {
    const nextName = String(name || "").trim()
    if (!nextName) throw new Error("设备名称不能为空")
    const bleHeaders = this.link.kind === "bluetooth" ? { "X-Lumen-BLE": "1" } : {}
    let response = await this.link.request("POST", "/device/name", {
      headers: { "Content-Type": "application/x-www-form-urlencoded", ...bleHeaders },
      body: textBytes(`name=${encodeURIComponent(nextName)}`),
    })
    if (response.status === 400 || response.status === 415) {
      // 兼容以 JSON 解析请求体的固件实现。
      response = await this.link.request("POST", "/device/name", {
        headers: { "Content-Type": "application/json", ...bleHeaders },
        body: textBytes(JSON.stringify({ name: nextName })),
      })
    }
    if (response.status === 404) throw new Error("请升级相框固件以支持设备改名")
    if (response.status === 403) throw new Error("只能通过蓝牙修改设备名称")
    if (response.status !== 200) throw fail(response.status, response.body, "设备改名失败")
    const result = json(response.body)
    const deviceName = result && typeof result.device_name === "string" && result.device_name.trim()
      ? result.device_name.trim() : nextName
    if (this.lastStatus) this.lastStatus = { ...this.lastStatus, device_name: deviceName }
    this.syncDeviceName({ device_name: deviceName })
    this.notifyState()
    return deviceName
  }

  /** 读取设备当前 Wi-Fi 配置；该接口只允许 BLE 回环访问。 */
  async wifiStatus(timeout) {
    const headers = this.link.kind === "bluetooth" ? { "X-Lumen-BLE": "1" } : {}
    const response = await this.link.request("GET", "/wifi", { headers, timeout })
    if (response.status === 404) throw new Error("相框固件暂不支持 Wi-Fi 配置，请先升级固件")
    if (response.status === 403) throw new Error("只能通过蓝牙修改相框 Wi-Fi")
    if (response.status !== 200) throw fail(response.status, response.body, "读不到相框 Wi-Fi")
    const wifi = json(response.body)
    // Older firmware reports its built-in hotspot even with no saved profile.
    if (wifi.configured === false && !wifi.connected) wifi.ssid = ""
    return wifi
  }

  /** BLE 保持控制权，只有数据传输会临时借用同一设备的局域网连接。 */
  async wireless(form, timeout) {
    const response = await this.link.request("POST", "/wifi", {
      headers: { "Content-Type": "application/x-www-form-urlencoded", "X-Lumen-BLE": "1" },
      body: textBytes(form),
      timeout,
    })
    if (response.status !== 200) throw fail(response.status, response.body, "请升级相框固件")
    return json(response.body)
  }

  /** 同一时刻的预取、点图和上传共用一次探活；只有确认同一台设备后才能交付通道。 */
  async probeOrWake() {
    const lan = this.lanSession
    if (lan) {
      const status = await lan.status(1000).catch(() => null)
      if (this.closed || this.link.closed) throw new Error("连接已关闭")
      if (status && this.identity && status.identity === this.identity) {
        return this.acceptLan(lan, status)
      }
      this.lanSession = null
      this.lastLanOkAt = 0
    }
    return this.prepareWifi()
  }

  /** 蓝牙暂时失联时只探测已记住的地址，设备标识校验通过才可继续。 */
  async prepareWifi() {
    this.setWifiWarmState("warming", this.lanAddress)
    try {
      let wifi
      try {
        wifi = await this.wireless("action=wake", 3500)
      } catch (error) {
        if (this.closed || this.link.closed || !this.identity || error.status) throw error
        const address = rememberedAddress(this.identity)
        if (!address) throw error
        const candidate = FrameSession.wifi(address)
        const status = await candidate.status(1200).catch(() => null)
        if (!status) throw error
        return this.acceptLan(candidate, status)
      }
      if (wifi.configured === false && !wifi.connected) throw new Error("相框尚未配网")
      if (!wifi.connected || !wifi.ip) {
        // ESP32-S3 启动 STA + 关联 + DHCP 通常需要 1.5–2.5 s，先等过握手前期再低频轮询蓝牙。
        await new Promise((resolve) => setTimeout(resolve, 900))
        for (let i = 0; (!wifi.connected || !wifi.ip) && i < 12; i++) {
          if (this.closed || this.link.closed) break
          wifi = await this.wifiStatus(3000)
          if (wifi.connected && wifi.ip) break
          await new Promise((resolve) => setTimeout(resolve, 700))
        }
      }
      if (this.closed || this.link.closed) throw new Error("连接已关闭")
      if (!wifi.connected || !wifi.ip) {
        throw new Error(wifi.configured === false ? "相框尚未配网，请先配置 Wi-Fi" : "相框 Wi-Fi 未就绪")
      }
      const next = FrameSession.wifi(wifi.ip)
      // STA 刚拿到 DHCP 地址时首包 ARP/TCP 可能轻微抖动，给一次快速重试避免丢弃已连上的 Wi-Fi。
      let status
      try {
        status = await next.status(2500)
      } catch {
        if (this.closed || this.link.closed) throw new Error("连接已关闭")
        status = await next.status(2500)
      }
      const lan = this.acceptLan(next, status)
      rememberAddress(this.identity, wifi.ip)
      return lan
    } catch (error) {
      if (!this.closed && !this.link.closed) this.setWifiWarmState("unavailable")
      throw error
    }
  }

  acceptLan(lan, status) {
    if (this.closed || this.link.closed) throw new Error("连接已关闭")
    if (!this.identity || this.identity !== status.identity) throw new Error("局域网设备与蓝牙相框不一致")
    // 身份已经核对过：局域网会话与蓝牙会话指向同一台相框，
    // 共用同一份只读状态：缓存、在途请求与失效世代一起共享，
    // 否则两条通道会各发一份相同的只读请求，且旧结果仍会写回缓存。
    lan.readState = this.readState
    this.lanSession = lan
    this.lastLanOkAt = Date.now()
    this.recordStatus(status)
    this.setWifiWarmState("ready", lan.link.host)
    return lan
  }

  /** 后台静默预唤醒局域网通道，不弹降级弹窗，避免用户点预览时才等 Wi-Fi 关联。 */
  prewarmWifi() {
    if (this.link.kind !== "bluetooth" || this.closed || this.link.closed) return null
    if (!this.prewarming) {
      this.prewarming = this.transport(true).catch(() => null).finally(() => { this.prewarming = null })
    }
    return this.prewarming
  }

  /** 根据设备当前供电与省电档位计算可安全复用的局域网会话窗口，避免误用已休眠地址。 */
  lanIdleWindowMs() {
    const status = this.lastStatus
    if (status && typeof status.wifi_idle_ms === "number") {
      if (status.wifi_idle_ms === 0) return 25000
      return Math.max(1200, status.wifi_idle_ms - 1800)
    }
    if (status && status.charge && status.charge !== "idle") return 25000
    return 6000
  }

  /** 只在发送前降级，已发送的请求由回执判定结果，禁止跨通道重复提交。 */
  async transport(preview = false) {
    if (this.closed || this.link.closed) throw new Error("连接已关闭")
    const reuseWindow = this.lanIdleWindowMs()
    if (this.link.kind === "wifi") {
      if (!preview || Date.now() - this.lastLanOkAt >= reuseWindow) {
        await this.status(preview ? 1500 : 3500)
        this.lastLanOkAt = Date.now()
      }
      return this
    }
    if (preview && this.lanSession && Date.now() - this.lastLanOkAt < reuseWindow) return this.lanSession
    if (!this.preparing) this.preparing = this.probeOrWake().finally(() => { this.preparing = null })
    try {
      return await this.preparing
    } catch (error) {
      if (this.closed || this.link.closed) throw new Error("连接已关闭")
      if (preview) {
        if (/request:fail|timeout/i.test(error.message || "")) throw new Error("相框 Wi-Fi 未响应，请检查局域网连接")
        throw error
      }
      if (this.link.connected === false) throw error
      const proceed = await new Promise((resolve) => wx.showModal({
        title: "高速连接不可用", content: "是否通过蓝牙继续？大文件传输会更慢。",
        confirmText: "蓝牙传输", success: (res) => resolve(res.confirm), fail: () => resolve(false),
      }))
      if (!proceed || this.link.closed) throw new Error("已取消传输")
      return this
    }
  }

  /** 通过 BLE 保存新 Wi-Fi；相框异步重连，结果用 wifiStatus() 轮询。 */
  async configureWifi(ssid, password) {
    const form = `ssid=${encodeURIComponent(ssid)}&password=${encodeURIComponent(password)}`
    const headers = { "Content-Type": "application/x-www-form-urlencoded" }
    if (this.link.kind === "bluetooth") headers["X-Lumen-BLE"] = "1"
    const response = await this.link.request("POST", "/wifi", {
      headers,
      body: textBytes(form),
    })
    if (response.status === 404) throw new Error("相框固件暂不支持 Wi-Fi 配置，请先升级固件")
    if (response.status === 403) throw new Error("只能通过蓝牙修改相框 Wi-Fi")
    if (response.status !== 200) throw fail(response.status, response.body, "保存相框 Wi-Fi 失败")
    return json(response.body)
  }

  /** GET 读取全局设置，POST 可提交全局规则、单张规则或自定义播放顺序。 */
  requireStorage() {
    if (diskBusy(this.lastStatus)) throw new Error("请先在电脑上安全弹出相框磁盘")
  }

  async playlist(rule) {
    if (rule) this.requireStorage()
    const options = rule ? {
      headers: { "Content-Type": "application/json" },
      body: textBytes(JSON.stringify(rule)),
    } : {}
    const response = await this.link.request(rule ? "POST" : "GET", "/playlist", options)
    if (response.status === 404) throw new Error("请升级相框固件以使用轮播")
    if (response.status !== 200) throw fail(response.status, response.body, "轮播设置不可用")
    // 改过播放顺序或规则后，列表要重新取。
    if (rule) this.invalidateReads()
    return json(response.body)
  }

  /** 主动刷新由相框联网完成。202 仅确认排队，稍后通过 playlist 获取状态。 */
  async refreshWeather() {
    this.requireStorage()
    const response = await this.link.request("POST", "/weather")
    if (response.status !== 202) throw fail(response.status, response.body, "天气更新请求失败")
  }

  /** 由本地城市索引按坐标查询中文城市，不读取也不发送天气凭据。 */
  async lookupWeatherPlace(latitude, longitude) {
    return weatherService.lookupPlace(latitude, longitude)
  }

  /** 由本地城市索引按城市名称查询候选；搜索本身不写入设备。 */
  async searchWeatherCity(city) {
    return weatherService.searchCity(city)
  }

  async storage() {
    const cached = this.cachedRead("storage")
    if (cached) return cached
    const version = this.readVersion("storage")
    return this.shareRead("storage", () => this.readStorage()
      .then((usage) => this.cacheReadAt("storage", usage, version)))
  }

  /**
   * 强制重新读取容量。
   *
   * 换卡或外部改动之后缓存里的容量不再可信，
   * 但在途去重要保留：已经在路上的那次读取仍然可以复用。
   *
   * @returns {Promise<{sd: string, sdMounted: boolean}>}
   */
  async refreshStorage() {
    const inflight = this.readState.inflight.get("storage")
    // 已经在路上的一次读取就是最近的一次，直接复用：
    // 蓝牙只有一条通道，并发再发一次会挤掉正在传的那次。
    if (inflight) return inflight
    // 容量换了、SD 卡被拔插过：旧值不能再当现状用。
    this.bumpReadVersion("storage")
    this.readState.cache.delete("storage")
    const version = this.readVersion("storage")
    return this.shareRead("storage", () => this.readStorage()
      .then((usage) => this.cacheReadAt("storage", usage, version)))
  }

  async readStorage() {
    const response = await this.link.request("GET", "/frames/storage")
    if (response.status === 404) throw new Error("相框固件暂不支持读取容量")
    if (response.status !== 200) throw fail(response.status, response.body)
    const usage = json(response.body)
    return {
      sd: formatUsage(usage.sd),
      sdMounted: Number(usage.sd && usage.sd.total_bytes) > 0,
    }
  }

  async pictures(source, after = "") {
    const key = `pictures:${source}:${after}`
    const cached = this.cachedRead(key)
    if (cached) return cached
    const version = this.readVersion(key)
    return this.shareRead(key, () => this.readPictures(source, after)
      .then((page) => this.cacheReadAt(key, page, version)))
  }

  /**
   * 强制重新读取列表。
   *
   * 换卡、外部上传或相框自己改了内容之后，缓存里的清单不再可信。
   * 只丢掉缓存，在途的那次读取仍然复用，页重建时的去重不受影响。
   *
   * @param {"sd"} source
   * @param {string} after
   * @returns {Promise<{pictures: any[], next: string}>}
   */
  async refreshPictures(source, after = "") {
    if (!after) {
      // 即使第一页末尾游标相同，后续页面的文件也可能已经改变。
      const prefix = `pictures:${source}:`
      const keys = new Set([...this.readState.cache.keys(), ...this.readState.inflight.keys()])
      for (const key of keys) {
        if (key.startsWith(prefix) && key !== prefix) this.invalidateReads(key)
      }
    }
    const key = `pictures:${source}:${after}`
    const inflight = this.readState.inflight.get(key)
    // 已经在路上的一次读取就是最近的一次，直接复用：
    // 蓝牙只有一条通道，并发再发一次会挤掉正在传的那次。
    if (inflight) return inflight
    // 清单可能已被相框自己改过：旧清单不能再当现状用。
    this.bumpReadVersion(key)
    this.readState.cache.delete(key)
    const version = this.readVersion(key)
    return this.shareRead(key, () => this.readPictures(source, after)
      .then((page) => this.cacheReadAt(key, page, version)))
  }

  async readPictures(source, after = "") {
    const query = { source }
    if (source === "sd") {
      query.limit = "32"
      if (after) query.after = after
    }
    const response = await this.link.request("GET", "/frames", { query })
    if (response.status === 404) throw new Error("相框固件暂不支持浏览图片，请更新固件")
    if (response.status !== 200) throw fail(response.status, response.body)
    const page = json(response.body)
    if (!page.available) throw new Error("SD 卡未挂载")
    return { pictures: page.frames || [], next: page.next || "" }
  }

  async thumbnail(source, id, scale = 10, format = "", signal) {
    this.requireStorage()
    const query = { source, id }
    if (scale !== 10) query.scale = String(scale)
    if (format) query.format = format
    this.previewBusy += 1
    try {
      let transport = await this.transport(true)
      let response
      try {
        response = await transport.link.request("GET", "/frame/thumb", { query, timeout: 15000, signal })
      } catch (error) {
        if (error.cancelled || this.closed || transport !== this.lanSession) throw error
        this.lanSession = null
        this.lastLanOkAt = 0
        this.setWifiWarmState("idle")
        transport = await this.transport(true)
        response = await transport.link.request("GET", "/frame/thumb", { query, timeout: 15000, signal })
      }
      this.lastLanOkAt = Date.now()
      if (response.status !== 200) throw fail(response.status, response.body, "这张图片暂时没有缩略图")
      return {
        data: response.body,
        width: Math.floor(1200 / scale),
        height: Math.floor(1600 / scale),
      }
    } finally {
      this.previewBusy -= 1
    }
  }

  async display(source, id) {
    this.requireStorage()
    const response = await this.link.request("POST", "/frame/display", { query: { source, id } })
    if (response.status !== 202) throw fail(response.status, response.body, "相框没有安排这张图片")
    if (this.onStatusHint) this.onStatusHint()
  }

  async remove(source, id) {
    this.requireStorage()
    const response = await this.link.request("DELETE", "/frame", { query: { source, id } })
    if (response.status === 405) throw new Error("相框固件暂不支持删除图片，请更新固件")
    if (response.status !== 204) throw fail(response.status, response.body, "没有删除这张图片")
    // 删掉一张图后，列表与容量都变了。
    this.invalidateReads()
  }

  /** 重命名 SD 根目录画面，服务端迁移顺序与单张规则，客户端只更新当前列表。 */
  async renameFrame(source, id, name) {
    this.requireStorage()
    if (source !== "sd") throw new Error("当前画面不支持重命名")
    if (isProtectedFrameName(id)) throw new Error("天气和小组件不能重命名")
    const nextName = normalizeFrameName(name)
    if (!nextName) throw new Error("名称须为 SD 根目录文件，且不含路径或非法字符")
    if (isProtectedFrameName(nextName)) throw new Error("不能使用天气和小组件保留名称")
    const oldName = normalizeFrameName(id)
    if (!oldName) throw new Error("原画面名称无效")
    const response = await this.link.request("POST", "/frames/rename", {
      query: { source },
      headers: { "Content-Type": "application/json" },
      body: textBytes(JSON.stringify({ id: oldName, name: nextName })),
    })
    if (response.status === 404) throw new Error("请升级相框固件以支持重命名")
    if (response.status !== 200) throw fail(response.status, response.body, "重命名失败")
    const result = json(response.body)
    if (!result || result.ok !== true || !result.id || !result.name) {
      throw new Error("相框已返回未完成的重命名结果")
    }
    this.invalidateReads()
    return result
  }

  /** 通过蓝牙恢复出厂：删除普通照片并恢复设置默认，保留组件、校准与身份。 */
  async factoryReset() {
    this.requireStorage()
    if (this.link.kind !== "bluetooth") throw new Error("恢复出厂只能通过蓝牙执行")
    const response = await this.link.request("POST", "/factory-reset", {
      headers: { "Content-Type": "application/json", "X-Lumen-BLE": "1" },
      body: textBytes(JSON.stringify({ confirm: true })),
    })
    if (response.status === 403) throw new Error("只能通过蓝牙恢复出厂")
    if (response.status === 404) throw new Error("请升级相框固件以支持恢复出厂")
    if (response.status !== 200) throw fail(response.status, response.body, "恢复出厂失败")
    const result = json(response.body)
    if (!result || result.ok !== true || result.state !== "rebooting") {
      throw new Error("相框没有确认恢复出厂")
    }
    this.invalidateReads()
    return result
  }

  async withTransferChannel(action) {
    this.requireStorage()
    const channel = await this.transport()
    const viaWifi = this.link.kind === "bluetooth" && channel.link.kind === "wifi"
    if (viaWifi) {
      this.borrowingWifi += 1
      if (this.onTransferState) this.onTransferState()
    }
    try {
      return await action(channel)
    } finally {
      if (viaWifi) {
        this.borrowingWifi -= 1
        if (this.onTransferState) this.onTransferState()
      }
    }
  }

  async allFrameIds(source) {
    const ids = []
    let after = ""
    do {
      const page = await this.pictures(source, after)
      for (const picture of page.pictures) {
        if (picture && picture.id) ids.push(picture.id)
      }
      after = page.next
    } while (after)
    return ids
  }

  /**
   * 上传取景页编码的完整帧，默认按时间递增命名为 "Film x.bin"。
   * @param {ArrayBuffer} frame
   * @param {"sd"} source
   * @param {string} name
   * @param {(sent: number, total: number) => void} [progress]
   * @param {{signal?: object, film?: boolean, exactName?: boolean}} [options]
   */
  async uploadFrame(frame, source, name, progress, options = {}) {
    return this.withTransferChannel(async (channel) => {
      if (options.signal && options.signal.aborted) {
        const err = new Error("已取消上传")
        err.cancelled = true
        throw err
      }
      await channel.syncClock().catch(() => {})
      if (options.signal && options.signal.aborted) {
        const err = new Error("已取消上传")
        err.cancelled = true
        throw err
      }
      let targetName = name
      let exactName = Boolean(options.exactName)
      if (source === "sd" && options.film) {
        const ids = await channel.allFrameIds("sd").catch(() => null)
        if (ids) {
          targetName = nextFilmName(ids)
          exactName = true
        }
      }
      return channel.sendFrame(frame, source, targetName, progress, false, { ...options, exactName })
    })
  }

  /** 组件源数据和字形与 EPD1 一起提交，服务端按稳定 id 原位更新。 */
  async saveWidget(frame, id, progress) {
    return this.withTransferChannel(async (channel) => {
      await channel.syncClock()
      try {
        return await channel.sendFrame(frame, "sd", id, progress, true)
      } catch (error) {
        if (error && error.saved === true && error.registered === false &&
            typeof channel.registerWidget === "function") {
          try {
            await channel.registerWidget(id)
            return { queued: false, saved: true, registered: true, id }
          } catch (registerError) {
            const wrapped = new Error(error.message || "组件已保存，但轮播登记失败，请重试")
            wrapped.saved = true
            wrapped.registered = false
            wrapped.id = id
            wrapped.status = registerError.status
            throw wrapped
          }
        }
        throw error
      }
    })
  }

  async widget(id) {
    const response = await this.link.request("GET", "/widget", { query: { source: "sd", id } })
    if (response.status !== 200) throw fail(response.status, response.body, "组件读取失败")
    return json(response.body)
  }

  async widgets() {
    const response = await this.link.request("GET", "/widgets")
    if (response.status !== 200) throw fail(response.status, response.body, "组件列表读取失败")
    const result = json(response.body)
    return result && Array.isArray(result.widgets) ? result : { available: false, widgets: [] }
  }

  async registerWidget(id) {
    this.invalidateReads()
    try {
      const response = await this.link.request("POST", "/widget/register", { query: { source: "sd", id } })
      if (response.status !== 200) throw fail(response.status, response.body, "组件登记失败")
      return json(response.body)
    } finally {
      this.invalidateReads()
    }
  }

  async removeWidget(id) {
    this.invalidateReads()
    try {
      const response = await this.link.request("DELETE", "/widget", { query: { source: "sd", id } })
      if (response.status !== 204) throw fail(response.status, response.body, "没有移除组件")
    } finally {
      this.invalidateReads()
    }
  }

  async syncClock() {
    const body = textBytes(String(Math.floor(Date.now() / 1000)))
    const response = await this.link.request("POST", "/clock", { body })
    if (response.status !== 200) throw new Error("请升级相框固件以使用组件")
  }

  async sendFrame(frame, source, name, progress, widget = false, options = {}) {
    // 写屏前先失效：旧的在途列表会在上传完成后晚到并污染界面。
    this.invalidateReads()
    try {
      return await this.submitFrame(frame, source, name, progress, widget, options)
    } finally {
      // 上传期间可能有并行读，断线时也无法断言 SD 尚未落盘。
      this.invalidateReads()
    }
  }

  async submitFrame(frame, source, name, progress, widget, options) {
    // 请求一旦发出，客户端中断无法证明设备没有写卡。
    const signal = options.signal
    const beginSend = () => {
      if (!signal) return
      if (signal.aborted) throw Object.assign(new Error("已取消上传"), { cancelled: true })
      signal.sent = true
    }
    const endpoint = widget ? "/widget" : "/frame/transfer"
    const query = { source }
    if (source === "sd") query.id = (widget || options.exactName) ? name : frameFileName(name)
    let response
    if (this.link.kind === "wifi") {
      const path = `${wx.env.USER_DATA_PATH}/lumen-upload-${Date.now()}-${Math.floor(Math.random() * 100000)}.bin`
      try {
        await writeUploadFile(path, frame)
        beginSend()
        response = await this.link.upload(endpoint, path, {
          query,
          headers: { "X-Lumen-Frame-Bytes": String(frame.byteLength) },
          expectedBytes: frame.byteLength,
          timeout: 180000,
          onUpload: progress,
          signal: options.signal,
        })
      } finally {
        removeUploadFile(path)
      }
    } else {
      const payload = widget ? frame : stripThumbTrailer(frame)
      beginSend()
      response = await this.link.request("POST", endpoint, {
        query,
        body: payload,
        timeout: 180000,
        onUpload: progress,
        signal: options.signal,
      })
    }
    if (response.status !== 202) {
      if (widget && response.status === 500) {
        const text = decodeText(response.body)
        let receipt = null
        try { receipt = JSON.parse(text) } catch {}
        if (receipt && receipt.saved === true && receipt.registered === false) {
          const error = new Error(receipt.message || "组件已保存，但轮播登记失败，请重试")
          error.status = 500
          error.saved = true
          error.registered = false
          error.id = receipt.id || name
          throw error
        }
      }
      throw fail(response.status, response.body, "相框没有接收这张图片")
    }
    if (signal && signal.accepted) signal.accepted()
    const receipt = json(response.body)
    if (widget && receipt.queued === false) {
      return receipt.registered === undefined ? { queued: false } : receipt
    }
    if (!receipt.id) throw new Error("相框已接收画面，但没有返回写屏回执")
    const result = await this.waitTransfer(receipt.id)
    if (!widget && source === "sd" && receipt.revision) {
      // 缓存失败不能把已确认的上传误报为失败，避免重复写卡。
      try {
        await require("./gallery-cache").cacheUpload(this, query.id, receipt, frame)
        this.notifyState()
      } catch (error) {
        console.warn("[thumb] 上传预览缓存失败", error.message)
      }
    }
    return widget ? { ...result, ...receipt } : result
  }

  async waitTransfer(id) {
    const deadline = Date.now() + 90000
    while (Date.now() < deadline) {
      const response = await this.link.request("GET", "/frame/transfer", { query: { id: String(id) } })
      if (response.status !== 200) throw fail(response.status, response.body, "写屏回执中断，图片可能已经保存")
      const state = json(response.body)
      if (state.stage === "done" || state.stage === "displayed") return state.message || "已写到屏幕"
      if (state.stage === "failed") throw new Error(state.message || "写屏失败")
      await new Promise((resolve) => setTimeout(resolve, 400))
    }
    throw new Error("写屏回执超时。图片可能已保存，请到相框图片里核对")
  }

  /**
   * 上传并确认一块应用镜像。确认丢失时按相框状态重试，不把同一次升级报成失败。
   * @param {ArrayBuffer} image
   * @param {(message: string) => void} progress
   */
  async upgrade(image, progress, target = null) {
    if (this.upgrading) throw new Error("正在升级，请等待完成")
    this.requireStorage()
    this.upgrading = true
    try {
      progress("正在选择传输通道…")
      const channel = await this.transport()
      if (this.closed) throw new Error("连接已变化，请重新选择相框")
      const version = await channel.sendFirmware(image, progress, target, this)
      if (channel !== this && !this.closed) {
        this.recordStatus(channel.lastStatus)
        progress("固件已确认，正在恢复蓝牙连接…")
        await this.status(8000).catch(() => {})
      }
      return version
    } finally {
      this.upgrading = false
      this.notifyState()
    }
  }

  /** 传输前复核目标相框。重启期间允许蓝牙掉线，只确认匹配的分区、版本和镜像。 */
  async sendFirmware(image, progress, target = null, owner = this) {
    const firmware = inspectFirmware(image)
    const before = await this.status()
    if (owner.closed || (owner.identity && owner.identity !== before.identity)) {
      throw new Error("连接已变化，请重新选择相框")
    }
    if (target && (!updateInfo(before, target).available || target.imageId !== firmware.imageId)) {
      throw new Error("相框版本或型号已变化，请重新检查更新")
    }
    if ((before.phase && before.phase !== "idle") || diskBusy(before) || before.display_state === "busy" ||
        before.weather_busy || before.pending_frame) throw new Error("请等待相框完成当前任务再升级")
    if (["protect", "shutdown"].includes(before.power_mode) && !["charging", "full"].includes(before.charge)) {
      throw new Error("相框电量过低，请接通电源后升级")
    }
    if (before.capacity && image.byteLength > before.capacity) throw new Error("固件超出升级分区容量")
    progress(`正在上传固件 ${firmware.version}…`)
    // 重启可能先于上传回执到达。只按原先读到的目标分区查询，绝不重复 POST。
    let uploadError
    const response = await this.link.request("POST", "/ota", {
      body: image,
      timeout: 300000,
      onUpload: (sent, total) => {
        if (total > 0) progress(`正在上传 ${Math.min(100, Math.floor(sent * 100 / total))}%`)
      },
    }).catch(error => {
      if (!before.update_partition || owner.closed) throw error
      uploadError = error
      return null
    })
    if (response && (response.status < 200 || response.status >= 300)) {
      throw fail(response.status, response.body, "相框没有接收固件")
    }
    const uploaded = response ? json(response.body) : {}
    progress(uploadError ? "正在核对相框是否收到固件…" : "固件已上传，等待相框重启")
    const deadline = Date.now() + 120000
    let awaitingVerification = false
    while (Date.now() < deadline) {
      if (owner.closed) throw new Error("连接已变化，已停止确认升级")
      const status = await this.status(3500).catch(() => null)
      if (status && status.phase === "rollback_failed") throw new Error("相框回退失败，请改用 USB 重新烧录")
      const matches = status && status.version === firmware.version &&
        status.running_partition === (uploaded.update_partition || before.update_partition)
      if (status?.phase === "idle" && status.running_partition === before.running_partition &&
          status.image_id === before.image_id && !matches) {
        if (awaitingVerification) throw new Error("相框已自动回退到原固件")
        if (uploadError) throw uploadError
      }
      if (matches && status.ready && (status.project !== firmware.project || status.image_id !== firmware.imageId ||
          (target && (status.hardware !== target.hardware || status.build !== target.build)))) {
        throw new Error("运行中的固件与所选文件不一致，已停止确认，请等待相框回退")
      }
      if (matches && status.pending_verify && status.display_state === "dead") {
        throw new Error("新固件显示初始化失败，已停止确认。请保持供电，等待相框自动回退")
      }
      if (matches && status.pending_verify && (!status.ready || status.display_state === "starting")) {
        if (!awaitingVerification) progress("正在等待相框完成启动自检")
        awaitingVerification = true
      } else if (matches && status.ready && status.pending_verify) {
        if (owner.closed) throw new Error("连接已变化，已停止确认升级")
        awaitingVerification = true
        progress("启动自检通过，正在确认固件…")
        await this.confirm(status.running_partition, firmware.version, firmware.imageId).catch(() => {})
      } else if (matches && status.ready && !status.pending_verify && status.phase === "idle") {
        return firmware.version
      }
      await new Promise((resolve) => setTimeout(resolve, 1500))
    }
    throw new Error("新固件尚未确认。保持相框供电，选择同一固件再试")
  }

  confirm(partition, version, imageId) {
    return this.link.request("POST", "/ota/confirm", {
      headers: { "X-OTA-Partition": partition, "X-OTA-Version": version, "X-OTA-Image": imageId },
    }).then((response) => {
      if (response.status < 200 || response.status >= 300) throw fail(response.status, response.body, "没有确认新固件")
    })
  }
}

const ADDRESSES = "lumenfolio-frame-addresses"

function readAddressMap() {
  try {
    const saved = wx.getStorageSync(ADDRESSES)
    if (saved && typeof saved === "object" && !Array.isArray(saved)) return saved
  } catch {}
  return {}
}

function rememberedAddress(identity = "") {
  const key = String(identity || "")
  const map = readAddressMap()
  if (key) {
    if (typeof map[key] === "string" && map[key]) return map[key]
    // 旧版本只存过一个地址，无法归属到具体设备；已有按设备记录时不再借用。
    if (Object.keys(map).length) return ""
  }
  const legacy = wx.getStorageSync(STORAGE)
  return typeof legacy === "string" ? legacy : ""
}

function rememberAddress(identity, address) {
  if (address === undefined) {
    wx.setStorageSync(STORAGE, String(identity || ""))
    return
  }
  const key = String(identity || "")
  const value = String(address || "").trim()
  if (!value) return
  if (!key) {
    wx.setStorageSync(STORAGE, value)
    return
  }
  const map = readAddressMap()
  map[key] = value
  try { wx.setStorageSync(ADDRESSES, map) } catch {}
  wx.setStorageSync(STORAGE, value)
}

function forgetAddress(identity) {
  const key = String(identity || "")
  if (!key) return
  const map = readAddressMap()
  const previous = map[key]
  if (previous === undefined) return
  delete map[key]
  try { wx.setStorageSync(ADDRESSES, map) } catch {}
  if (wx.getStorageSync(STORAGE) === previous) wx.removeStorageSync(STORAGE)
}

function writeUploadFile(path, data) {
  return new Promise((resolve, reject) => {
    wx.getFileSystemManager().writeFile({
      filePath: path,
      data,
      success: () => resolve(path),
      fail: (error) => reject(new Error(error.errMsg || "无法准备 Wi-Fi 上传文件")),
    })
  })
}

function removeUploadFile(path) {
  wx.getFileSystemManager().unlink({ filePath: path, fail: () => {} })
}

module.exports = { FrameSession, rememberedAddress, rememberAddress, forgetAddress }
