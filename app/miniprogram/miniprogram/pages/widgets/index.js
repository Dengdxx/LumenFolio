const { durationLabel, chooseDuration } = require("../../frame/duration")
const { bmpFromThumb, writeThumbnail, removeFile } = require("../../frame/thumb")
const workspace = require("../../frame/workspace")
const widget = require("../../frame/widget")
const location = require("../../frame/location")

const types = [
  { kind: "weather", name: "天气", hint: "实时天气与预报", tone: "tone-blue", icon: "icon-weather" },
  { kind: "calendar", name: "日历", hint: "每月自动翻页", tone: "tone-mint", icon: "icon-calendar" },
  { kind: "memo", name: "备忘录", hint: "记录日常与计划", tone: "tone-yellow", icon: "icon-note" },
  { kind: "countdown", name: "纪念日", hint: "正数已过 · 倒数未来", tone: "tone-coral", icon: "icon-countdown" },
]

function weatherItem(playlist) {
  const type = types.find((item) => item.kind === "weather")
  const weather = playlist && playlist.weather
  return {
    kind: "weather",
    id: "weather.bin",
    title: type.name,
    label: type.name,
    hint: type.hint,
    icon: type.icon,
    rule: weather ? {
      id: "weather.bin",
      enabled: Boolean(weather.enabled),
      minutes: weather.minutes,
      label: durationLabel(weather.minutes),
    } : null,
  }
}

function describeDate(dateText) {
  const target = Math.floor(Date.parse(`${dateText}T00:00:00Z`) / 86400000)
  if (!Number.isFinite(target)) return ""
  const delta = target - widget.localDay()
  if (delta < 0) return `已经 ${Math.abs(delta)} 天`
  if (delta === 0) return "就是今天 · 0 天"
  return `还有 ${delta} 天`
}

Page({
  data: {
    types, heading: "组件", kind: "", items: [], busy: false, connected: false,
    title: "", body: "", date: "", dateRelation: "", editing: "", editingRule: null, error: "", progress: "",
    playlist: null, playlistBusy: false, playlistError: "", weatherBusy: false,
    weatherError: "", weatherLabel: "", editingPlace: false, locating: false, latitude: "", longitude: "",
    weatherPreview: "", weatherPreviewLoading: false, weatherPreviewError: "",
    weatherNotice: "", weatherReady: false, weatherVisible: false,
  },

  onShow() {
    this.pageHidden = false
    const session = workspace.current()
    this.pageSession = session
    this.setData({ connected: !!session })
    if (!session) return
    if (this.data.kind === "weather") this.syncPlaylist()
    else if (!this.data.kind) this.loadItems()
  },

  onHide() {
    this.pageHidden = true
    this.pageSession = null
    this.playlistTicket = (this.playlistTicket || 0) + 1
    this.weatherPreviewTicket = (this.weatherPreviewTicket || 0) + 1
    clearTimeout(this.weatherTimer)
    clearTimeout(this.paintTimer)
  },

  onUnload() {
    this.onHide()
    removeFile(this.weatherThumbPath)
    this.weatherThumbPath = ""
  },

  goConnect() { wx.switchTab({ url: "/pages/connect/index" }) },

  goGallery() { wx.switchTab({ url: "/pages/gallery/index" }) },

  /** 以卡上内容为准，换手机后也能恢复编辑。 */
  async loadItems() {
    const session = this.pageSession
    if (!session) return
    const ticket = this.listTicket = (this.listTicket || 0) + 1
    const items = []
    let weatherPicture = null
    try {
      let after = ""
      do {
        const page = await session.pictures("sd", after)
        for (const picture of page.pictures) {
          const { id } = picture
          if (String(id).toLowerCase() === "weather.bin") {
            weatherPicture = picture
            continue
          }
          if (!/^LF-(calendar|(?:countdown|memo)-\d{13})\.bin$/.test(id)) continue
          if (session !== this.pageSession || ticket !== this.listTicket) return
          const model = await session.widget(id).catch((error) => {
            if (error.status !== 404) throw error
          })
          if (!model) continue
          const type = types.find((t) => t.kind === model.kind)
          const rule = typeof picture.enabled === "boolean"
            ? { id, enabled: picture.enabled, minutes: picture.minutes, label: durationLabel(picture.minutes) }
            : null
          if (type) items.push({ ...model, id, label: type.name, icon: type.icon, rule })
        }
        after = page.next
      } while (after && session === this.pageSession && ticket === this.listTicket)
      if (weatherPicture) {
        const playlist = await session.playlist().catch(() => null)
        if (session !== this.pageSession || ticket !== this.listTicket) return
        items.unshift(weatherItem(playlist))
      }
      if (session === this.pageSession && ticket === this.listTicket) {
        this.setData({ items })
        if (!this.pageHidden && session.link.kind === "bluetooth") session.prewarmWifi()
      }
    } catch (error) {
      if (session === this.pageSession && ticket === this.listTicket) this.setData({ error: error.message })
    }
  },

  back() {
    clearTimeout(this.weatherTimer)
    this.weatherPreviewTicket = (this.weatherPreviewTicket || 0) + 1
    this.setData({ kind: "", heading: "组件", error: "", progress: "", editingPlace: false, editingRule: null })
    this.loadItems()
  },

  choose(event) {
    const kind = event.currentTarget.dataset.kind
    const item = kind === "calendar" && this.data.items.find((entry) => entry.kind === kind)
    this.open(kind, item)
  },

  edit(event) {
    const item = this.data.items.find((entry) => entry.id === event.currentTarget.dataset.id)
    if (item) this.open(item.kind, item)
  },

  open(kind, item) {
    const type = types.find((t) => t.kind === kind)
    const target = item ? item.target : widget.localDay() + 30
    const date = new Date(target * 86400000).toISOString().slice(0, 10)
    this.setData({
      kind, heading: type.name, title: item ? item.title : (kind === "calendar" ? "月历" : type.name), body: item ? item.body : "",
      editing: item ? item.id : "", editingRule: item && item.rule ? item.rule : null, error: "", progress: "",
      date, dateRelation: kind === "countdown" ? describeDate(date) : "",
      weatherReady: Boolean(item && item.location_configured &&
        location.isValidCoordinate(item.latitude, item.longitude)),
    }, () => {
      if (kind === "weather") this.syncPlaylist()
      else this.preview()
    })
  },

  change(event) {
    const { key } = event.currentTarget.dataset
    const next = { [key]: event.detail.value, progress: "", error: "" }
    if (key === "date" && this.data.kind === "countdown") {
      next.dateRelation = describeDate(event.detail.value)
    }
    this.setData(next)
    clearTimeout(this.paintTimer)
    this.paintTimer = setTimeout(() => this.preview(), 150)
  },

  model() {
    const { kind, title, body, date, weatherReady, playlist } = this.data
    const weather = playlist && playlist.weather
    if (kind === "weather" && !(weatherReady && weather && weather.location_configured &&
      location.isValidCoordinate(weather.latitude, weather.longitude))) {
      throw new Error("尚未确认天气位置")
    }
    const target = Math.floor(Date.parse(`${date}T00:00:00Z`) / 86400000)
    const safeTitle = kind === "calendar" ? (title.trim() || "月历") : title.trim()
    return kind === "weather"
      ? { kind, title: safeTitle, body, target: 0, latitude: weather.latitude, longitude: weather.longitude }
      : { kind, title: safeTitle, body, target: kind === "countdown" ? target : 0 }
  },

  preview() {
    this.createSelectorQuery().select("#sheet").fields({ node: true }).exec((result) => {
      const canvas = result[0] && result[0].node
      if (!canvas) return
      canvas.width = 1200
      canvas.height = 1600
      try {
        widget.paint(canvas.getContext("2d"), this.model())
      } catch (error) {
        this.setData({ error: error.message })
      }
    })
  },

  async save() {
    const session = this.pageSession
    if (!session || session !== workspace.current() || this.data.busy) return
    const model = this.model()
    const id = this.data.editing || (model.kind === "calendar" ? "LF-calendar.bin" : `LF-${model.kind}-${Date.now()}.bin`)
    this.setData({ busy: true, progress: "正在生成六色画面…", error: "" })
    try {
      await new Promise((resolve) => wx.nextTick(resolve))
      const frame = widget.encode(model)
      this.setData({ editing: id, progress: "准备传输…" })
      await session.saveWidget(frame, id, (sent, total) => {
        this.setData({ progress: sent >= total ? "等待相框上屏…" : `正在传输 ${Math.floor(sent * 100 / total)}%` })
      })
      this.setData({
        editingRule: this.data.editingRule || { id, enabled: true, minutes: 0, label: durationLabel(0) },
        progress: "已更新相框，可在图库调整顺序与停留时间。",
      })
    } catch (error) {
      this.setData({ error: error.message, progress: "" })
    } finally {
      this.setData({ busy: false })
    }
  },

  detectLocation() {
    if (!this.data.playlist || this.data.playlistBusy || this.data.busy || this.data.locating) return Promise.resolve()
    this.setData({ weatherError: "", weatherNotice: "", locating: true })
    return location.requestLocationOnce()
      .then((result) => {
        const { latitude, longitude } = result
        return new Promise((resolve) => {
          wx.showModal({
            title: "确认天气位置",
            content: `${latitude.toFixed(2)}, ${longitude.toFixed(2)}`,
            confirmText: "保存位置",
            cancelText: "重新输入",
            success: ({ confirm }) => {
              if (this.pageSession !== workspace.current()) {
                resolve()
                return
              }
              if (!confirm) {
                this.setData({
                  editingPlace: true, latitude: String(latitude), longitude: String(longitude),
                  weatherError: "请在下方确认后点击“保存位置”；如需修改可手动输入。",
                })
                resolve()
                return
              }
              this.updateWeather({ latitude, longitude }).then(resolve, resolve)
            },
          })
        })
      })
      .catch((error) => {
        const keepDraft = this.data.latitude !== "" || this.data.longitude !== ""
        this.setData({
          editingPlace: true,
          latitude: keepDraft ? this.data.latitude : "",
          longitude: keepDraft ? this.data.longitude : "",
          weatherError: `${error.message || "未能获取当前位置"}。${keepDraft ? "可重试定位或手动修改当前坐标。" : "请手动输入纬度和经度。"}`,
        })
      })
      .finally(() => this.setData({ locating: false }))
  },

  async syncPlaylist(rule) {
    const session = workspace.current()
    if (!session) return
    const ticket = this.playlistTicket = (this.playlistTicket || 0) + 1
    this.setData({ playlistBusy: true, playlistError: "" })
    try {
      const playlist = await session.playlist(rule)
      if (session !== workspace.current() || ticket !== this.playlistTicket) return
      const weatherReady = Boolean(playlist.weather && playlist.weather.location_configured &&
        location.isValidCoordinate(playlist.weather.latitude, playlist.weather.longitude))
      const weatherVisible = Boolean(weatherReady && playlist.weather.configured && playlist.weather.enabled)
      this.setData({
        playlist, duration: durationLabel(playlist.minutes),
        weatherLabel: playlist.weather ? durationLabel(playlist.weather.minutes) : "",
        editingPlace: false,
        weatherReady,
        weatherVisible,
      })
      if (playlist.weather && playlist.weather.busy) this.watchWeather(session)
      else {
        this.setData({ weatherBusy: false })
        if (weatherVisible) this.loadWeatherPreview(session)
      }
    } catch (error) {
      if (ticket === this.playlistTicket) this.setData({ playlistError: error.message, playlist: this.data.playlist })
    } finally {
      if (ticket === this.playlistTicket) this.setData({ playlistBusy: false })
    }
  },

  updateWeather(change) {
    if (this.data.playlistBusy || !this.data.playlist || this.pageSession !== workspace.current()) {
      return Promise.resolve()
    }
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
    if (this.data.editingPlace) {
      this.setData({ editingPlace: false, latitude: "", longitude: "", weatherError: "" })
      return
    }
    const weather = (this.data.playlist && this.data.playlist.weather) || {}
    const hasPlace = weather.location_configured &&
      location.isValidCoordinate(weather.latitude, weather.longitude)
    this.setData({
      editingPlace: true,
      latitude: hasPlace ? String(weather.latitude) : "",
      longitude: hasPlace ? String(weather.longitude) : "",
      weatherError: "",
    })
  },

  changeCoordinate(event) {
    this.setData({ [event.currentTarget.dataset.field]: event.detail.value.trim() })
  },

  savePlace() {
    const { latitude, longitude } = this.data
    const decimal = /^-?\d{1,3}(\.\d+)?$/
    if (!decimal.test(latitude) || !decimal.test(longitude) || Math.abs(latitude) > 90 || Math.abs(longitude) > 180) {
      this.setData({ weatherError: "纬度范围为 −90 至 90，经度范围为 −180 至 180。" })
      return Promise.resolve()
    }
    return this.updateWeather({
      latitude: Number(Number(latitude).toFixed(2)),
      longitude: Number(Number(longitude).toFixed(2)),
    })
  },

  async refreshWeather() {
    const session = workspace.current()
    if (!session || session !== this.pageSession || this.data.weatherBusy || this.data.playlistBusy) return
    if (!this.data.weatherReady) {
      this.setData({ weatherError: "请先确认天气位置。" })
      return
    }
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
        else this.loadWeatherPreview(session)
      } catch (error) {
        if (this.pageSession === session) this.setData({ weatherBusy: false, weatherError: error.message })
      }
    }, 2500)
  },

  async loadWeatherPreview(session = workspace.current()) {
    if (!session || this.data.kind !== "weather") return
    const ticket = this.weatherPreviewTicket = (this.weatherPreviewTicket || 0) + 1
    this.setData({ weatherPreviewLoading: true, weatherPreviewError: "" })
    try {
      const thumb = await session.thumbnail("sd", "weather.bin", 2, "rle")
      const path = await writeThumbnail(bmpFromThumb(thumb.data, thumb.width, thumb.height))
      if (this.weatherPreviewTicket !== ticket || this.pageSession !== session) {
        removeFile(path)
        return
      }
      const previous = this.weatherThumbPath
      this.weatherThumbPath = path
      this.setData({ weatherPreview: path, weatherPreviewLoading: false, weatherPreviewError: "" })
      if (previous && previous !== path) removeFile(previous)
    } catch (error) {
      if (this.weatherPreviewTicket === ticket && this.pageSession === session) {
        this.setData({ weatherPreviewLoading: false, weatherPreviewError: error.message || "暂无天气预览" })
      }
    }
  },

  async toggleWidgetRule(event) {
    const session = workspace.current()
    const rule = this.data.editingRule
    if (!session || !rule || this.data.busy || this.data.playlistBusy) return
    const enabled = Boolean(event.detail.value)
    this.setData({ playlistBusy: true, error: "" })
    try {
      await session.playlist({ id: rule.id, enabled, minutes: rule.minutes })
      if (session === workspace.current()) {
        this.setData({ editingRule: { ...rule, enabled } })
      }
    } catch (error) {
      if (session === workspace.current()) this.setData({ error: error.message, editingRule: rule })
    } finally {
      this.setData({ playlistBusy: false })
    }
  },

  closeWidget() {
    const id = this.data.editing
    if (!id || this.data.busy || this.data.playlistBusy) return
    wx.showModal({
      title: "关闭组件",
      content: `从相框关闭并移除「${this.data.title || this.data.heading}」？移除后可随时重新创建。`,
      confirmText: "确认关闭",
      success: (res) => { if (res.confirm) this.confirmCloseWidget(id) },
    })
  },

  async confirmCloseWidget(id) {
    const session = workspace.current()
    if (!session) return
    this.setData({ busy: true, error: "", progress: "" })
    try {
      await session.remove("sd", id)
      wx.showToast({ title: "已从相框移除", icon: "none" })
      this.back()
    } catch (error) {
      this.setData({ error: error.message || "移除失败" })
    } finally {
      this.setData({ busy: false })
    }
  },

})
