const { FrameSession, rememberAddress, rememberedAddress } = require("../../frame/session")
const { watchFrames } = require("../../frame/link")
const workspace = require("../../frame/workspace")
const { wifiSummary, wifiFailure, validationError, pollWifi, activateWifi } = require("../../frame/wifi")

function targetLabel(value) {
  const trimmed = String(value || "").trim()
  if (!trimmed) return ""
  return trimmed.includes(":") ? trimmed : `${trimmed}:8080`
}

Page({
  data: {
    step: "",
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
    wifiLoading: false,
    wifiBusy: false,
    wifiSsid: "",
    wifiPassword: "",
    wifiError: "",
    wifiMessage: "",
    keyboardBottom: 0,
  },

  onLoad() {
    const address = rememberedAddress()
    this.setData({ address, targetLabel: targetLabel(address) })
  },

  onShow() {
    const current = workspace.current()
    const currentKind = current && current.link.kind === "bluetooth" ? "bluetooth" : ""
    this.setData({
      connected: Boolean(current),
      currentLabel: current ? current.label() : "",
      currentKind,
    })
    if (currentKind) this.loadDeviceWifi()
  },

  choose(event) {
    const step = event.currentTarget.dataset.step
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
    this.setData({ address, targetLabel: targetLabel(address) })
  },

  async connectWifi() {
    const address = this.data.address.trim()
    if (!address) return
    this.setData({ busy: true, error: "" })
    try {
      const session = FrameSession.wifi(address)
      await session.status()
      rememberAddress(address)
      workspace.open(session)
      this.setData({ step: "", keyboardBottom: 0 })
      wx.switchTab({ url: "/pages/compose/index" })
    } catch (error) {
      this.setData({ error: error.message || "没有连上相框" })
    } finally {
      this.setData({ busy: false })
    }
  },

  onUnload() {
    this.stopWatch()
  },

  onHide() {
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
      this.setData({ wifi, wifiSummary: wifiSummary(wifi), wifiLoading: false })
      return wifi
    } catch (error) {
      console.log("[wifi] status failed", error.message || error)
      const message = error.message || "读取相框 Wi-Fi 失败"
      this.setData({
        wifiSummary: message.includes("暂不支持") ? "固件暂不支持" : "读取失败",
        wifiLoading: false,
        wifiError: reportError ? message : "",
      })
      return null
    }
  },

  async openDeviceWifi() {
    this.setData({
      step: "deviceWifi",
      wifiError: "",
      wifiMessage: "",
      wifiPassword: "",
      keyboardBottom: 0,
    })
    const wifi = await this.loadDeviceWifi(true)
    if (wifi) this.setData({ wifiSsid: wifi.ssid || "" })
  },

  editWifiSsid(event) {
    this.setData({ wifiSsid: event.detail.value, wifiError: "" })
  },

  editWifiPassword(event) {
    this.setData({ wifiPassword: event.detail.value, wifiError: "" })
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
      if (token !== this.wifiToken) return
      this.setData({ wifiMessage: "已保存，相框正在连接…", wifiError: "" })
      let lastStatus = null
      const status = await pollWifi(
        session,
        (next) => {
          lastStatus = next
          this.setData({ wifi: next, wifiSummary: wifiSummary(next) })
        },
        { cancelled: () => token !== this.wifiToken },
      )
      if (token !== this.wifiToken) return
      if (status && status.connected) {
        this.setData({
          wifiError: "",
          wifiMessage: `相框已连上 ${status.ssid}${status.ip ? " · " + status.ip : ""}，正在切换到 Wi-Fi…`,
        })
        try {
          const next = await activateWifi(status.ip)
          if (token !== this.wifiToken) return
          this.setData({ connected: true, currentKind: "wifi", currentLabel: next.label(), step: "", wifiMessage: "" })
          wx.showToast({ title: "已切换到 Wi-Fi", icon: "success" })
        } catch (error) {
          if (token === this.wifiToken) this.setData({ wifiMessage: "", wifiError: error.message })
        }
        return
      }
      this.setData({
        wifiMessage: "",
        wifiError: wifiFailure(status || lastStatus, { timedOut: !status }),
      })
    } catch (error) {
      if (token === this.wifiToken) this.setData({ wifiError: error.message || "保存 Wi-Fi 失败" })
    } finally {
      this.setData({ wifiBusy: false })
    }
  },

  async switchDeviceWifi() {
    const session = workspace.current()
    const wifi = this.data.wifi
    if (!session || session.link.kind !== "bluetooth" || this.data.wifiBusy) return
    if (!wifi || !wifi.ip) {
      this.setData({ wifiError: "相框还没有上报 Wi-Fi IP" })
      return
    }
    const token = (this.wifiToken = (this.wifiToken || 0) + 1)
    this.setData({ wifiBusy: true, wifiError: "", wifiMessage: "正在切换到 Wi-Fi…" })
    try {
      const next = await activateWifi(wifi.ip)
      if (token !== this.wifiToken) return
      this.setData({ connected: true, currentKind: "wifi", currentLabel: next.label(), step: "", wifiMessage: "" })
      wx.showToast({ title: "已切换到 Wi-Fi", icon: "success" })
    } catch (error) {
      if (token === this.wifiToken) this.setData({ wifiMessage: "", wifiError: error.message })
    } finally {
      this.setData({ wifiBusy: false })
    }
  },

  async refresh() {
    this.stopWatch()
    this.pick = (this.pick || 0) + 1
    this.setData({ devices: [], message: "正在查找相框。长按重刷键约两秒，只有一台时会直接进入。" })
    const watch = watchFrames((found) => {
      this.setData({ devices: found })
      if (found.length > 1) {
        this.pick += 1
        this.setData({ message: "找到多台相框，请选择一台。" })
        return
      }
      this.connectBluetooth(found[0], this.pick)
    })
    this.watch = watch
    try {
      await watch.ready
      await new Promise((resolve) => {
        this.watchTimer = setTimeout(resolve, 8000)
      })
      if (!this.data.devices.length) {
        this.setData({ message: "没有找到相框。长按重刷键约两秒后再试。系统蓝牙还连着它时先断开，否则相框不会再广播。" })
      }
    } catch (error) {
      this.setData({ error: bluetoothError(error) })
    } finally {
      this.stopWatch()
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
      if (pick !== this.pick) {
        session.close()
        return
      }
      this.stopWatch()
      workspace.open(session)
      session = null
      this.setData({ step: "", keyboardBottom: 0 })
      wx.switchTab({ url: "/pages/compose/index" })
    } catch (error) {
      if (session) session.close()
      console.error("[ble] connect failed", error.errCode || "", error.errMsg || error.message || error)
      this.setData({ error: error.message || "蓝牙连接失败" })
    } finally {
      this.setData({ busy: false })
    }
  },

  stopWatch() {
    clearTimeout(this.watchTimer)
    if (this.watch) this.watch.stop()
    this.watch = null
  },

  enterOffline() {
    this.stopWatch()
    workspace.open(null)
    wx.switchTab({ url: "/pages/compose/index" })
  },

  resumeCurrent() {
    this.stopWatch()
    wx.switchTab({ url: "/pages/compose/index" })
  },

  openQuickGallery() {
    this.stopWatch()
    wx.switchTab({ url: "/pages/gallery/index" })
  },
})

function bluetoothError(error) {
  const message = error.errMsg || error.message || ""
  if (message.includes("auth deny") || message.includes("authorize")) return "请允许使用蓝牙后再查找相框"
  if (message.includes("location")) return "请打开定位后再查找相框"
  if (error.errCode === 10001 || message.includes("not available")) return "请先打开手机蓝牙"
  return message || "没有找到相框"
}
