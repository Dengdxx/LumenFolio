const live = require("../../frame/live")
const { durationLabel, chooseDuration } = require("../../frame/duration")
const { forgetDeviceThumbs } = require("../../frame/thumb")
const { forgetAddress } = require("../../frame/session")
const workspace = require("../../frame/workspace")
const { inspectFirmware } = require("../../frame/protocol")
const { release, updateInfo, loadFirmware } = require("../../frame/firmware")
const { wifiSummary, wifiFailure, validationError, standbyInfo, usbDiskInfo, pollWifi } = require("../../frame/wifi")
const { userMessage } = require("../../frame/errors")

Page({
  data: {
    connected: false,
    playlist: null,
    playlistError: "",
    playlistBusy: false,
    connectionKind: "",
    connectionLabel: "",
    wifi: null,
    wifiSummary: "",
    standbyMode: null,
    standbyShort: "",
    standbyDesc: "",
    usbDiskMode: null,
    usbDiskShort: "",
    usbDiskDesc: "",
    usbDiskState: "",
    usbDiskStateLabel: "",
    usbDiskMessage: "",
    usbDiskError: "",
    usbBusy: false,
    wifiSsid: "",
    showPassword: false,
    wifiPassword: "",
    wifiBusy: false,
    wifiError: "",
    wifiMessage: "",
    wifiEditorOpen: false,
    keyboardBottom: 0,
    currentVersion: "",
    release,
    update: {},
    selected: "",
    version: "",
    progress: "",
    error: "",
    resetBusy: false,
    resetMessage: "",
    resetError: "",
    busy: false,
    upgradeBlocked: false,
    upgradeBlockReason: "",
    openSection: "",
    deviceName: "",
    deviceNameDraft: "",
    deviceNameEditing: false,
    deviceNameBusy: false,
    deviceNameError: "",
    deviceNameMessage: "",
    footerText: "Rev 0.5.2 Designed by HankW & Dengdxx",
  },

  onShow() {
    live.observe(this, workspace)
  },

  bindSession(session) {
    this.pageSession = session
    const connectionKind = session ? session.link.kind : ""
    this.setData({
      connected: Boolean(session),
      connectionKind,
      connectionLabel: session ? session.label() : "",
      currentVersion: session && session.lastStatus ? session.lastStatus.version || "" : "",
    })
    if (this.owner !== session) {
      this.owner = session
      this.image = null
      this.setData({
        selected: "", version: "", progress: "", error: "",
        wifi: null, wifiSsid: "", wifiSummary: "", wifiMessage: "",
        usbDiskMode: null, usbDiskShort: "", usbDiskDesc: "", usbDiskState: "",
        usbDiskStateLabel: "", usbDiskMessage: "", usbDiskError: "", usbBusy: false,
      })
    }
    if (!session) {
      this.wifiToken = (this.wifiToken || 0) + 1
      this.setData({
        wifi: null,
        playlist: null,
        wifiEditorOpen: false,
        wifiBusy: false,
        wifiPassword: "",
        wifiError: "",
        wifiMessage: "",
        usbDiskMode: null,
        usbDiskShort: "",
        usbDiskDesc: "",
        usbDiskState: "",
        usbDiskStateLabel: "",
        usbDiskMessage: "",
        usbDiskError: "",
        usbBusy: false,
        keyboardBottom: 0,
      })
      this.applyWifi(null, {
        error: "",
        wifiSummary: "",
        wifiError: "",
        wifiMessage: "",
        usbDiskMode: null,
        usbDiskShort: "",
        usbDiskDesc: "",
        usbDiskState: "",
        usbDiskStateLabel: "",
        usbDiskMessage: "",
        usbDiskError: "",
        usbBusy: false,
        wifiEditorOpen: false,
        wifiPassword: "",
        keyboardBottom: 0,
      })
      this.refreshUpgradeLock(null)
      return
    }
    this.setData({ playlist: null, playlistError: "", resetMessage: "" })
    this.syncPlaylist()
    if (session.openFirmware) {
      session.openFirmware = false
      this.setData({ openSection: "ota" }, () => wx.pageScrollTo({ selector: "#ota", duration: 200 }))
    }
    if (connectionKind === "bluetooth") this.loadWifi()
    else {
      this.applyWifi(null, {
        wifiSummary: "",
        wifiError: "",
        wifiMessage: "",
        wifiEditorOpen: false,
        wifiPassword: "",
        keyboardBottom: 0,
      })
    }
    this.refreshUpgradeLock(session.lastStatus)
  },

  onUnload() {
    live.detach(this)
    clearTimeout(this.usbTimer)
    this.wifiToken = (this.wifiToken || 0) + 1
    if (this.unsubscribe) this.unsubscribe()
  },

  onHide() {
    live.detach(this)
    clearTimeout(this.usbTimer)
    this.pageSession = null
    this.playlistTicket = (this.playlistTicket || 0) + 1
    this.wifiToken = (this.wifiToken || 0) + 1
    this.resetToken = (this.resetToken || 0) + 1
    if (this.data.resetMessage || this.data.resetError || this.data.resetBusy ||
        this.data.wifiEditorOpen || this.data.wifiBusy || this.data.wifiPassword ||
        this.data.wifiError || this.data.wifiMessage || this.data.usbDiskMessage ||
        this.data.usbDiskError || this.data.usbBusy || this.data.keyboardBottom) {
      this.setData({
        resetMessage: "",
        resetError: "",
        resetBusy: false,
        wifiEditorOpen: false,
        wifiBusy: false,
        wifiPassword: "",
        wifiError: "",
        wifiMessage: "",
        usbDiskMode: null,
        usbDiskShort: "",
        usbDiskDesc: "",
        usbDiskState: "",
        usbDiskStateLabel: "",
        usbDiskMessage: "",
        usbDiskError: "",
        usbBusy: false,
        keyboardBottom: 0,
      })
    }
  },

  goConnect() {
    wx.switchTab({ url: "/pages/connect/index" })
  },

  upgradeLockReason(status = this.pageSession?.lastStatus) {
    if (!this.pageSession) return "未连接相框"
    if (this.data.busy) return "正在升级，请等待完成"
    if (this.data.resetBusy) return "正在恢复出厂"
    if (this.data.wifiBusy) return "正在修改 Wi-Fi 或待机设置"
    if (this.data.usbBusy) return "正在切换 USB 连接模式"
    if (this.data.playlistBusy) return "正在同步轮播设置"
    if (this.data.deviceNameBusy) return "正在保存设备名称"
    if (this.data.diskBusy || live.diskBusy(status)) return "电脑正在管理 SD 卡，请先在电脑上安全弹出"
    if (status?.phase && status.phase !== "idle") return "相框正在执行固件任务"
    if (status?.pending_verify) return "相框正在验证新固件"
    if (status?.display_state === "busy") return "相框正在刷新画面"
    if (status?.weather_busy) return "相框正在更新天气"
    if (status?.pending_frame) return "相框有待处理画面"
    if (["protect", "shutdown"].includes(status?.power_mode) &&
        !["charging", "full"].includes(status?.charge)) return "相框电量过低，请接通电源"
    return ""
  },

  refreshUpgradeLock(status) {
    const reason = this.upgradeLockReason(status)
    if (this.data.upgradeBlocked !== Boolean(reason) || this.data.upgradeBlockReason !== reason) {
      this.setData({ upgradeBlocked: Boolean(reason), upgradeBlockReason: reason })
    }
  },

  onFrameStatus(session, status, wasLocked) {
    if (session !== this.pageSession) this.bindSession(session)
    const deviceName = status?.device_name || status?.project || "LumenFolio"
    const nameUpdate = this.data.deviceNameEditing ? {} : { deviceNameDraft: deviceName }
    this.setData({ currentVersion: status?.version || "", update: updateInfo(status), deviceName, ...nameUpdate })
    if (this.data.diskBusy) {
      clearTimeout(this.usbTimer)
      this.usbTimer = null
      this.playlistTicket = (this.playlistTicket || 0) + 1
      if (this.data.playlistBusy) this.setData({ playlistBusy: false })
    } else if (session && wasLocked && session === this.pageSession && !this.data.playlistBusy) {
      this.syncPlaylist()
      if (this.data.openSection === "usb") this.loadWifi()
    }
    this.refreshUpgradeLock(status)
    if (!status) {
      this.setData({ deviceInfo: [] })
      return
    }
    const deviceInfo = [
      ["固件版本", status.version || "未知"],
      ["屏幕", "1200 × 1600 · 六色电子纸"],
      ["连接", session.link.kind === "bluetooth" ? "蓝牙" : "Wi-Fi"],
      ["相框时间", status.rtc ? new Date(status.rtc * 1000).toLocaleString() : "等待校时"],
      ["供电", status.charge === "charging" ? "充电中" : status.charge === "full" ? "已充满" : "电池供电"],
      ["存储", this.data.diskBusy ? "电脑占用" : status.mounted === false ? "未挂载" : status.mounted ? "已挂载" : "未知"],
    ]
    this.setData({ deviceInfo })
  },

  editDeviceName() {
    if (this.data.connectionKind !== "bluetooth") {
      this.setData({ deviceNameError: "设备改名需通过蓝牙连接相框" })
      return
    }
    this.setData({
      deviceNameEditing: true,
      deviceNameDraft: this.data.deviceName,
      deviceNameError: "",
      deviceNameMessage: "",
    })
  },

  changeDeviceName(event) {
    this.setData({ deviceNameDraft: event.detail.value, deviceNameError: "" })
  },

  cancelDeviceName() {
    this.setData({
      deviceNameEditing: false,
      deviceNameDraft: this.data.deviceName,
      deviceNameError: "",
    })
  },

  async saveDeviceName() {
    const session = this.pageSession
    if (!session || this.data.deviceNameBusy) return
    const name = String(this.data.deviceNameDraft || "").trim()
    if (!name) {
      this.setData({ deviceNameError: "设备名称不能为空" })
      return
    }
    this.setData({ deviceNameBusy: true, deviceNameError: "", deviceNameMessage: "" })
    this.refreshUpgradeLock()
    try {
      const saved = await session.renameDevice(name)
      if (session !== this.pageSession) return
      this.setData({
        deviceName: saved,
        deviceNameDraft: saved,
        deviceNameEditing: false,
        deviceNameMessage: "设备名称已更新，蓝牙名称与 TF 卷标已同步。",
      })
    } catch (error) {
      if (session !== this.pageSession) return
      this.setData({ deviceNameError: userMessage(error, "修改设备名称失败，请检查相框连接后重试。") })
    } finally {
      if (session === this.pageSession) {
        this.setData({ deviceNameBusy: false })
        this.refreshUpgradeLock()
      }
    }
  },

  copyDiagnostics() {
    const status = workspace.current()?.lastStatus
    if (!status) return
    // 仅复制诊断白名单，避免带出照片名、设备标识、地址和凭据。
    const keys = ["version", "reset_reason", "display_state", "display_result", "power_mode",
      "battery_mv", "battery_percent", "charge", "mounted", "storage_generation", "usb_state", "usb_error", "last_error"]
    const lines = keys.filter(key => status[key] != null).map(key => key + "=" + status[key])
    wx.setClipboardData({ data: ["LumenFolio", ...lines].join("\n") })
  },

  toggleSection(event) {
    const section = event.currentTarget.dataset.section
    const next = this.data.openSection === section ? "" : section
    this.setData({ openSection: next })
    clearTimeout(this.usbTimer)
    if (next === "usb" && this.pageSession) this.loadWifi()
    if (next === "info" && this.pageSession) this.pageSession.liveStatus().catch(() => {})
    if (next === "ota" && this.pageSession && !this.data.busy) this.pageSession.liveStatus().catch(() => {})
  },

  noop() {},

  onKeyboardHeight(event) {
    const height = Math.max(0, Math.round((event.detail && event.detail.height) || 0))
    this.setData({ keyboardBottom: height ? height + 12 : 0 })
  },

  applyWifi(wifi, extra = {}) {
    const standby = standbyInfo(wifi)
    const usb = usbDiskInfo(wifi)
    this.setData({
      wifi,
      wifiSummary: wifi ? wifiSummary(wifi) : "",
      standbyMode: standby.mode,
      standbyShort: standby.short,
      standbyDesc: standby.desc,
      usbDiskMode: usb.mode,
      usbDiskShort: usb.short,
      usbDiskDesc: usb.desc,
      usbDiskState: usb.state,
      usbDiskStateLabel: usb.stateLabel,
      usbDiskMessage: usb.message,
      usbDiskError: usb.error,
      ...extra,
    })
    clearTimeout(this.usbTimer)
    // 仅在展开的磁盘设置中跟踪异步握手与安全弹出，避免后台持续占用 BLE。
    if (this.data.openSection === "usb" && this.pageSession && !this.data.diskBusy &&
        (usb.mode === 1 || usb.state === "ejecting" || usb.state === "connected")) {
      this.usbTimer = setTimeout(() => {
        if (this.pageSession && !this.data.usbBusy) this.loadWifi()
      }, 3000)
    }
  },

  async syncPlaylist(rule) {
    const session = workspace.current()
    if (!session || this.data.diskBusy) return
    const ticket = this.playlistTicket = (this.playlistTicket || 0) + 1
    this.setData({ playlistBusy: true, playlistError: "" })
    this.refreshUpgradeLock()
    try {
      const playlist = await session.playlist(rule)
      if (session !== workspace.current() || ticket !== this.playlistTicket) return
      this.setData({ playlist, duration: durationLabel(playlist.minutes) })
    } catch (error) {
      if (ticket === this.playlistTicket) {
        this.setData({
          playlistError: userMessage(error, "读取相框设置失败，请检查连接后重试。"),
          playlist: this.data.playlist,
        })
      }
    } finally {
      if (ticket === this.playlistTicket) {
        this.setData({ playlistBusy: false })
        this.refreshUpgradeLock()
      }
    }
  },

  togglePlaylist(event) {
    this.syncPlaylist({ enabled: event.detail.value, minutes: this.data.playlist.minutes })
  },

  chooseDefault() {
    if (!this.data.diskBusy && !this.data.playlistBusy && !this.data.busy) chooseDuration(false, (minutes) => {
      this.syncPlaylist({ enabled: this.data.playlist.enabled, minutes })
    })
  },

  async selectStandbyMode(event) {
    const mode = Number(event.currentTarget.dataset.mode)
    const session = workspace.current()
    if (!session || session.link.kind !== "bluetooth" || this.data.wifiBusy || this.data.busy || ![0, 1, 2].includes(mode)) return
    if (mode === this.data.standbyMode) return
    this.setData({ wifiBusy: true, wifiError: "" })
    this.refreshUpgradeLock()
    try {
      const wifi = await session.wireless(`standby=${mode}`)
      if (session === workspace.current()) this.applyWifi(wifi)
    } catch (error) {
      this.setData({ wifiError: userMessage(error, "切换蓝牙待机模式失败，请稍后重试。") })
    } finally {
      this.setData({ wifiBusy: false })
      this.refreshUpgradeLock()
    }
  },

  async selectUsbDiskMode(event) {
    const mode = Number(event.currentTarget.dataset.mode)
    const session = workspace.current()
    if (!session || session.link.kind !== "bluetooth" || this.data.usbBusy || this.data.busy || ![0, 1].includes(mode)) return
    if (mode === this.data.usbDiskMode) return
    clearTimeout(this.usbTimer)
    this.usbTimer = null
    const token = (this.wifiToken = (this.wifiToken || 0) + 1)
    this.setData({ usbBusy: true, usbDiskError: "", usbDiskMessage: "" })
    this.refreshUpgradeLock()
    try {
      const wifi = await session.wireless(`usb_disk=${mode}`)
      if (token !== this.wifiToken || session !== workspace.current()) return
      const info = usbDiskInfo(wifi)
      let message = ""
      if (mode === 0 && (info.state === "connected" || info.state === "ejecting")) {
        message = "设置已保存，请先在电脑上安全弹出磁盘。"
      } else if (mode === 1) {
        message = "已开启，连接电脑后会先确认 USB 握手。"
      }
      this.applyWifi(wifi, { usbDiskMessage: message || info.message })
    } catch (error) {
      this.setData({ usbDiskError: userMessage(error, "切换 USB 连接模式失败，请稍后重试。") })
    } finally {
      this.setData({ usbBusy: false })
      this.refreshUpgradeLock()
    }
  },

  async loadWifi() {
    const token = this.wifiToken
    const session = workspace.current()
    if (!session || session.link.kind !== "bluetooth" || this.data.usbBusy || this.data.diskBusy) return
    try {
      const wifi = await session.wifiStatus()
      if (this.data.wifiEditorOpen) return
      if (token !== this.wifiToken || session !== workspace.current()) return
      this.applyWifi(wifi, {
        wifiSsid: wifi.ssid || "",
        wifiError: "",
      })
    } catch (error) {
      if (token !== this.wifiToken || session !== workspace.current()) return
      this.applyWifi(null, {
        wifiSummary: "",
        wifiError: userMessage(error, "读取相框 Wi-Fi 失败，请检查连接后重试。"),
      })
    }
  },

  openWifiEditor() {
    const session = workspace.current()
    if (!session || session.link.kind !== "bluetooth" || this.data.wifiBusy || this.data.busy) return
    this.setData({
      wifiEditorOpen: true,
      showPassword: false,
      wifiSsid: (this.data.wifi && this.data.wifi.ssid) || this.data.wifiSsid || "",
      wifiPassword: "",
      wifiError: "",
      wifiMessage: "",
      keyboardBottom: 0,
    })
  },

  closeWifiEditor() {
    if (!this.data.wifiEditorOpen || this.data.wifiBusy) return
    this.wifiToken = (this.wifiToken || 0) + 1
    this.setData({
      wifiEditorOpen: false,
      wifiSsid: (this.data.wifi && this.data.wifi.ssid) || "",
      wifiPassword: "",
      wifiError: "",
      wifiMessage: "",
      keyboardBottom: 0,
    })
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

  async saveWifi() {
    const session = workspace.current()
    if (!session || session.link.kind !== "bluetooth" || this.data.wifiBusy || this.data.busy) return
    const ssid = this.data.wifiSsid.trim()
    const password = this.data.wifiPassword
    const invalid = validationError(ssid, password)
    if (invalid) {
      this.setData({ wifiError: invalid })
      return
    }
    const token = (this.wifiToken = (this.wifiToken || 0) + 1)
    this.setData({ wifiBusy: true, wifiError: "", wifiMessage: "正在保存…" })
    this.refreshUpgradeLock()
    try {
      await session.configureWifi(ssid, password)
      if (token !== this.wifiToken) return
      this.setData({ wifiMessage: "已保存，相框正在连接…", wifiError: "" })
      let lastStatus = null
      const status = await pollWifi(
        session,
        (next) => {
          lastStatus = next
          this.applyWifi(next)
        },
        { cancelled: () => token !== this.wifiToken },
      )
      if (token !== this.wifiToken || session !== workspace.current()) return
      if (status && status.connected && status.ip) {
        this.setData({
          wifiEditorOpen: false,
          wifiSsid: status.ssid || ssid,
          wifiPassword: "",
          wifiError: "",
          wifiMessage: `已连接 ${status.ssid}，传图时自动使用 Wi-Fi`,
          keyboardBottom: 0,
        })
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
      if (token === this.wifiToken) {
        this.setData({ wifiBusy: false })
        this.refreshUpgradeLock()
      }
    }
  },

  chooseLocal() {
    if (this.data.upgradeBlocked || this.data.diskBusy || this.data.liveBusy) return
    const owner = workspace.current()
    wx.chooseMessageFile({
      count: 1,
      type: "file",
      extension: ["bin"],
      success: (result) => {
        const file = result.tempFiles && result.tempFiles[0]
        if (!file) return
        wx.getFileSystemManager().readFile({
          filePath: file.path,
          success: (read) => {
            if (owner && owner === workspace.current() && !this.data.busy) this.useImage(read.data, file.name)
          },
          fail: () => this.setData({ error: "这个固件文件无法读取" }),
        })
      },
    })
  },

  useImage(data, name) {
    try {
      const firmware = inspectFirmware(data)
      this.image = data
      this.setData({ selected: name, version: firmware.version, progress: "", error: "" })
    } catch (error) {
      this.image = null
      this.setData({ selected: "", version: "", error: "文件校验失败，请选择适用于此相框的 LumenFolio.bin。" })
    }
  },

  confirmUpgrade(event) {
    const bundled = event.currentTarget.dataset.source === "bundled"
    const session = workspace.current()
    const image = this.image
    if (!session || this.data.upgradeBlocked || this.data.diskBusy || this.data.liveBusy) return
    if (bundled ? !updateInfo(session.lastStatus).available : !image) return
    const version = bundled ? (release.name || release.version) : this.data.version
    wx.showModal({
      title: "确认升级",
      content: `升级到 ${version}。升级期间保持相框供电和小程序打开。`,
      confirmText: "开始升级",
      success: (result) => { if (result.confirm && session === workspace.current() && image === this.image) this.upgrade(bundled) },
    })
  },

  confirmFactoryReset() {
    const session = workspace.current()
    if (!session || session.link.kind !== "bluetooth" || this.data.resetBusy) return
    if (this.data.diskBusy) {
      wx.showToast({ title: "请先在电脑上安全弹出相框磁盘", icon: "none" })
      return
    }
    if (this.data.busy || this.data.wifiBusy) {
      wx.showToast({ title: "请等待当前操作完成后再试", icon: "none" })
      return
    }
    wx.showModal({
      title: "恢复出厂",
      content: `目标相框 ${session.identity || this.data.connectionLabel}。将恢复全部设备设置默认值，删除普通照片，清空小组件内容并保留空白模板与和风天气凭据，清除天气位置确认。请先备份照片，完成后需重新配网。`,
      confirmText: "继续",
      success: (first) => {
        if (!first.confirm) return
        wx.showModal({
          title: "再次确认恢复出厂",
          content: "警告：照片和组件内容将永久删除，配对和网络设置会清除。已备份并确认清除吗？",
          confirmText: "确认清除",
          confirmColor: "#D94F3D",
          success: (second) => { if (second.confirm) this.factoryReset(session) },
        })
      },
    })
  },

  async factoryReset(session) {
    if (session !== workspace.current()) {
      wx.showToast({ title: "连接已变化，请重新确认", icon: "none" })
      return
    }
    if (!session || session.link.kind !== "bluetooth" || this.data.resetBusy ||
        this.data.busy || this.data.wifiBusy || this.data.diskBusy) return
    const token = (this.resetToken = (this.resetToken || 0) + 1)
    this.setData({ resetBusy: true, resetError: "", resetMessage: "正在恢复出厂，相框即将重启…" })
    this.refreshUpgradeLock()
    try {
      await session.factoryReset()
      forgetDeviceThumbs(session.identity)
      forgetAddress(session.identity)
      require("../../frame/gallery-cache").forgetGallery(session.identity)
      // 只有设备明确回复 rebooting 才清理记忆；页面离开不应阻止清理。
      const saved = wx.getStorageSync("lastFrame")
      if (saved && saved.identity === session.identity) {
        wx.removeStorageSync("lastFrame")
        wx.removeStorageSync("lumenfolio-frame")
      }
      if (session !== workspace.current() && workspace.current()) return
      if (session === workspace.current()) workspace.close()
      if (token !== this.resetToken) return
      this.setData({
        resetMessage: "相框已接受恢复出厂请求。重启后请在系统蓝牙中忽略旧设备，长按重刷键 2 秒重新配对，再配置 Wi-Fi。",
        wifi: null,
        wifiSummary: "",
        wifiBrief: "",
        wifiSsid: "",
        wifiPassword: "",
        wifiError: "",
        wifiMessage: "",
        wifiEditorOpen: false,
        keyboardBottom: 0,
      })
      wx.showToast({ title: "已提交恢复出厂", icon: "none" })
    } catch (error) {
      if (session === workspace.current() && token === this.resetToken) {
        this.setData({
          resetMessage: "",
          resetError: userMessage(error, "恢复出厂失败，请检查相框连接后重试。"),
        })
      }
    } finally {
      if (token === this.resetToken) {
        this.setData({ resetBusy: false })
        this.refreshUpgradeLock()
      }
    }
  },

  async upgrade(bundled) {
    if (this.data.upgradeBlocked || this.data.diskBusy || this.data.liveBusy) return
    const session = workspace.current()
    if (!session) return
    this.setData({ busy: true, error: "", progress: bundled ? "正在加载并校验固件…" : "正在检查相框…" })
    this.refreshUpgradeLock()
    try {
      const image = bundled ? await loadFirmware() : this.image
      if (session !== workspace.current()) throw new Error("连接已变化，请重新选择相框")
      const version = await session.upgrade(image, progress => {
        if (session === workspace.current()) this.setData({ progress })
      }, bundled ? release : null)
      if (session !== workspace.current()) return
      this.image = null
      this.setData({ selected: "", version: "", currentVersion: version, progress: `新固件 ${version} 已启动并确认` })
    } catch (error) {
      if (session !== workspace.current()) return
      this.setData({ progress: "", error: userMessage(error, "升级没有完成，请保持相框供电后重试。") })
    } finally {
      this.setData({ busy: false })
      this.refreshUpgradeLock()
    }
  },
})
