const live = require("../../frame/live")
const { updateInfo } = require("../../frame/firmware")
const { FrameSession, rememberAddress, rememberedAddress } = require("../../frame/session")
const { watchFrames } = require("../../frame/link")
const workspace = require("../../frame/workspace")
const { wifiSummary, wifiBrief, wifiFailure, validationError, pollWifi } = require("../../frame/wifi")
const { userMessage } = require("../../frame/errors")

/** 连续建连失败达到该次数后停止自动重连，等待用户主动重试。 */
const CONNECT_FAILURE_LIMIT = 3

function targetLabel(value) {
  const trimmed = String(value || "").trim()
  if (!trimmed) return ""
  return trimmed.includes(":") ? trimmed : `${trimmed}:8080`
}

Page({
  data: {
    step: "",
    hasHistory: false,
    address: "",
    targetLabel: "",
    busy: false,
    devices: [],
    message: "",
    error: "",
    connected: false,
    currentLabel: "",
    currentKind: "",
    wifi: null,
    wifiSummary: "",
    wifiBrief: "",
    wifiLoading: false,
    wifiBusy: false,
    wifiSsid: "",
    showPassword: false,
    wifiPassword: "",
    wifiError: "",
    wifiMessage: "",
    homeWifiMessage: "",
    keyboardBottom: 0,
  },

  onFrameStatus(session, status) {
    const update = updateInfo(status)
    this.setData({ firmwareHint: update.available ? update.label : "" })
  },

  openFirmware() {
    const session = workspace.current()
    if (!session) return
    session.openFirmware = true
    wx.switchTab({ url: "/pages/firmware/index" })
  },

  onLoad() {
    const saved = wx.getStorageSync("lastFrame") || {}
    const address = rememberedAddress(saved.identity)
    this.setData({ address, targetLabel: targetLabel(address) })
  },

  onShow() {
    live.observe(this, workspace, true)
    this.hidden = false
    if (!this.unsubscribe) {
      this.unsubscribe = workspace.subscribe((session) => {
        if (this.owner === session) {
          if (session) {
            const currentLabel = session.label()
            if (currentLabel !== this.data.currentLabel) this.setData({ currentLabel })
          }
          return
        }
        this.owner = session
        this.wifiToken = (this.wifiToken || 0) + 1
        if (!session) this.attempted = false
        const saved = wx.getStorageSync("lastFrame") || {}
        const address = rememberedAddress(session?.identity || saved.identity)
        this.setData({
          connected: !!session, currentKind: session ? session.link.kind : "",
          currentLabel: session ? session.label() : "", address, targetLabel: targetLabel(address),
          wifi: null, wifiLoading: false, wifiBusy: false, wifiMessage: "", wifiError: "",
          wifiSummary: "", wifiBrief: "", wifiSsid: "", wifiPassword: "", homeWifiMessage: "",
          step: "", devices: [], keyboardBottom: 0,
        })
      })
    }
    const current = workspace.current()
    this.owner = current
    const currentKind = current ? current.link.kind : ""
    this.setData({
      hasHistory: !!wx.getStorageSync("lastFrame"),
      connected: Boolean(current),
      currentLabel: current ? current.label() : "",
      currentKind,
    })
    // 回到连接页视为一次新的尝试：蓝牙关掉再打开后要能重新连上。
    this.connectFailures = 0
    if (currentKind === "bluetooth") this.loadDeviceWifi()
    if (!current && !this.attempted && wx.getStorageSync("lastFrame")) this.quickConnect()
  },

  /** 同一台相框先尝试已绑定的系统设备，失败后再验证上次的局域网地址。 */
  async quickConnect() {
    if (this.data.busy) return
    const attempt = this.attempt = {}
    this.attempted = true
    this.stopWatch()
    this.setData({ busy: true, error: "", message: "正在连接…" })
    const saved = wx.getStorageSync("lastFrame") || {}
    const address = rememberedAddress(saved.identity)
    const targets = []
    const current = workspace.current()
    if (current) targets.push(() => current)
    if (saved.deviceId && (!current || current.link.kind !== "bluetooth")) targets.push(() => FrameSession.bluetooth(saved))
    if (saved.identity && address && (!current || current.link.kind !== "wifi")) targets.push(() => FrameSession.wifi(address))
    try {
      for (const create of targets) {
        let next
        try {
          next = create()
          // 电池浅睡下蓝牙建连加首包读取常超过 3.5 秒；仅局域网探活保持 3.5 秒快失败。
          const status = await next.status(next.link.kind === "bluetooth" ? 8000 : 3500)
          if (saved.identity && status.identity !== saved.identity) throw new Error("设备不匹配")
          // 冷启动时用户可能已经切到图库，允许同一台相框完成后台重连。
          if (attempt !== this.attempt || workspace.current() !== current) {
            if (next !== current) await next.close()
            return
          }
          workspace.open(next)
          if (this.hidden) return
          this.setData({ connected: true, currentKind: next.link.kind, currentLabel: next.label(), step: "", message: "" })
          if (next.link.kind === "bluetooth") this.loadDeviceWifi()
          wx.showToast({ title: "相框已连接" })
          return
        } catch (error) {
          const kind = next ? next.link.kind : "init"
          console.warn("[connect] probe failed", kind, error.errCode || error.message || "unknown")
          if (next && next !== current) await next.close().catch(() => {})
        }
      }
      if (this.hidden || attempt !== this.attempt || workspace.current() !== current) return
      workspace.close()
      this.setData({ connected: false, currentKind: "", step: "bluetooth", message: "" })
    } finally {
      if (attempt === this.attempt) this.setData({ busy: false })
    }
    this.refresh()
  },

  openConnect() {
    if (this.data.busy) return
    this.attempt = null
    this.stopWatch()
    // 用户主动打开连接面板视为重试意图，清掉上一次的失败计数。
    this.connectFailures = 0
    this.setData({ hasHistory: !!wx.getStorageSync("lastFrame"), step: "connect", error: "", message: "", keyboardBottom: 0 })
  },

  /** 蓝牙关掉再打开后，用户点重试要能立刻重新连上。 */
  retryConnect() {
    this.stopWatch()
    this.connectFailures = 0
    this.setData({ error: "", message: "", busy: false })
    this.refresh()
  },

  choose(event) {
    const step = event.currentTarget.dataset.step
    this.connectFailures = 0
    this.setData({ step, error: "", message: "", keyboardBottom: 0 })
    if (step === "bluetooth") this.refresh()
    else this.stopWatch()
  },

  closeSheet() {
    if (this.data.busy || this.data.wifiBusy) return
    this.wifiToken = (this.wifiToken || 0) + 1
    this.stopWatch()
    this.setData({ step: "", error: "", message: "", keyboardBottom: 0 })
  },

  noop() {},

  onKeyboardHeight(event) {
    const height = Math.max(0, Math.round((event.detail && event.detail.height) || 0))
    this.setData({ keyboardBottom: height ? height + 12 : 0 })
  },

  editAddress(event) {
    const address = event.detail.value
    this.setData({ address, targetLabel: targetLabel(address), error: "" })
  },

  async connectWifi() {
    const address = this.data.address.trim()
    if (!address || this.data.busy) return
    const request = this.addressRequest = {}
    const previous = workspace.current()
    let session
    this.setData({ busy: true, error: "" })
    try {
      session = FrameSession.wifi(address)
      await session.status(3500)
      if (request !== this.addressRequest || previous !== workspace.current()) return
      rememberAddress(session.identity, address)
      workspace.open(session)
      this.setData({ step: "", keyboardBottom: 0 })
      wx.switchTab({ url: "/pages/compose/index" })
    } catch (error) {
      if (request === this.addressRequest && previous === workspace.current()) {
        this.setData({ error: userMessage(error, "没有连上相框，请检查网络后重试。") })
      }
    } finally {
      if (request === this.addressRequest) {
        this.addressRequest = null
        this.setData({ busy: false })
      }
      if (session && session !== workspace.current()) await session.close()
    }
  },

  onUnload() {
    if (this.coverCache) require("../../frame/thumb").removeFile(this.coverCache.path)
    this.onHide()
    if (this.unsubscribe) this.unsubscribe()
  },

  onHide() {
    live.detach(this)
    this.hidden = true
    this.brokenImages = null
    this.pick = (this.pick || 0) + 1
    this.addressRequest = null
    this.setData({ busy: false, wifiBusy: false, step: "", wifiPassword: "", homeWifiMessage: "" })
    this.wifiToken = (this.wifiToken || 0) + 1
    this.stopWatch()
    if (this.data.keyboardBottom) this.setData({ keyboardBottom: 0 })
  },

  async loadDeviceWifi(reportError = false) {
    const session = workspace.current()
    if (!session || session.link.kind !== "bluetooth") return null
    this.setData({ wifiLoading: true })
    try {
      const wifi = await session.wifiStatus()
      if (session !== workspace.current()) return null
      this.setData({
        wifi,
        wifiSummary: wifiSummary(wifi),
        wifiBrief: wifiBrief(wifi),
        wifiLoading: false,
      })
      return wifi
    } catch (error) {
      if (session !== workspace.current()) return null
      console.log("[wifi] status failed", error.message || error)
      const message = userMessage(error, "读取相框 Wi-Fi 失败，请检查连接后重试。")
      const brief = message.includes("暂不支持") ? "固件暂不支持" : "读取失败"
      this.setData({
        wifi: null,
        wifiSummary: brief,
        wifiBrief: brief,
        wifiLoading: false,
        wifiError: reportError ? message : "",
      })
      return null
    }
  },

  async openDeviceWifi() {
    const session = workspace.current()
    if (!session || session.link.kind !== "bluetooth") return
    const token = (this.wifiToken = (this.wifiToken || 0) + 1)
    this.setData({
      step: "deviceWifi",
      wifiError: "",
      wifiMessage: "",
      showPassword: false,
      wifiPassword: "",
      homeWifiMessage: "",
      keyboardBottom: 0,
    })
    const wifi = await this.loadDeviceWifi(true)
    if (token !== this.wifiToken || session !== workspace.current() || this.data.step !== "deviceWifi") return
    if (wifi) this.setData({ wifiSsid: wifi.ssid || "" })
  },

  editWifiSsid(event) {
    this.setData({ wifiSsid: event.detail.value, wifiError: "" })
  },

  togglePassword() {
    this.setData({ showPassword: !this.data.showPassword })
  },

  editWifiPassword(event) {
    this.setData({ wifiPassword: event.detail.value, wifiError: "" })
  },

  hideDeviceWifi(message = "") {
    if (this.data.step !== "deviceWifi") return
    this.wifiToken = (this.wifiToken || 0) + 1
    this.setData({
      step: "",
      wifiBusy: false,
      wifiError: "",
      wifiMessage: "",
      wifiPassword: "",
      keyboardBottom: 0,
      homeWifiMessage: message,
    })
  },

  async saveDeviceWifi() {
    const session = workspace.current()
    if (!session || session.link.kind !== "bluetooth" || this.data.wifiBusy) return
    const ssid = this.data.wifiSsid.trim()
    const password = this.data.wifiPassword
    const invalid = validationError(ssid, password)
    if (invalid) {
      this.setData({ wifiError: invalid })
      return
    }
    const token = (this.wifiToken = (this.wifiToken || 0) + 1)
    this.setData({ wifiBusy: true, wifiError: "", wifiMessage: "正在保存…" })
    try {
      await session.configureWifi(ssid, password)
      if (token !== this.wifiToken || session !== workspace.current()) return
      this.setData({ wifiMessage: "已保存，相框正在连接…", wifiError: "" })
      let lastStatus = null
      const status = await pollWifi(
        session,
        (next) => {
          lastStatus = next
          this.setData({ wifi: next, wifiSummary: wifiSummary(next), wifiBrief: wifiBrief(next) })
        },
        { cancelled: () => token !== this.wifiToken },
      )
      if (token !== this.wifiToken) return
      if (session !== workspace.current()) return
      if (status && status.connected && status.ip) {
        this.hideDeviceWifi(`已连接 ${status.ssid}，传图时自动使用 Wi-Fi`)
        return
      }
      this.setData({
        wifiMessage: "",
        wifiError: wifiFailure(status || lastStatus, { timedOut: !status }),
      })
    } catch (error) {
      if (token === this.wifiToken) {
        this.setData({ wifiError: userMessage(error, "保存 Wi-Fi 失败，请检查相框连接后重试。") })
      }
    } finally {
      if (token === this.wifiToken) this.setData({ wifiBusy: false })
    }
  },

  async refresh() {
    this.stopWatch()
    this.pick = (this.pick || 0) + 1
    this.setData({ error: "", devices: [], message: "正在查找相框。长按重刷键约两秒，只有一台时会直接进入。" })
    const watch = watchFrames((found) => {
      if (!found.length || this.hidden) return
      this.setData({ devices: found })
      if (found.length > 1) {
        this.pick += 1
        this.setData({ busy: false, message: "找到多台相框，请选择一台。" })
        return
      }
      const saved = wx.getStorageSync("lastFrame")
      if (saved && saved.deviceId && saved.deviceId !== found[0].deviceId) {
        this.setData({ message: "发现另一台相框，点击设备名称连接。" })
        return
      }
      // 连续失败后不再自动建连，避免设备不可达时反复打满蓝牙桥。
      if (!this.shouldRetryConnect()) {
        this.setData({ message: "连接相框失败，请检查蓝牙后手动重试。" })
        return
      }
      this.connectBluetooth(found[0], this.pick)
    })
    this.watch = watch
    try {
      await watch.ready
      if (this.watch !== watch) return
      await new Promise((resolve) => {
        this.finishWatch = resolve
        // 保护档每 5 秒广播一次，至少留出两个完整广播周期。
        this.watchTimer = setTimeout(resolve, 12000)
      })
      if (this.watch === watch && !this.data.devices.length) {
        this.setData({ message: "唤醒相框后重新查找。首次配对请长按重刷键两秒。" })
      }
    } catch (error) {
      if (this.watch === watch) this.setData({ error: bluetoothError(error) })
    } finally {
      if (this.watch === watch) this.stopWatch()
    }
  },

  async connectSelected(event) {
    const device = this.data.devices.find((item) => item.deviceId === event.currentTarget.dataset.id)
    if (device) await this.connectBluetooth(device)
  },

  async connectBluetooth(device, pick = this.pick) {
    if (this.data.busy) return
    console.log("[ble] pick", device.name, device.deviceId)
    this.setData({ busy: true, error: "", message: "正在连接相框…" })
    let session = null
    try {
      session = FrameSession.bluetooth(device)
      await session.status()
      // 页面已经隐藏或选中的设备已经变了：这次成功不算数，也不能清零失败计数。
      if (this.hidden || pick !== this.pick) {
        session.close()
        return
      }
      this.connectFailures = 0
      this.stopWatch()
      const paired = session
      workspace.open(paired)
      session = null
      this.setData({ step: "", connected: true, currentKind: "bluetooth", currentLabel: paired.label(), hasHistory: true, keyboardBottom: 0 })
      const wifi = await this.loadDeviceWifi()
      if (this.hidden || pick !== this.pick || workspace.current() !== paired) return
      if (wifi && wifi.configured === false) {
        wx.showModal({
          title: "相框已连接",
          content: "设置 Wi-Fi 可以加快传图，还能自动更新天气。也可以先通过蓝牙发送照片。",
          confirmText: "设置网络",
          cancelText: "先传照片",
          success: ({ confirm }) => {
            if (workspace.current() !== paired || this.hidden) return
            if (confirm) this.openDeviceWifi()
            else this.resumeCurrent()
          },
        })
      } else this.resumeCurrent()
    } catch (error) {
      if (session) session.close()
      console.error("[ble] connect failed", error.errCode || "", error.errMsg || error.message || error)
      // 页面已经隐藏或选中的设备已经变了：旧结果不能污染当前界面的提示与计数。
      if (this.hidden || pick !== this.pick) return
      this.setData({ error: bluetoothError(error), message: "" })
      this.connectFailures = (this.connectFailures || 0) + 1
    } finally {
      // 旧的一轮结束时不能把新一轮的 busy 清掉。
      if (!this.hidden && pick === this.pick) this.setData({ busy: false })
    }
  },

  /**
   * 失败后要不要继续自动重连。
   *
   * 设备不可达时每次扫描回调都会再试一次蓝牙建连，连续失败会把相框桥占满，
   * 也让真正的连接请求发不出去。这里限制连续失败次数，之后需要用户主动重连。
   */
  shouldRetryConnect() {
    return (this.connectFailures || 0) < CONNECT_FAILURE_LIMIT
  },

  stopWatch() {
    if (this.finishWatch) this.finishWatch()
    this.finishWatch = null
    clearTimeout(this.watchTimer)
    if (this.watch) this.watch.stop()
    this.watch = null
  },

  enterOffline() {
    this.attempt = null
    this.stopWatch()
    workspace.open(null)
    wx.switchTab({ url: "/pages/compose/index" })
  },

  resumeCurrent() {
    this.stopWatch()
    wx.switchTab({ url: "/pages/compose/index" })
  },

  enlargeCurrent() {
    const path = this.data.liveImage
    if (path) wx.previewImage({ current: path, urls: [path] })
  },

  retryCover() {
    if (this.data.coverLoading || !this.data.coverRetry) return
    this.coverFailures = 0
    this.portrait = null
    workspace.notify()
  },

  coverError(event) {
    if (event.currentTarget.dataset.path !== this.data.liveImage) return
    if (!this.brokenImages) this.brokenImages = new Set()
    this.brokenImages.add(this.data.liveImage)
    if (this.coverCache?.path === this.data.liveImage) {
      require("../../frame/thumb").removeFile(this.coverCache.path)
      this.coverCache = null
    }
    this.setData({ liveImage: "" })
    if (!this.hidden) {
      if (event.currentTarget.dataset.path === this.portrait?.small) this.coverFailures++
      this.portrait = null
      workspace.notify()
    }
  },

  locateCurrent() {
    const session = workspace.current()
    if (!session) return this.data.liveImage ? this.enlargeCurrent() : this.openConnect()
    if (!this.data.diskBusy) session.focusFrame = this.data.livePending || this.data.liveCurrent
    this.openQuickGallery()
  },

  openQuickGallery() {
    this.stopWatch()
    wx.switchTab({ url: "/pages/gallery/index" })
  },
})

function bluetoothError(error) {
  const message = error.errMsg || error.message || ""
  if (/Unreachable|Could not (read|write) characteristic|Could not pair/i.test(message)) {
    return "蓝牙通道不可用。若刚恢复出厂，请先在系统蓝牙中移除旧相框设备，再长按重刷键 2 秒并重新查找。"
  }
  if (message.includes("auth deny") || message.includes("authorize")) return "请允许使用蓝牙后再查找相框"
  if (message.includes("location")) return "请打开定位后再查找相框"
  if (error.errCode === 10001 || message.includes("not available")) return "请先打开手机蓝牙"
  if (error.errCode === 10002 || /timeout|超时|未发现/.test(message)) {
    return "请靠近相框，短按按键唤醒后重试。首次配对请长按重刷键 2 秒。"
  }
  return userMessage(error, "未找到相框，请确认供电和手机蓝牙后重试。")
}
