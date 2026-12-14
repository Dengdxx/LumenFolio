const { durationLabel, chooseDuration } = require("../../frame/duration")
const { bmpFromThumb, writeThumbnail, removeFile } = require("../../frame/thumb")
const workspace = require("../../frame/workspace")

const MAX_THUMB_CACHE = 64

function thumbCacheKey(id, picture) {
  return `${id}:${picture && picture.revision ? picture.revision : ""}`
}

function wifiPrewarmLabel(session) {
  if (!session || session.link.kind !== "bluetooth") return ""
  if (session.wifiWarmState === "ready") return "Wi-Fi 预览就绪"
  if (session.wifiWarmState === "warming") return "Wi-Fi 预唤醒中…"
  if (session.wifiWarmState === "unavailable") return "重试 Wi-Fi 唤醒"
  return "准备 Wi-Fi…"
}

Page({
  data: {
    connected: false,
    source: "sd",
    pictures: [],
    next: "",
    sd: "",
    wifiPrewarmLabel: "",
    rule: null,
    selected: "",
    preview: "",
    previewLoading: false,
    previewError: "",
    busy: false,
    orderBusy: false,
    dragPressedIndex: -1,
    draggingIndex: -1,
    error: "",
  },

  onShow() {
    this.pageHidden = false
    this.resetDragState()
    if (!this.unsubscribe) {
      this.unsubscribe = workspace.subscribe(() => {
        if (!this.pageHidden) this.syncWifiPrewarm()
      })
    }
    const session = workspace.current()
    if (this.cachedSession !== session) {
      this.clearThumbCache()
      this.cachedSession = session
    }
    if (!session) {
      this.setData({
        connected: false,
        pictures: [],
        next: "",
        wifiPrewarmLabel: "",
        selected: "",
        preview: "",
        previewLoading: false,
        previewError: "",
        orderBusy: false,
        dragPressedIndex: -1,
        draggingIndex: -1,
        error: "",
      })
      return
    }
    this.setData({ connected: true, selected: "", preview: "", wifiPrewarmLabel: wifiPrewarmLabel(session) })
    this.refresh()
  },

  syncWifiPrewarm() {
    const label = wifiPrewarmLabel(workspace.current())
    if (label !== this.data.wifiPrewarmLabel) {
      this.setData({ wifiPrewarmLabel: label })
    }
  },

  retryPrewarm() {
    const session = workspace.current()
    if (!session || session.link.kind !== "bluetooth" || session.wifiWarmState === "warming") return
    this.prewarm(true)
    this.syncWifiPrewarm()
  },

  onTabItemTap(event) {
    const pagePath = String(event && event.pagePath || "").replace(/^\//, "")
    if (pagePath && pagePath !== "pages/gallery/index") return
    // 仅在图库页已停留且空闲时由重复点击触发；首次切换由 onShow -> refresh 串行完成后启动预热。
    if (!this.pageHidden && !this.data.busy) this.prewarm(true)
  },

  /** 进入图库或主动重触发后台 Wi-Fi 预唤醒；局域网就绪后后台预取全部未缓存照片。 */
  prewarm(force = false) {
    const session = workspace.current()
    if (!session || this.pageHidden) return
    if (session.link.kind === "wifi") {
      this.prefetchThumbs()
      return
    }
    if (!force && session.wifiWarmState === "ready" && session.lanSession) {
      this.prefetchThumbs()
      return
    }
    const task = session.prewarmWifi()
    if (task) task.then((lan) => {
      if (!lan || this.pageHidden || session !== workspace.current()) return
      // 首次 BLE 读取失败后，改用已校验的局域网会话补取清单。
      if (this.listFailed && !this.data.busy) this.refresh(true)
      else this.prefetchThumbs()
    })
  },

  async prefetchThumbs() {
    const session = workspace.current()
    if (this.prefetchRunning || this.prefetchPaused || !session || this.pageHidden) return
    if (session.link.kind !== "wifi" && !session.lanSession) return
    const candidates = this.data.pictures || []
    if (!candidates.length) return
    this.prefetchRunning = true
    try {
      for (const item of candidates) {
        if (this.pageHidden || this.prefetchPaused || this.data.previewLoading || this.data.busy || session !== workspace.current()) break
        const key = thumbCacheKey(item.id, item)
        if (this.thumbCache && this.thumbCache.has(key)) continue
        this.prefetchTargetId = item.id
        const task = (async () => {
          const thumb = await session.thumbnail(this.data.source, item.id, 2, "lth2")
          if (this.pageHidden || session !== workspace.current()) return false
          const path = await writeThumbnail(bmpFromThumb(thumb.data, thumb.width, thumb.height))
          if (this.pageHidden || session !== workspace.current()) {
            removeFile(path)
            return false
          }
          this.saveThumbCache(key, path)
          return true
        })()
        this.prefetchInFlight = task
        try {
          const ok = await task
          if (!ok) break
        } catch {
          break
        } finally {
          if (this.prefetchInFlight === task) {
            this.prefetchInFlight = null
            this.prefetchTargetId = ""
          }
        }
      }
    } finally {
      this.prefetchRunning = false
    }
  },

  goConnect() {
    wx.switchTab({ url: "/pages/connect/index" })
  },

  goWidgets() {
    wx.switchTab({ url: "/pages/widgets/index" })
  },

  onHide() {
    this.pageHidden = true
    if (this.unsubscribe) {
      this.unsubscribe()
      this.unsubscribe = null
    }
  },

  onUnload() {
    if (this.unsubscribe) {
      this.unsubscribe()
      this.unsubscribe = null
    }
    this.resetDragState()
    this.clearThumbCache()
  },

  clearThumbCache() {
    if (this.thumbCache) {
      for (const path of this.thumbCache.values()) removeFile(path)
      this.thumbCache.clear()
    }
    this.thumbPath = ""
  },

  saveThumbCache(key, path) {
    if (!this.thumbCache) this.thumbCache = new Map()
    const previous = this.thumbCache.get(key)
    if (previous && previous !== path) removeFile(previous)
    this.thumbCache.delete(key)
    this.thumbCache.set(key, path)
    while (this.thumbCache.size > MAX_THUMB_CACHE) {
      const oldestKey = this.thumbCache.keys().next().value
      const oldestPath = this.thumbCache.get(oldestKey)
      this.thumbCache.delete(oldestKey)
      if (oldestPath && oldestPath !== this.thumbPath) removeFile(oldestPath)
    }
  },

  noop() {},

  resetDragState() {
    clearTimeout(this.dragHoldTimer)
    this.dragHoldTimer = null
    this.dragActive = false
    this.dragTouchIndex = -1
    this.dragFrom = -1
    this.dragTo = -1
    this.dragStartX = 0
    this.dragStartY = 0
    this.dragLastY = 0
    this.dragStepPx = 0
  },

  onDragTouchStart(event) {
    if (this.data.orderBusy || this.savingRule || this.data.pictures.length < 2) return
    const index = Number(event.currentTarget.dataset.index)
    const touch = event.touches && event.touches[0]
    if (!touch || !Number.isInteger(index) || index < 0 || index >= this.data.pictures.length) return
    clearTimeout(this.dragHoldTimer)
    this.dragTouchIndex = index
    this.dragStartX = touch.clientX
    this.dragStartY = touch.clientY
    this.dragLastY = touch.clientY
    this.setData({ dragPressedIndex: index })
    this.dragHoldTimer = setTimeout(() => {
      this.dragHoldTimer = null
      this.activateDrag(index)
    }, 200)
  },

  startDrag(event) {
    const index = Number(event.currentTarget.dataset.index)
    const touch = (event.touches && event.touches[0]) || (event.changedTouches && event.changedTouches[0])
    if (touch) {
      this.dragStartX = touch.clientX
      this.dragStartY = touch.clientY
      this.dragLastY = touch.clientY
    }
    this.activateDrag(index)
  },

  activateDrag(index) {
    if (this.dragActive || this.data.orderBusy || this.savingRule || this.data.pictures.length < 2) return
    if (!Number.isInteger(index) || index < 0 || index >= this.data.pictures.length) return
    clearTimeout(this.dragHoldTimer)
    this.dragHoldTimer = null
    this.dragActive = true
    this.dragFrom = index
    this.dragTo = index
    this.dragStepPx = 0
    this.previewRequest = (this.previewRequest || 0) + 1
    if (wx.vibrateShort) wx.vibrateShort({ type: "light" })

    const collapse = this.data.selected ? { selected: "", preview: "", previewLoading: false, previewError: "", rule: null } : {}
    this.setData({ ...collapse, dragPressedIndex: -1, draggingIndex: index, error: "" }, () => this.measureDragStep())
  },

  measureDragStep() {
    wx.createSelectorQuery().in(this).selectAll(".gallery-item").boundingClientRect((rects) => {
      if (!this.dragActive || !rects || rects.length === 0) return
      if (rects.length >= 2) {
        this.dragStepPx = Math.max(40, rects[1].top - rects[0].top)
      } else {
        this.dragStepPx = Math.max(40, rects[0].height + 10)
      }
      this.updateDragLayout(this.dragLastY - this.dragStartY)
    }).exec()
  },

  onDragTouchMove(event) {
    const touch = event.touches && event.touches[0]
    if (!touch) return
    this.dragLastY = touch.clientY
    if (!this.dragActive) {
      if (this.dragHoldTimer) {
        const dx = Math.abs(touch.clientX - this.dragStartX)
        const dy = Math.abs(touch.clientY - this.dragStartY)
        if (dx > 16 || dy > 16) {
          clearTimeout(this.dragHoldTimer)
          this.dragHoldTimer = null
          if (this.data.dragPressedIndex !== -1) this.setData({ dragPressedIndex: -1 })
        }
      }
      return
    }
    this.updateDragLayout(touch.clientY - this.dragStartY)
  },

  updateDragLayout(rawOffset) {
    const count = this.data.pictures.length
    const step = this.dragStepPx || 74
    const from = this.dragFrom
    if (from < 0 || from >= count) return
    const minOffset = -from * step
    const maxOffset = (count - 1 - from) * step
    const offset = Math.max(minOffset, Math.min(maxOffset, rawOffset))
    const to = Math.max(0, Math.min(count - 1, from + Math.round(offset / step)))
    this.dragTo = to

    const patch = {}
    for (let i = 0; i < count; i += 1) {
      let style = ""
      if (i === from) {
        style = `transform: translateY(${offset.toFixed(1)}px);`
      } else if (from < to && i > from && i <= to) {
        style = `transform: translateY(${-step}px);`
      } else if (from > to && i >= to && i < from) {
        style = `transform: translateY(${step}px);`
      }
      if ((this.data.pictures[i].dragStyle || "") !== style) {
        patch[`pictures[${i}].dragStyle`] = style
      }
    }
    if (Object.keys(patch).length) this.setData(patch)
  },

  async onDragTouchEnd() {
    const hadPressed = this.data.dragPressedIndex !== -1
    if (!this.dragActive) {
      this.resetDragState()
      if (hadPressed) this.setData({ dragPressedIndex: -1 })
      return
    }
    const from = this.dragFrom
    const to = this.dragTo
    this.resetDragState()

    const previous = this.data.pictures.map((item) => ({ ...item, dragStyle: "" }))
    if (from < 0 || to < 0 || from === to || from >= previous.length || to >= previous.length) {
      this.setData({ dragPressedIndex: -1, draggingIndex: -1, pictures: previous })
      return
    }
    const next = previous.slice()
    const [moved] = next.splice(from, 1)
    next.splice(to, 0, moved)
    this.setData({ dragPressedIndex: -1, draggingIndex: -1, pictures: next, orderBusy: true, error: "" })

    const session = workspace.current()
    if (!session) {
      this.setData({ orderBusy: false })
      return
    }
    try {
      await session.playlist({ order: next.map((item) => item.id) })
      wx.showToast({ title: "播放顺序已更新", icon: "none" })
    } catch (error) {
      this.setData({ pictures: previous, error: error.message || "保存播放顺序失败" })
    } finally {
      this.setData({ orderBusy: false })
    }
  },

  async refresh(retrying = false) {
    const session = workspace.current()
    this.listFailed = false
    this.setData({ busy: true, error: "" })
    try {
      if (session.link.kind === "bluetooth") {
        if (session.lanSession) {
          try {
            await this.refreshWifi(session.lanSession)
            session.setWifiWarmState("ready", session.lanSession.link.host)
            return
          } catch {
            session.lanSession = null
            session.setWifiWarmState("idle")
          }
        }
        await this.refreshBluetooth(session)
      } else {
        await this.refreshWifi(session)
      }
    } catch (error) {
      this.listFailed = true
      this.setData({ error: error.message })
    } finally {
      this.setData({ busy: false })
      if (!this.listFailed || !retrying) this.prewarm()
    }
  },

  async refreshWifi(session) {
    const [storage, page] = await Promise.all([
      session.storage(),
      session.pictures(this.data.source),
    ])
    const pictures = page.pictures.map((picture) => present(picture, this.data.source))
    if (!pictures.length) this.clearThumbCache()
    const current = pictures.find((item) => item.id === this.data.selected)
    this.setData({
      sd: storage.sd,
      pictures,
      next: page.next,
      selected: current ? current.id : "",
      rule: current ? current.rule : null,
      ...(current ? {} : { preview: "", previewLoading: false, previewError: "" }),
    })
  },

  /**
   * 蓝牙同一时刻只跑一个 HTTP 请求，并发发出会让整页一起失败。
   * 先拿到列表，再补容量；失败只提示，不清掉已经显示的列表。
   */
  async refreshBluetooth(session) {
    const page = await session.pictures(this.data.source)
    const pictures = page.pictures.map((picture) => present(picture, this.data.source))
    if (!pictures.length) this.clearThumbCache()
    const current = pictures.find((item) => item.id === this.data.selected)
    this.setData({
      pictures,
      next: page.next,
      selected: current ? current.id : "",
      rule: current ? current.rule : null,
    })
    try {
      const storage = await session.storage()
      this.setData({ sd: storage.sd })
    } catch (error) {
      this.setData({ error: error.message })
    }
  },

  async more() {
    const session = workspace.current()
    if (!session || !this.data.next || this.data.busy || this.data.orderBusy) return
    this.setData({ busy: true })
    try {
      const page = await session.pictures(this.data.source, this.data.next)
      const source = this.data.source
      this.setData({ pictures: this.data.pictures.concat(page.pictures.map((picture) => present(picture, source))), next: page.next })
    } catch (error) {
      this.setData({ error: error.message })
    } finally {
      this.setData({ busy: false })
      this.prefetchThumbs()
    }
  },

  async openPicture(event) {
    const session = workspace.current()
    if (this.savingRule || this.dragActive || this.data.orderBusy) return
    const id = event.currentTarget.dataset.id
    if (this.data.selected === id) {
      this.previewRequest = (this.previewRequest || 0) + 1
      this.setData({ selected: "", preview: "", previewLoading: false, previewError: "", rule: null, error: "" })
      return
    }
    const picture = this.data.pictures.find((item) => item.id === id)
    const cacheKey = thumbCacheKey(id, picture)
    const cached = this.thumbCache && this.thumbCache.get(cacheKey)
    if (cached) {
      this.previewRequest = (this.previewRequest || 0) + 1
      this.thumbCache.delete(cacheKey)
      this.thumbCache.set(cacheKey, cached)
      this.thumbPath = cached
      this.setData({ selected: id, rule: picture && picture.rule, preview: cached, previewLoading: false, previewError: "", error: "" })
      return
    }
    this.setData({ rule: picture && picture.rule })
    const request = (this.previewRequest || 0) + 1
    this.previewRequest = request
    this.prefetchPaused = true
    this.setData({ selected: id, preview: "", previewLoading: true, previewError: "", error: "" })
    try {
      if (this.prefetchTargetId === id && this.prefetchInFlight) {
        await this.prefetchInFlight.catch(() => {})
        if (this.previewRequest !== request) return
        const hit = this.thumbCache && this.thumbCache.get(cacheKey)
        if (hit) {
          this.thumbPath = hit
          this.setData({ preview: hit, previewLoading: false, previewError: "" })
          return
        }
      }
      const t0 = Date.now()
      const scale = 2
      let thumb
      try {
        thumb = await session.thumbnail(this.data.source, id, scale, "lth2")
      } catch (err) {
        if (!err || err.status !== 429) throw err
        await new Promise((r) => setTimeout(r, 150))
        thumb = await session.thumbnail(this.data.source, id, scale, "lth2")
      }
      const tNet = Date.now()
      const bmpBuf = bmpFromThumb(thumb.data, thumb.width, thumb.height)
      const tBmp = Date.now()
      const path = await writeThumbnail(bmpBuf)
      const tWrite = Date.now()
      console.log("[thumb]", id, {
        bytes: thumb.data.byteLength,
        netMs: tNet - t0,
        bmpMs: tBmp - tNet,
        writeMs: tWrite - tBmp,
        totalMs: tWrite - t0,
      })
      if (this.previewRequest !== request) {
        removeFile(path)
        return
      }
      this.thumbPath = path
      this.saveThumbCache(cacheKey, path)
      this.setData({ preview: path, previewLoading: false, previewError: "" })
    } catch (error) {
      if (this.previewRequest === request) {
        this.setData({ preview: "", previewLoading: false, previewError: error.message || "预览加载失败" })
      }
    } finally {
      if (this.previewRequest === request) {
        this.prefetchPaused = false
        this.prefetchThumbs()
      }
    }
  },

  togglePhoto(event) {
    this.savePhotoRule({ ...this.data.rule, enabled: event.detail.value })
  },

  choosePhotoDuration() {
    const rule = this.data.rule
    if (!this.data.busy) chooseDuration(true, (minutes) => this.savePhotoRule({ ...rule, minutes }))
  },

  async savePhotoRule(rule) {
    const session = workspace.current()
    if (!session || this.data.busy || this.data.selected !== rule.id) return
    this.setData({ busy: true, error: "" })
    try {
      this.savingRule = true
      const { id, enabled, minutes } = rule
      await session.playlist({ id, enabled, minutes })
      if (session !== workspace.current()) return
      const pictures = this.data.pictures.map((item) => item.id === id ? present({ ...item, enabled, minutes }, "sd") : item)
      const selected = pictures.find((item) => item.id === this.data.selected)
      this.setData({ pictures, rule: selected ? selected.rule : null })
    } catch (error) {
      this.setData({ error: error.message, rule: this.data.rule })
    } finally {
      this.savingRule = false
      this.setData({ busy: false })
    }
  },

  async display() {
    const session = workspace.current()
    if (!session || !this.data.selected) return
    this.setData({ busy: true, error: "" })
    try {
      await session.display(this.data.source, this.data.selected)
      wx.showToast({ title: "已安排刷新", icon: "none" })
    } catch (error) {
      this.setData({ error: error.message })
    } finally {
      this.setData({ busy: false })
      this.prefetchThumbs()
    }
  },

  remove() {
    const picture = this.data.pictures.find((item) => item.id === this.data.selected)
    if (!picture || !picture.removable) return
    wx.showModal({
      title: "删除图片",
      content: `删除 SD 卡中的「${picture.name}」？`,
      confirmText: "确认删除",
      success: (result) => { if (result.confirm) this.confirmRemove() },
    })
  },

  async confirmRemove() {
    const session = workspace.current()
    this.previewRequest = (this.previewRequest || 0) + 1
    this.setData({ busy: true, error: "" })
    try {
      const removedId = this.data.selected
      await session.remove(this.data.source, removedId)
      if (this.thumbCache) {
        const prefix = `${removedId}:`
        for (const [key, path] of this.thumbCache.entries()) {
          if (key.startsWith(prefix)) {
            this.thumbCache.delete(key)
            removeFile(path)
          }
        }
      }
      this.thumbPath = ""
      this.setData({ selected: "", preview: "", previewLoading: false })
      await this.refresh()
    } catch (error) {
      this.setData({ error: error.message, busy: false })
    }
  },
})

function present(picture, source) {
  const isWeather = Boolean(picture.id) && picture.id.toLowerCase() === "weather.bin"
  const component = /^LF-(calendar|memo|countdown)(?:-\d{13})?\.bin$/.exec(picture.id)
  const label = component && { calendar: "日历", memo: "备忘录", countdown: "纪念日" }[component[1]]
  const isWidget = Boolean(isWeather || label)
  const displayName = isWidget ? picture.name : String(picture.name || picture.id || "").replace(/\.bin$/i, "")
  return {
    ...picture,
    name: displayName,
    label,
    isWeather,
    isWidget,
    dragStyle: "",
    rule: typeof picture.enabled === "boolean" ? {
      id: picture.id, enabled: picture.enabled, minutes: picture.minutes, label: durationLabel(picture.minutes),
    } : null,
    removable: source === "sd" && Boolean(picture.id) && !isWidget,
  }
}
