const { durationLabel, chooseDuration } = require("../../frame/duration")
const workspace = require("../../frame/workspace")
const { formatBytes, inspectFirmware } = require("../../frame/protocol")
const firmwareCloud = require("../../frame/firmware")
const { wifiSummary, wifiFailure, validationError, pollWifi, activateWifi } = require("../../frame/wifi")

Page({
  data: {
    connected: false,
    playlist: null,
    playlistError: "",
    playlistBusy: false,
    weatherBusy: false,
    weatherError: "",
    weatherLabel: "",
    editingPlace: false,
    latitude: "",
    longitude: "",
    connectionKind: "",
    connectionLabel: "",
    wifi: null,
    wifiSummary: "",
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
    busy: false,
  },

  onShow() {
    const session = workspace.current()
    this.pageSession = session
    this.setData({ weatherBusy: false, weatherError: "", editingPlace: false })
    const connectionKind = session ? session.link.kind : ""
    this.setData({ connected: Boolean(session), connectionKind, connectionLabel: session ? session.label() : "" })
    if (!session) {
      this.setData({ error: "", wifi: null, wifiSummary: "", wifiError: "", wifiMessage: "" })
      return
    }
    this.setData({ playlist: null, playlistError: "" })
    this.syncPlaylist()
    this.loadCloud()
    if (connectionKind === "bluetooth") this.loadWifi()
    else this.setData({ wifi: null, wifiSummary: "", wifiError: "", wifiMessage: "" })
  },

  onHide() {
    this.pageSession = null
    this.playlistTicket = (this.playlistTicket || 0) + 1
    clearTimeout(this.weatherTimer)
    this.wifiToken = (this.wifiToken || 0) + 1
  },

  goConnect() {
    wx.switchTab({ url: "/pages/connect/index" })
  },

  async syncPlaylist(rule) {
    const session = workspace.current()
    if (!session) return
    const ticket = this.playlistTicket = (this.playlistTicket || 0) + 1
    this.setData({ playlistBusy: true, playlistError: "" })
    try {
      const playlist = await session.playlist(rule)
      if (session !== workspace.current() || ticket !== this.playlistTicket) return
      this.setData({
        playlist, duration: durationLabel(playlist.minutes),
        weatherLabel: playlist.weather ? durationLabel(playlist.weather.minutes) : "",
        editingPlace: false,
      })
      if (playlist.weather && playlist.weather.busy) this.watchWeather(session)
      else this.setData({ weatherBusy: false })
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

  updateWeather(change) {
    if (this.data.playlistBusy || !this.data.playlist || this.pageSession !== workspace.current()) return
    const { enabled, hours, minutes, latitude, longitude } = this.data.playlist.weather
    this.setData({ weatherError: "" })
    return this.syncPlaylist({ id: "@weather", enabled, hours, minutes, latitude, longitude, ...change })
  },

  toggleWeather(event) {
    this.updateWeather({ enabled: event.detail.value })
  },

  chooseWeatherDuration() {
    chooseDuration(false, (minutes) => this.updateWeather({ minutes }))
  },

  chooseHours() {
    const choices = [6, 12, 24]
    wx.showActionSheet({
      itemList: choices.map((hours) => `${hours} 小时`),
      success: ({ tapIndex }) => this.updateWeather({ hours: choices[tapIndex] }),
    })
  },

  editPlace() {
    const { latitude, longitude } = this.data.playlist.weather
    this.setData({ editingPlace: !this.data.editingPlace, latitude: String(latitude), longitude: String(longitude), weatherError: "" })
  },

  changeCoordinate(event) {
    this.setData({ [event.currentTarget.dataset.field]: event.detail.value.trim() })
  },

  savePlace() {
    const { latitude, longitude } = this.data
    const decimal = /^-?\d{1,3}(\.\d+)?$/
    if (!decimal.test(latitude) || !decimal.test(longitude) || Math.abs(latitude) > 90 || Math.abs(longitude) > 180) {
      this.setData({ weatherError: "纬度范围为 −90 至 90，经度范围为 −180 至 180。" })
      return
    }
    this.updateWeather({ latitude: Number(Number(latitude).toFixed(2)), longitude: Number(Number(longitude).toFixed(2)) })
  },

  async refreshWeather() {
    const session = workspace.current()
    if (!session || this.data.weatherBusy || this.data.playlistBusy) return
    this.setData({ weatherBusy: true, weatherError: "", "playlist.weather.status": "正在安排更新…" })
    try {
      await session.refreshWeather()
      if (this.pageSession === session) this.watchWeather(session)
    } catch (error) {
      if (this.pageSession === session) this.setData({ weatherBusy: false, weatherError: error.message, "playlist.weather.status": "更新请求失败" })
    }
  },

  watchWeather(session) {
    clearTimeout(this.weatherTimer)
    this.setData({ weatherBusy: true })
    this.weatherTimer = setTimeout(async () => {
      if (this.pageSession !== session || workspace.current() !== session) return
      try {
        const { weather } = await session.playlist()
        if (this.pageSession !== session || workspace.current() !== session) return
        this.setData({ "playlist.weather.status": weather.status, weatherBusy: Boolean(weather.busy) })
        if (weather.busy) this.watchWeather(session)
      } catch (error) {
        if (this.pageSession === session) this.setData({ weatherBusy: false, weatherError: error.message })
      }
    }, 2500)
  },

  async loadWifi() {
    const session = workspace.current()
    if (!session || session.link.kind !== "bluetooth") return
    try {
      const wifi = await session.wifiStatus()
      this.setData({
        wifi,
        wifiSummary: wifiSummary(wifi),
        wifiSsid: wifi.ssid || "",
        wifiError: "",
      })
    } catch (error) {
      this.setData({ wifi: null, wifiSummary: "", wifiError: error.message || "读取相框 Wi-Fi 失败" })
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
          this.pageSession = next
          this.syncPlaylist()
          this.setData({ connectionKind: "wifi", connectionLabel: next.label(), wifiMessage: "" })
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

  async switchToWifi() {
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
      this.pageSession = next
      this.syncPlaylist()
      this.setData({ connectionKind: "wifi", connectionLabel: next.label(), wifiMessage: "" })
      wx.showToast({ title: "已切换到 Wi-Fi", icon: "success" })
    } catch (error) {
      if (token === this.wifiToken) this.setData({ wifiMessage: "", wifiError: error.message })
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
