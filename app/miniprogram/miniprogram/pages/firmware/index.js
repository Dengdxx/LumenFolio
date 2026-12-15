const { durationLabel, chooseDuration } = require("../../frame/duration")
const workspace = require("../../frame/workspace")
const { formatBytes, inspectFirmware } = require("../../frame/protocol")
const firmwareCloud = require("../../frame/firmware")
const { wifiSummary, wifiFailure, validationError, standbyInfo, pollWifi } = require("../../frame/wifi")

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
    wifiSsid: "",
    wifiPassword: "",
    wifiBusy: false,
    wifiError: "",
    wifiMessage: "",
    files: [],
    selected: "",
    version: "",
    progress: "",
    error: "",
    cloud: "",
    sd: "",
    sdMounted: false,
    sdLoading: false,
    sdError: "",
    resetBusy: false,
    resetMessage: "",
    busy: false,
    openSection: "",
    footerText: "Rev 0.3.0 Designed by HankW & Dengdxx",
  },

  onShow() {
    const session = workspace.current()
    this.pageSession = session
    const connectionKind = session ? session.link.kind : ""
    this.setData({ connected: Boolean(session), connectionKind, connectionLabel: session ? session.label() : "" })
    if (!session) {
      this.applyWifi(null, {
        error: "", wifiSummary: "", wifiError: "", wifiMessage: "",
        sd: "", sdMounted: false, sdLoading: false, sdError: "",
      })
      return
    }
    this.setData({ playlist: null, playlistError: "", sdError: "" })
    this.syncPlaylist()
    this.loadStorage()
    this.loadCloud()
    if (connectionKind === "bluetooth") this.loadWifi()
    else this.applyWifi(null, { wifiSummary: "", wifiError: "", wifiMessage: "" })
  },

  onHide() {
    this.pageSession = null
    this.playlistTicket = (this.playlistTicket || 0) + 1
    this.wifiToken = (this.wifiToken || 0) + 1
    this.sdToken = (this.sdToken || 0) + 1
    this.resetToken = (this.resetToken || 0) + 1
    if (this.data.resetMessage) this.setData({ resetMessage: "" })
  },

  goConnect() {
    wx.switchTab({ url: "/pages/connect/index" })
  },

  toggleSection(event) {
    const section = event.currentTarget.dataset.section
    const next = this.data.openSection === section ? "" : section
    this.setData({ openSection: next })
    if (next === "sd" && workspace.current()) this.loadStorage()
  },

  applyWifi(wifi, extra = {}) {
    const standby = standbyInfo(wifi)
    this.setData({
      wifi,
      wifiSummary: wifi ? wifiSummary(wifi) : "",
      standbyMode: standby.mode,
      standbyShort: standby.short,
      standbyDesc: standby.desc,
      ...extra,
    })
  },

  async syncPlaylist(rule) {
    const session = workspace.current()
    if (!session) return
    const ticket = this.playlistTicket = (this.playlistTicket || 0) + 1
    this.setData({ playlistBusy: true, playlistError: "" })
    try {
      const playlist = await session.playlist(rule)
      if (session !== workspace.current() || ticket !== this.playlistTicket) return
      this.setData({ playlist, duration: durationLabel(playlist.minutes) })
    } catch (error) {
      if (ticket === this.playlistTicket) this.setData({ playlistError: error.message, playlist: this.data.playlist })
    } finally {
      if (ticket === this.playlistTicket) this.setData({ playlistBusy: false })
    }
  },

  togglePlaylist(event) {
    this.syncPlaylist({ enabled: event.detail.value, minutes: this.data.playlist.minutes })
  },

  chooseDefault() {
    if (!this.data.playlistBusy) chooseDuration(false, (minutes) => {
      this.syncPlaylist({ enabled: this.data.playlist.enabled, minutes })
    })
  },

  async selectStandbyMode(event) {
    const mode = Number(event.currentTarget.dataset.mode)
    const session = workspace.current()
    if (!session || session.link.kind !== "bluetooth" || this.data.wifiBusy || this.data.busy || ![0, 1, 2].includes(mode)) return
    if (mode === this.data.standbyMode) return
    this.setData({ wifiBusy: true, wifiError: "" })
    try {
      const wifi = await session.wireless(`standby=${mode}`)
      if (session === workspace.current()) this.applyWifi(wifi)
    } catch (error) {
      this.setData({ wifiError: error.message || "切换蓝牙待机模式失败" })
    } finally {
      this.setData({ wifiBusy: false })
    }
  },

  async loadWifi() {
    const session = workspace.current()
    if (!session || session.link.kind !== "bluetooth") return
    try {
      const wifi = await session.wifiStatus()
      this.applyWifi(wifi, {
        wifiSsid: wifi.ssid || "",
        wifiError: "",
      })
    } catch (error) {
      this.applyWifi(null, { wifiSummary: "", wifiError: error.message || "读取相框 Wi-Fi 失败" })
    }
  },

  editWifiSsid(event) {
    this.setData({ wifiSsid: event.detail.value, wifiError: "" })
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
      if (token !== this.wifiToken) return
      if (status && status.connected) {
        this.setData({ wifiError: "", wifiMessage: `已连接 ${status.ssid}，传图时自动使用 Wi-Fi`, wifiPassword: "" })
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

  async loadCloud() {
    if (this.data.busy || this.data.wifiBusy) return
    if (!firmwareCloud.cloudReady()) {
      this.setData({ cloud: "当前微信没有云开发能力，可以改从手机文件选择固件。" })
      return
    }
    this.setData({ busy: true, error: "" })
    try {
      const result = await firmwareCloud.listFirmware()
      this.setData({
        files: (result.files || []).map((file) => ({ ...file, sizeText: formatBytes(file.size) })),
        cloud: result.configured ? "" : "云环境还没有配置固件清单。",
      })
    } catch (error) {
      this.setData({ cloud: "云端固件暂时不可用，可以改从手机文件选择。", error: error.message })
    } finally {
      this.setData({ busy: false })
    }
  },

  async chooseCloud(event) {
    if (this.data.busy || this.data.wifiBusy) return
    const file = this.data.files.find((item) => item.fileID === event.currentTarget.dataset.id)
    if (!file) return
    this.setData({ busy: true, error: "", progress: "正在下载固件…" })
    try {
      const downloaded = await firmwareCloud.downloadFirmware(file.fileID)
      this.useImage(downloaded.data, file.name)
    } catch (error) {
      this.setData({ error: error.message || "固件没有下载下来" })
    } finally {
      this.setData({ busy: false, progress: "" })
    }
  },

  chooseLocal() {
    if (this.data.busy || this.data.wifiBusy) return
    wx.chooseMessageFile({
      count: 1,
      type: "file",
      extension: ["bin"],
      success: (result) => {
        const file = result.tempFiles && result.tempFiles[0]
        if (!file) return
        wx.getFileSystemManager().readFile({
          filePath: file.path,
          success: (read) => this.useImage(read.data, file.name),
          fail: () => this.setData({ error: "这个固件文件无法读取" }),
        })
      },
    })
  },

  useImage(data, name) {
    try {
      const firmware = inspectFirmware(data)
      this.image = data
      this.setData({ selected: name, version: firmware.version, error: "" })
    } catch (error) {
      this.image = null
      this.setData({ selected: "", version: "", error: error.message })
    }
  },

  confirmUpgrade() {
    if (!this.image || this.data.wifiBusy) return
    wx.showModal({
      title: "确认升级",
      content: `升级到 ${this.data.version}。升级期间保持相框供电和小程序打开。`,
      confirmText: "开始升级",
      success: (result) => { if (result.confirm) this.upgrade() },
    })
  },

  async loadStorage() {
    const session = workspace.current()
    if (!session) return
    const token = (this.sdToken = (this.sdToken || 0) + 1)
    this.setData({ sdLoading: true, sdError: "" })
    try {
      const storage = await session.storage()
      if (session !== workspace.current() || token !== this.sdToken) return
      this.setData({ sd: storage.sd, sdMounted: storage.sdMounted, sdError: "" })
    } catch (error) {
      if (session === workspace.current() && token === this.sdToken) {
        this.setData({ sd: "", sdMounted: false, sdError: error.message || "读取 SD 卡状态失败" })
      }
    } finally {
      if (token === this.sdToken) this.setData({ sdLoading: false })
    }
  },

  confirmResetConnection() {
    const session = workspace.current()
    if (!session || session.link.kind !== "bluetooth" || this.data.resetBusy) return
    if (this.data.busy || this.data.wifiBusy) {
      wx.showToast({ title: "请等待当前操作完成后再试", icon: "none" })
      return
    }
    wx.showModal({
      title: "恢复出厂",
      content: "将恢复全部设备设置默认值，删除普通照片并清除手机配对和 Wi-Fi 配置。小组件会保留。请先备份重要照片，完成后需重新配网。",
      confirmText: "继续",
      success: (first) => {
        if (!first.confirm) return
        wx.showModal({
          title: "再次确认恢复出厂",
          content: "警告：普通照片和设备设置将被永久删除且无法恢复，小组件、校准与硬件身份会保留。确定立即执行吗？",
          confirmText: "确认清除",
          confirmColor: "#D94F3D",
          success: (second) => { if (second.confirm) this.factoryReset() },
        })
      },
    })
  },

  async factoryReset() {
    const session = workspace.current()
    if (!session || session.link.kind !== "bluetooth" || this.data.resetBusy || this.data.busy || this.data.wifiBusy) return
    const token = (this.resetToken = (this.resetToken || 0) + 1)
    this.setData({ resetBusy: true, resetMessage: "正在恢复出厂，相框即将重启…" })
    try {
      await session.factoryReset()
      if (session !== workspace.current() || token !== this.resetToken) return
      this.setData({
        resetMessage: "已提交恢复出厂。相框重启后普通照片与设备设置将恢复默认；需重新配网。若连接中断，结果仍视为已请求。",
        wifi: null,
        wifiSummary: "",
        wifiBrief: "",
        wifiSsid: "",
        wifiPassword: "",
        wifiError: "",
        wifiMessage: "",
      })
      wx.showToast({ title: "已提交恢复出厂", icon: "none" })
    } catch (error) {
      if (session === workspace.current() && token === this.resetToken) {
        this.setData({ resetMessage: "", wifiError: error.message || "恢复出厂失败" })
      }
    } finally {
      if (token === this.resetToken) this.setData({ resetBusy: false })
    }
  },

  async upgrade() {
    if (this.data.wifiBusy) return
    const session = workspace.current()
    this.setData({ busy: true, error: "" })
    try {
      const version = await session.upgrade(this.image, (progress) => this.setData({ progress }))
      this.setData({ progress: `新固件 ${version} 已启动并确认` })
    } catch (error) {
      this.setData({ error: error.message || "升级没有完成" })
    } finally {
      this.setData({ busy: false })
    }
  },
})
