const live = require("../../frame/live")
const { durationLabel, chooseDuration } = require("../../frame/duration")
const { bmpFromThumb, writeThumbnail, removeFile } = require("../../frame/thumb")
const workspace = require("../../frame/workspace")
const widget = require("../../frame/widget")
const location = require("../../frame/location")
const cityLabels = require("../../frame/city-label")
const { userMessage } = require("../../frame/errors")

const types = [
  { kind: "weather", name: "天气", hint: "实时天气与预报", tone: "tone-blue", icon: "icon-weather" },
  { kind: "calendar", name: "日历", hint: "每月自动翻页", tone: "tone-mint", icon: "icon-calendar" },
  { kind: "memo", name: "备忘录", hint: "记录日常与计划", tone: "tone-yellow", icon: "icon-note" },
  { kind: "countdown", name: "纪念日", hint: "记录过去，倒数未来", tone: "tone-coral", icon: "icon-countdown" },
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

/** 设备编辑数据随会话销毁，避免旧画面被提交到另一台相框。 */
function initialData() {
  return {
    previewError: "", memoLines: 0, previewReady: false,
    types, heading: "组件", kind: "", items: [], busy: false, connected: false,
    title: "", body: "", date: "", dateRelation: "", editing: "", editingRule: null, error: "", progress: "",
    playlist: null, playlistBusy: false, playlistError: "", weatherBusy: false,
    weatherError: "", weatherLabel: "", editingPlace: false, locating: false,
    cityQuery: "", cityResults: [], selectedPlace: null, selectedIndex: -1, searchingCity: false,
    locatedPlace: "", weatherPlaceLabel: "",
    weatherPreview: "", weatherPreviewLoading: false, weatherPreviewError: "",
    weatherNotice: "", weatherReady: false, weatherVisible: false,
  }
}

Page({
  data: initialData(),

  onShow() {
    live.observe(this, workspace)
    this.pageHidden = false
    if (!this.unsubscribe) {
      this.unsubscribe = workspace.subscribe((session) => {
        if (this.owner !== session) this.bindSession(session)
      })
    }
    this.bindSession(workspace.current())
  },

  onFrameStatus(session, status, wasLocked) {
    if (session && wasLocked && !this.data.diskBusy && this.pageSession === session) {
      if (!this.data.kind) this.loadItems()
      else if (this.data.kind === "weather" && !this.data.editingPlace) this.syncPlaylist()
    }
  },

  bindSession(session) {
    if (this.owner && this.owner !== session) {
      this.buffer = null
      this.cancelPending()
      removeFile(this.weatherThumbPath)
      this.weatherThumbPath = ""
      this.setData(initialData())
    }
    this.owner = session
    if (this.pageHidden) return
    this.pageSession = session
    this.setData({ connected: !!session })
    if (this.data.kind && this.data.kind !== "weather") this.preview()
    if (!session || this.data.diskBusy) return
    if (this.data.kind === "weather") this.syncPlaylist()
    else if (!this.data.kind) this.loadItems()
  },

  onHide() {
    live.detach(this)
    this.pageHidden = true
    this.cancelPending()
    this.buffer = null
  },

  cancelPending() {
    this.listTicket = (this.listTicket || 0) + 1
    this.pageSession = null
    this.playlistTicket = (this.playlistTicket || 0) + 1
    this.weatherPreviewTicket = (this.weatherPreviewTicket || 0) + 1
    this.locationTicket = (this.locationTicket || 0) + 1
    this.citySearchTicket = (this.citySearchTicket || 0) + 1
    if (this.data.locating || this.data.searchingCity) {
      this.setData({ locating: false, searchingCity: false })
    }
    clearTimeout(this.weatherTimer)
    clearTimeout(this.paintTimer)
  },

  onUnload() {
    if (this.unsubscribe) this.unsubscribe()
    this.onHide()
    removeFile(this.weatherThumbPath)
    this.weatherThumbPath = ""
  },

  weatherHelp() {
    wx.showModal({
      title: "启用天气服务",
      content: "请先让相框连接可上网的 2.4 GHz Wi-Fi。若缺少凭据，请联系设备提供者，或在电脑上通过 USB 写入和风天气项目凭据。配置后重新连接相框，选择城市并开启天气。",
      showCancel: false,
    })
  },

  goConnect() { wx.switchTab({ url: "/pages/connect/index" }) },

  goGallery() { wx.switchTab({ url: "/pages/gallery/index" }) },

  /** 以卡上内容为准，换手机后也能恢复编辑。 */
  async loadItems() {
    const session = this.pageSession
    if (!session) return
    const ticket = this.listTicket = (this.listTicket || 0) + 1
    const items = []
    try {
      let widgets = null
      if (typeof session.widgets === "function") {
        try {
          widgets = await session.widgets()
        } catch (error) {
          if (error.status !== 404) throw error
        }
      }
      if (widgets) {
        let weatherState = null
        for (const state of widgets.widgets) {
          const { id, kind, has_user_content: hasUserContent } = state
          const missing = Boolean(state.registered && !state.exists)
          if (kind === "weather") {
            if (hasUserContent || missing) weatherState = state
            continue
          }
          const template = /^(?:LF-calendar|LF-memo|LF-countdown)\.bin$/i.test(id)
          if (!hasUserContent && !missing && (template || !state.registered)) continue
          if (session !== this.pageSession || ticket !== this.listTicket) return
          let model = null
          if (state.exists) {
            model = await session.widget(id).catch((error) => {
              if (error.status !== 404) throw error
            })
          } else {
            const type = types.find((t) => t.kind === kind)
            model = type ? { kind, title: type.name, body: "", target: 0 } : null
          }
          if (!model) continue
          const type = types.find((t) => t.kind === model.kind)
          const minutes = Number(state.minutes) || 0
          const rule = state.registered
            ? { id, enabled: Boolean(state.enabled), minutes, label: durationLabel(minutes) }
            : null
          if (type) {
            items.push({
              ...model, id, label: type.name, icon: type.icon, rule,
              registered: Boolean(state.registered), carousel: Boolean(state.carousel),
              template,
            })
          }
        }
        if (weatherState) {
          const playlist = await session.playlist().catch(() => null)
          if (session !== this.pageSession || ticket !== this.listTicket) return
          items.unshift(weatherItem(playlist))
        }
      } else {
        let weatherPicture = null
        let after = ""
        do {
          const page = await session.pictures("sd", after)
          for (const picture of page.pictures) {
            const { id } = picture
            if (String(id).toLowerCase() === "weather.bin") {
              weatherPicture = picture
              continue
            }
            if (!/^(?:LF-calendar|LF-(?:countdown|memo)(?:-\d{13})?)\.bin$/i.test(id)) continue
            if (session !== this.pageSession || ticket !== this.listTicket) return
            const model = await session.widget(id).catch((error) => {
              if (error.status !== 404) throw error
            })
            if (!model) continue
            const type = types.find((t) => t.kind === model.kind)
            const rule = typeof picture.enabled === "boolean"
              ? { id, enabled: picture.enabled, minutes: picture.minutes, label: durationLabel(picture.minutes) }
              : null
            const template = /^(?:LF-calendar|LF-memo|LF-countdown)\.bin$/i.test(id)
            if (type) items.push({ ...model, id, label: type.name, icon: type.icon, rule, template })
          }
          after = page.next
        } while (after && session === this.pageSession && ticket === this.listTicket)
        if (weatherPicture) {
          const playlist = await session.playlist().catch(() => null)
          if (session !== this.pageSession || ticket !== this.listTicket) return
          items.unshift(weatherItem(playlist))
        }
      }
      if (session === this.pageSession && ticket === this.listTicket) {
        this.setData({ items })
      }
    } catch (error) {
      if (session === this.pageSession && ticket === this.listTicket) {
        this.setData({ error: userMessage(error, "读取组件失败，请检查相框连接后重试。") })
      }
    }
  },

  back() {
    clearTimeout(this.weatherTimer)
    this.weatherPreviewTicket = (this.weatherPreviewTicket || 0) + 1
    this.locationTicket = (this.locationTicket || 0) + 1
    this.citySearchTicket = (this.citySearchTicket || 0) + 1
    clearTimeout(this.paintTimer)
    this.buffer = null
    this.setData({
      kind: "",
      heading: "组件",
      error: "",
      progress: "",
      editingPlace: false,
      editingRule: null,
      locating: false,
      searchingCity: false,
      cityQuery: "",
      cityResults: [],
      selectedPlace: null,
      selectedIndex: -1,
      locatedPlace: "",
      weatherPlaceLabel: "",
    })
    this.loadItems()
  },

  choose(event) {
    const kind = event.currentTarget.dataset.kind
    const item = kind === "calendar" && this.data.items.find((entry) => entry.kind === kind)
    this.open(kind, item)
  },

  edit(event) {
    if (this.data.busy || this.data.diskBusy) return
    const item = this.data.items.find((entry) => entry.id === event.currentTarget.dataset.id)
    if (item) this.open(item.kind, item)
  },

  open(kind, item) {
    const type = types.find((t) => t.kind === kind)
    const target = item ? item.target : widget.localDay() + 30
    const date = new Date(target * 86400000).toISOString().slice(0, 10)
    this.locationTicket = (this.locationTicket || 0) + 1
    this.citySearchTicket = (this.citySearchTicket || 0) + 1
    this.setData({
      previewError: "", memoLines: 0, previewReady: false,
      kind, heading: type.name, title: item ? item.title : (kind === "calendar" ? "月历" : type.name), body: item ? item.body : "",
      editing: item ? item.id : "", editingRule: item && item.rule ? item.rule : null, error: "", progress: "",
      template: Boolean(item && item.template),
      date, dateRelation: kind === "countdown" ? describeDate(date) : "",
      editingPlace: false, locating: false, searchingCity: false,
      cityQuery: "", cityResults: [], selectedPlace: null, selectedIndex: -1,
      locatedPlace: "", weatherPlaceLabel: "",
      weatherReady: Boolean(item && item.location_configured &&
        location.isValidCoordinate(item.latitude, item.longitude)),
    }, () => {
      if (kind === "weather") this.syncPlaylist()
      else this.preview()
    })
  },

  change(event) {
    const { key } = event.currentTarget.dataset
    const next = { [key]: event.detail.value, previewReady: false, progress: "", error: "" }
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

  /** 先在离屏画布验证排版，输入超限时保留上次有效预览。 */
  preview() {
    const kind = this.data.kind
    this.createSelectorQuery().select("#sheet").fields({ node: true }).exec((result) => {
      const canvas = result[0] && result[0].node
      if (!canvas || this.data.kind !== kind || this.pageHidden) return
      const model = this.model()
      let memoLines = 0
      try {
        if (!this.buffer) this.buffer = wx.createOffscreenCanvas({ type: "2d", width: 1200, height: 1600 })
        const ctx = this.buffer.getContext("2d")
        if (kind === "memo") memoLines = widget.memoRows(ctx, model.body).length
        widget.paint(ctx, model)
        canvas.width = 1200
        canvas.height = 1600
        canvas.getContext("2d").drawImage(this.buffer, 0, 0)
        this.setData({ memoLines, previewReady: true, previewError: "" })
      } catch (error) {
        this.setData({ memoLines, previewReady: false, previewError: error.message || "请检查组件内容" })
      }
    })
  },

  enlarge() {
    const show = (url) => wx.previewImage({ urls: [url], fail: () => wx.showToast({ title: "暂时无法放大预览", icon: "none" }) })
    if (this.data.kind === "weather") {
      if (this.data.weatherPreview) show(this.data.weatherPreview)
      return
    }
    if (!this.data.previewReady) return
    const owner = this.owner
    this.createSelectorQuery().select("#sheet").fields({ node: true }).exec(([result]) => {
      if (!result || !result.node || owner !== this.owner || this.pageHidden) return
      wx.canvasToTempFilePath({
        canvas: result.node, destWidth: 1200, destHeight: 1600,
        success: ({ tempFilePath }) => {
          if (owner === this.owner && !this.pageHidden) show(tempFilePath)
        },
        fail: () => wx.showToast({ title: "预览生成失败，请重试", icon: "none" }),
      })
    })
  },

  async save() {
    const session = this.pageSession
    if (!session || session !== workspace.current() || this.data.busy || this.data.diskBusy) return
    const model = this.model()
    const id = this.data.editing || (model.kind === "calendar" ? "LF-calendar.bin" : `LF-${model.kind}-${Date.now()}.bin`)
    this.buffer = null
    this.setData({ editing: id, busy: true, progress: "正在生成六色画面…", error: "" })
    try {
      await new Promise((resolve) => wx.nextTick(resolve))
      if (session !== this.pageSession) return
      const frame = widget.encode(model)
      this.setData({ progress: "准备传输…" })
      const result = await session.saveWidget(frame, id, (sent, total) => {
        if (session !== workspace.current() || session !== this.pageSession) return
        this.setData({ progress: sent >= total ? "等待相框上屏…" : `正在传输 ${Math.floor(sent * 100 / total)}%` })
      })
      if (session !== workspace.current() || session !== this.pageSession) return
      const registered = !result || result.registered !== false
      const enabled = result && typeof result.enabled === "boolean"
        ? result.enabled
        : (this.data.editingRule ? this.data.editingRule.enabled : true)
      const minutes = result && Number.isFinite(Number(result.minutes))
        ? Number(result.minutes)
        : (this.data.editingRule ? this.data.editingRule.minutes : 0)
      const rule = registered
        ? { id, enabled, minutes, label: durationLabel(minutes) }
        : null
      if (result && result.queued === false) {
        this.setData({
          editing: id,
          editingRule: rule,
          progress: registered
            ? (enabled ? "组件已保存，未安排上屏。" : "组件已保存，轮播已关闭。")
            : "组件已保存，但尚未登记轮播。",
        })
        return
      }
      this.setData({
        editing: id,
        editingRule: rule || this.data.editingRule || { id, enabled: true, minutes: 0, label: durationLabel(0) },
        progress: "已更新相框，可在图库调整顺序与停留时间。",
      })
    } catch (error) {
      if (session !== this.pageSession) return
      this.setData({
        editing: id,
        error: userMessage(error, "保存组件失败，请检查相框连接后重试。"),
        progress: error && error.saved === true && error.registered === false
          ? "组件已保存，但轮播登记失败，请重试。"
          : "",
      })
    } finally {
      if (session === this.owner) this.setData({ busy: false })
    }
  },

  detectLocation() {
    const session = this.pageSession
    if (!session || session !== workspace.current() || this.data.kind !== "weather" ||
        !this.data.playlist || this.data.playlistBusy || this.data.busy ||
        this.data.locating || this.data.searchingCity) {
      return Promise.resolve()
    }
    const ticket = this.locationTicket = (this.locationTicket || 0) + 1
    this.citySearchTicket = (this.citySearchTicket || 0) + 1
    this.setData({
      weatherError: "", weatherNotice: "", locatedPlace: "", locating: true,
      cityQuery: "", cityResults: [], selectedPlace: null, selectedIndex: -1, searchingCity: false,
    })
    const current = () => session === this.pageSession && workspace.current() === session &&
      ticket === this.locationTicket
    return location.requestLocationOnce()
      .then(async (result) => {
        if (!current()) return null
        const place = await session.lookupWeatherPlace(result.latitude, result.longitude)
        if (!current()) return null
        const placeText = location.placeLabel(place)
        if (!placeText) throw new Error("未获取到中文城市名")
        const candidate = {
          ...place,
          latitude: result.latitude,
          longitude: result.longitude,
          label: placeText,
        }
        this.setData({ locatedPlace: placeText })
        return candidate
      })
      .then((candidate) => {
        if (!candidate || !current()) return
        const { label } = candidate
        return new Promise((resolve) => {
          wx.showModal({
            title: "确认天气位置",
            content: `${label}\n确认后将写入相框`,
            confirmText: "保存位置",
            cancelText: "重新选择",
            success: ({ confirm }) => {
              if (!current()) {
                resolve()
                return
              }
              if (!confirm) {
                this.citySearchTicket = (this.citySearchTicket || 0) + 1
                this.setData({
                  editingPlace: true,
                  cityQuery: candidate.city || "",
                  cityResults: [],
                  selectedPlace: null,
                  selectedIndex: -1,
                  searchingCity: false,
                  locatedPlace: "",
                  weatherError: "已取消保存，请搜索并选择城市后保存位置。",
                })
                resolve()
                return
              }
              try {
                const change = this.buildPlaceChange(candidate)
                this.updateWeather(change).then(resolve, resolve)
              } catch (error) {
                this.setData({ weatherError: userMessage(error, "城市标签生成失败，请重新选择城市。") })
                resolve()
              }
            },
            fail: () => {
              if (current()) this.setData({ weatherError: "位置确认未完成，请重新获取或手动选城。" })
              resolve()
            },
          })
        })
      })
      .catch((error) => {
        if (!current()) return
        this.citySearchTicket = (this.citySearchTicket || 0) + 1
      this.setData({
          editingPlace: true,
          cityQuery: "",
          cityResults: [],
          selectedPlace: null,
          selectedIndex: -1,
          searchingCity: false,
          locatedPlace: "",
          weatherError: userMessage(
            error,
            "未能获取当前位置，请允许定位后重试；也可以直接输入城市名称。",
          ),
        })
      })
      .finally(() => {
        if (current()) this.setData({ locating: false })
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
      const weatherReady = Boolean(playlist.weather && playlist.weather.location_configured &&
        location.isValidCoordinate(playlist.weather.latitude, playlist.weather.longitude))
      const weatherVisible = Boolean(weatherReady && playlist.weather.configured && playlist.weather.enabled)
      const weatherPlaceLabel = playlist.weather ? location.placeLabel(playlist.weather) : ""
      this.citySearchTicket = (this.citySearchTicket || 0) + 1
      this.setData({
        playlist, duration: durationLabel(playlist.minutes),
        weatherLabel: playlist.weather ? durationLabel(playlist.weather.minutes) : "",
        editingPlace: false, searchingCity: false,
        cityQuery: "", cityResults: [], selectedPlace: null, selectedIndex: -1,
        locatedPlace: "", weatherPlaceLabel,
        weatherReady,
        weatherVisible,
      })
      if (weatherReady && !weatherPlaceLabel) this.backfillWeatherCity()
      if (playlist.weather && playlist.weather.busy) this.watchWeather(session)
      else {
        this.setData({ weatherBusy: false })
        if (weatherVisible) this.loadWeatherPreview(session)
      }
    } catch (error) {
      if (ticket === this.playlistTicket) {
        this.setData({
          playlistError: userMessage(error, "读取相框设置失败，请检查连接后重试。"),
          playlist: this.data.playlist,
        })
      }
    } finally {
      if (ticket === this.playlistTicket) this.setData({ playlistBusy: false })
    }
  },

  updateWeather(change) {
    if (this.data.playlistBusy || this.data.diskBusy || !this.data.playlist ||
        this.pageSession !== workspace.current()) {
      return Promise.resolve()
    }
    const { enabled, hours, minutes } = this.data.playlist.weather
    this.setData({ weatherError: "" })
    return this.syncPlaylist({ id: "@weather", enabled, hours, minutes, ...change })
  },

  buildPlaceChange(place) {
    if (!place || !location.isValidCoordinate(place.latitude, place.longitude)) {
      throw new Error("请先查询并选择一个城市。")
    }
    const displayLabel = cityLabels.cityDisplayName(place)
    const cityName = String(place.city || place.name || "").trim()
    if (!displayLabel || !cityName) throw new Error("未获取到中文城市名")
    const bitmap = cityLabels.renderCityLabel(displayLabel)
    return {
      latitude: location.roundCoordinate(place.latitude),
      longitude: location.roundCoordinate(place.longitude),
      province: String(place.province || "").trim(),
      city: cityName,
      name: String(place.name || "").trim(),
      city_bitmap: bitmap.hex,
    }
  },

  backfillWeatherCity() {
    const session = this.pageSession
    const weather = this.data.playlist && this.data.playlist.weather
    if (!session || session !== workspace.current() || session !== this.pageSession ||
        this.data.kind !== "weather" || this.data.editingPlace || !weather ||
        !weather.location_configured || weather.city ||
        !location.isValidCoordinate(weather.latitude, weather.longitude)) {
      return Promise.resolve()
    }
    const latitude = location.roundCoordinate(weather.latitude)
    const longitude = location.roundCoordinate(weather.longitude)
    // 老配置已保存坐标，只在页面补充附近地名，避免自动改写设备。
    const ticket = this.locationTicket
    return session.lookupWeatherPlace(latitude, longitude)
      .then(place => {
        if (session !== this.pageSession || session !== workspace.current() ||
            ticket !== this.locationTicket || this.data.kind !== "weather" ||
            this.data.editingPlace || this.data.playlist?.weather !== weather) return
        const label = location.placeLabel(place)
        if (label) this.setData({ weatherPlaceLabel: label + "附近" })
      })
      .catch(() => {}) // 旧坐标仍可使用，离线索引未覆盖时允许手动选城。
  },

  toggleWeather(event) {
    this.updateWeather({ enabled: event.detail.value })
  },

  chooseWeatherDuration() {
    if (this.data.diskBusy) {
      wx.showToast({ title: "请先在电脑上安全弹出相框磁盘", icon: "none" })
      return
    }
    if (this.data.playlistBusy || this.data.busy) {
      wx.showToast({ title: "正在同步天气设置，请稍候", icon: "none" })
      return
    }
    chooseDuration(false, (minutes) => this.updateWeather({ minutes }))
  },

  chooseHours() {
    if (this.data.diskBusy) {
      wx.showToast({ title: "请先在电脑上安全弹出相框磁盘", icon: "none" })
      return
    }
    if (this.data.playlistBusy || this.data.busy) {
      wx.showToast({ title: "正在同步天气设置，请稍候", icon: "none" })
      return
    }
    const choices = [6, 12, 24]
    wx.showActionSheet({
      itemList: choices.map((hours) => `${hours} 小时`),
      success: ({ tapIndex }) => this.updateWeather({ hours: choices[tapIndex] }),
    })
  },

  editPlace() {
    if (this.data.diskBusy) {
      wx.showToast({ title: "请先在电脑上安全弹出相框磁盘", icon: "none" })
      return
    }
    if (this.data.playlistBusy || this.data.busy) {
      wx.showToast({ title: "正在同步天气设置，请稍候", icon: "none" })
      return
    }
    this.locationTicket = (this.locationTicket || 0) + 1
    if (this.data.editingPlace) {
      this.citySearchTicket = (this.citySearchTicket || 0) + 1
      this.setData({
        editingPlace: false, cityQuery: "", cityResults: [], selectedPlace: null, selectedIndex: -1,
        locating: false, searchingCity: false, locatedPlace: "", weatherError: "",
      })
      return
    }
    this.citySearchTicket = (this.citySearchTicket || 0) + 1
    this.setData({
      editingPlace: true,
      cityQuery: "",
      cityResults: [],
      selectedPlace: null,
      selectedIndex: -1,
      searchingCity: false,
      locatedPlace: "",
      weatherError: "",
    })
  },

  changeCityQuery(event) {
    this.citySearchTicket = (this.citySearchTicket || 0) + 1
    this.setData({
      cityQuery: event.detail.value,
      cityResults: [],
      selectedPlace: null,
      selectedIndex: -1,
      searchingCity: false,
      weatherError: "",
    })
  },

  searchCity() {
    const session = this.pageSession
    const query = String(this.data.cityQuery || "").trim()
    if (!session || session !== workspace.current() || this.data.busy || this.data.playlistBusy ||
        this.data.searchingCity || this.data.locating) return Promise.resolve()
    if (!query) {
      this.setData({
        weatherError: "请输入城市名称。",
        cityResults: [], selectedPlace: null, selectedIndex: -1,
      })
      return Promise.resolve()
    }
    const ticket = this.citySearchTicket = (this.citySearchTicket || 0) + 1
    this.setData({
      searchingCity: true, weatherError: "", cityResults: [],
      selectedPlace: null, selectedIndex: -1, locatedPlace: "",
    })
    return session.searchWeatherCity(query)
      .then((places) => {
        if (session !== this.pageSession || workspace.current() !== session || ticket !== this.citySearchTicket) return
        const results = (places || []).map((place, index) => ({
          ...place,
          label: location.placeLabel(place),
          key: `${place.city}|${place.name}|${place.latitude}|${place.longitude}|${index}`,
        })).filter((place) => place.label)
        this.setData({
          cityResults: results,
          weatherError: results.length ? "" : `未查到“${query}”匹配的城市，请尝试输入完整城市名。`,
        })
      })
      .catch((error) => {
        if (session !== this.pageSession || workspace.current() !== session || ticket !== this.citySearchTicket) return
        this.setData({
          cityResults: [], selectedPlace: null, selectedIndex: -1,
          weatherError: userMessage(error, "城市查询失败，请检查网络后重试。"),
        })
      })
      .finally(() => {
        if (session === this.pageSession && workspace.current() === session && ticket === this.citySearchTicket) {
          this.setData({ searchingCity: false })
        }
      })
  },

  chooseCity(event) {
    const index = Number(event.currentTarget.dataset.index)
    const place = this.data.cityResults[index]
    if (!place || !location.isValidCoordinate(place.latitude, place.longitude)) return
    this.setData({
      selectedIndex: index,
      selectedPlace: place,
      locatedPlace: place.label || "",
      weatherError: "",
    })
  },

  savePlace() {
    const session = this.pageSession
    const place = this.data.selectedPlace
    if (!session || session !== workspace.current() || !place ||
        !location.isValidCoordinate(place.latitude, place.longitude)) {
      this.setData({ weatherError: "请先查询并选择一个城市。" })
      return Promise.resolve()
    }
    try {
      return this.updateWeather(this.buildPlaceChange(place))
    } catch (error) {
      this.setData({ weatherError: userMessage(error, "城市标签生成失败，请重新选择城市。") })
      return Promise.resolve()
    }
  },

  async refreshWeather() {
    const session = workspace.current()
    if (!session || session !== this.pageSession || this.data.weatherBusy ||
        this.data.playlistBusy || this.data.diskBusy) return
    if (!this.data.weatherReady) {
      this.setData({ weatherError: "请先确认天气位置。" })
      return
    }
    this.setData({ weatherBusy: true, weatherError: "", "playlist.weather.status": "正在安排更新…" })
    try {
      await session.refreshWeather()
      if (this.pageSession === session) this.watchWeather(session)
    } catch (error) {
      if (this.pageSession === session) {
        this.setData({
          weatherBusy: false,
          weatherError: userMessage(error, "更新天气请求失败，请检查相框连接。"),
          "playlist.weather.status": "更新请求失败",
        })
      }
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
        if (this.pageSession === session) {
          this.setData({
            weatherBusy: false,
            weatherError: userMessage(error, "读取天气更新状态失败，请检查相框连接。"),
          })
        }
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
        this.setData({
          weatherPreviewLoading: false,
          weatherPreviewError: userMessage(error, "暂时无法读取天气预览。"),
        })
      }
    }
  },

  async toggleWidgetRule(event) {
    const session = workspace.current()
    const rule = this.data.editingRule
    if (!session || !rule || this.data.busy || this.data.playlistBusy || this.data.diskBusy) return
    const enabled = Boolean(event.detail.value)
    this.setData({ playlistBusy: true, error: "" })
    try {
      await session.playlist({ id: rule.id, enabled, minutes: rule.minutes })
      if (session === workspace.current()) {
        this.setData({ editingRule: { ...rule, enabled } })
      }
    } catch (error) {
      if (session === workspace.current()) {
        this.setData({
          error: userMessage(error, "更新轮播设置失败，请稍后重试。"),
          editingRule: rule,
        })
      }
    } finally {
      if (session === workspace.current()) this.setData({ playlistBusy: false })
    }
  },

  closeWidget() {
    const session = workspace.current()
    const id = this.data.editing
    if (!id || this.data.busy || this.data.playlistBusy || this.data.diskBusy) return
    wx.showModal({
      title: "关闭组件",
      content: `从相框关闭并移除「${this.data.title || this.data.heading}」？移除后可随时重新创建。`,
      confirmText: "确认关闭",
      success: (res) => { if (res.confirm && session === workspace.current() && id === this.data.editing) this.confirmCloseWidget(id) },
    })
  },

  async confirmCloseWidget(id) {
    const session = workspace.current()
    if (!session) return
    this.setData({ busy: true, error: "", progress: "" })
    try {
      if (typeof session.removeWidget === "function") {
        try {
          await session.removeWidget(id)
        } catch (error) {
          if (error.status !== 404) throw error
          await session.remove("sd", id)
        }
      } else {
        await session.remove("sd", id)
      }
      if (session !== workspace.current()) return
      wx.showToast({ title: "已从相框移除", icon: "none" })
      this.back()
    } catch (error) {
      if (session === workspace.current()) this.setData({ error: userMessage(error, "移除组件失败，请检查相框连接。") })
    } finally {
      if (session === this.owner) this.setData({ busy: false })
    }
  },

})
