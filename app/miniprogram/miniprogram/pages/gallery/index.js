const live = require("../../frame/live")
const { durationLabel, chooseDuration } = require("../../frame/duration")
const { MAX_THUMB_CACHE, cacheThumbnail, bmpFromThumb, writeThumbnail, removeFile, loadThumbIndex, saveThumbIndex } = require("../../frame/thumb")
const workspace = require("../../frame/workspace")
const { normalizeFrameName, isProtectedFrameName, frameNameError } = require("../../frame/protocol")
const { userMessage } = require("../../frame/errors")

const { readGallery, saveGallery, sessionScope, thumbCacheKey } = require("../../frame/gallery-cache")

Page({
  data: {
    connected: false,
    source: "sd",
    pictures: [],
    next: "",
    sd: "",
    sdMounted: false,
    snapshot: false,
    snapshotTime: "",
    rule: null,
    selected: "",
    preview: "",
    previewLoading: false,
    previewError: "",
    busy: false,
    orderBusy: false,
    renameOpen: false,
    renameValue: "",
    canRename: false,
    renameBusy: false,
    dragPressedIndex: -1,
    draggingIndex: -1,
    error: "",
  },

  onShow() {
    this.pageHidden = false
    this.inShow = true
    try {
      live.observe(this, workspace)
      this.previewRequest = (this.previewRequest || 0) + 1
      this.resetDragState()
      if (!this.unsubscribe) {
        this.unsubscribe = workspace.subscribe((session) => {
          if (this.pageHidden) return
          if (session !== this.cachedSession) this.showSession(session)
        })
      }
      const session = workspace.current()
      const previousSession = this.cachedSession
      const checkGeneration = Boolean(session && previousSession === session &&
        typeof session.checkStorageGeneration === "function")
      this.showSession(session, checkGeneration)
      if (checkGeneration) this.checkStorageGeneration(session)
    } finally {
      this.inShow = false
    }
  },

  onFrameStatus(session, status, wasLocked) {
    // 连接可能在别的页面完成；图库可见时直接跟随当前会话，不能等退出重进。
    if (session !== this.cachedSession) {
      this.showSession(session, Boolean(this.inShow))
      return
    }
    if (!status || !session) return
    // 上传结束时图库可能已经打开，避免把旧索引写回并覆盖取景页的预览。
    const uploadKey = session.readState?.uploadKey
    if (uploadKey !== this.uploadKey) {
      this.uploadKey = uploadKey
      if (session === this.cachedSession) this.thumbCache = loadThumbIndex()
    }
    const version = status.gallery_version
    const changed = (this.version != null && version !== this.version) ||
      (this.unmounted && status.mounted === true)
    this.unmounted = status.mounted === false
    this.version = version
    if (this.data.diskBusy || status.mounted === false) {
      this.cancelPrefetch()
      this.cancelThumb()
      this.resetDragState()
      this.setData({ snapshot: true, renameOpen: false, sd: "", sdMounted: false })
      return
    }
    if (!wasLocked && !changed) return
    if (session !== this.cachedSession || this.pageHidden) return
    this.queueRefresh(session)
  },

  queueRefresh(session) {
    clearTimeout(this.refreshTimer)
    if (this.pageHidden || session !== workspace.current() || this.data.diskBusy) return
    if (this.refreshPending) {
      this.storageRefreshPending = true
    } else if (this.data.busy || this.data.orderBusy || this.savingRule || this.dragActive) {
      this.refreshTimer = setTimeout(() => this.queueRefresh(session), 250)
    } else {
      this.refresh(false, true)
    }
  },

  async checkStorageGeneration(session = workspace.current()) {
    if (!session || typeof session.checkStorageGeneration !== "function" || this.pageHidden) return
    try {
      const changed = await session.checkStorageGeneration(2500)
      if (session !== workspace.current() || this.pageHidden) return
      if (this.data.busy || this.data.orderBusy) {
        if (changed) this.queueRefresh(session)
        return
      }
      if (changed) await this.refresh(false, true)
      else if (!this.loadingSession && !this.refreshPending) await this.refresh()
    } catch {
      if (session === workspace.current() && !this.pageHidden && !this.data.busy &&
          !this.data.orderBusy && !this.loadingSession && !this.refreshPending) {
        await this.refresh()
      }
    }
  },

  showSession(session, skipRefresh = false) {
    const retain = this.data.snapshot && session && this.cacheOwner?.identity === session.identity &&
      this.data.preview && this.data.selected ? {
        selected: this.data.selected, preview: this.data.preview, rule: this.data.rule,
      } : {}
    if (this.cachedSession !== session) {
      this.cancelPrefetch()
      this.cancelThumb()
      this.previewRequest += 1
      this.loadingSession = null
      this.refreshPending = false
      this.storageRefreshPending = false
      this.setData({ pictures: [], sd: "", next: "", busy: false, orderBusy: false })
      this.prefetchFull = false
      this.thumbCache = loadThumbIndex()
      this.cachedSession = session
    }
    const saved = readGallery(session && session.identity)
    const card = session && session.lastStatus && session.lastStatus.card_id
    const usable = saved && (!card || !saved.card || card === saved.card) &&
      (!session || !session.lastStatus || (saved.usb || 0) === (session.lastStatus.usb_revision || 0))
    this.cacheOwner = session || (usable ? { identity: saved.identity, usb: saved.usb } : null)
    const pictures = usable ? saved.pictures.map(item => present(item, "sd")) : []
    const showSaved = !session || !this.data.pictures.length || this.data.snapshot
    this.setData({
      connected: Boolean(session), selected: "", preview: "", previewLoading: false,
      previewError: "", renameOpen: false, renameValue: "", renameBusy: false, error: "",
      ...(usable ? retain : {}),
      ...(showSaved ? {
        pictures, snapshot: Boolean(pictures.length), next: "",
        snapshotTime: usable ? new Date(saved.updated).toLocaleString() : "",
      } : {}),
    })
    if (!session) return
    if (this.data.diskBusy || session.lastStatus?.mounted === false) {
      this.setData({ snapshot: true })
      return
    }
    this.focusCurrent(session)
    // 同一会话已经在拉列表时不要再发一次：冷启动时旧页面还没回包，
    // 新页面会重复请求 /frames 与 /frames/storage，蓝桥只有一条通道时后一条会挤掉前一条。
    if (!skipRefresh && this.loadingSession !== session && !this.refreshPending) this.refresh()
  },

  focusCurrent(session) {
    const id = session.focusFrame
    if (!id || this.pageHidden) return
    const index = this.data.pictures.findIndex(item => item.id === id)
    if (index < 0) {
      if (this.data.snapshot || this.data.busy) return
      if (this.data.next) this.more()
      else session.focusFrame = ""
      return
    }
    if (this.data.snapshot && !this.thumbCache?.has(thumbCacheKey(session, this.data.pictures[index]))) return
    session.focusFrame = ""
    if (id !== this.data.selected) this.openPicture({ currentTarget: { dataset: { id } } })
    // tab 入场动画和快照替换都可能重置滚动位置，在布局稳定后复核一次。
    const active = () => !this.pageHidden && session === workspace.current() && this.data.selected === id
    const align = () => {
      if (!active()) return
      const row = this.data.pictures.findIndex(item => item.id === id)
      if (row < 0) return
      const query = wx.createSelectorQuery().in(this)
      query.select("#pic-" + row).boundingClientRect()
      query.selectViewport().scrollOffset()
      query.exec(([rect, viewport]) => {
        if (!active() || !rect || !viewport || Math.abs(rect.top - 12) < 2) return
        wx.pageScrollTo({ scrollTop: Math.max(0, viewport.scrollTop + rect.top - 12), duration: 0 })
      })
    }
    wx.nextTick(align)
    clearTimeout(this.alignTimer)
    this.alignTimer = setTimeout(align, 380)
  },

  enlarge() {
    const path = this.data.preview
    if (path) wx.previewImage({ current: path, urls: [path] })
  },

  /**
   * 手动重新读取清单与容量。
   *
   * 读缓存没有到期时间，只在写操作后失效。相框被换卡、别的 App 上传、
   * 或者相框自己改了内容之后，缓存里的清单已经过期，必须显式重取；
   * 缩略图按版本号复用，没变的图片不会重复下载。
   */
  async reload() {
    if (!workspace.current()) return this.goConnect()
    if (this.data.diskBusy) {
      wx.showToast({ title: "请先在电脑上安全弹出相框磁盘", icon: "none" })
      return
    }
    if (this.data.busy || this.data.orderBusy) {
      wx.showToast({ title: "正在处理，请稍候", icon: "none" })
      return
    }
    await this.refresh(false, true)
  },

  /** 只有缺图或蓝牙清单失败时才申请高速通道。 */
  prewarm() {
    const session = workspace.current()
    if (!session || this.data.diskBusy || this.pageHidden || this.prefetchFull) return
    if (!this.listFailed && (this.thumbCache?.size >= MAX_THUMB_CACHE || !this.data.pictures.some(item =>
      !this.thumbCache?.has(thumbCacheKey(session, item))))) return
    if (session.link.kind === "wifi") {
      this.prefetchThumbs()
      return
    }
    if (session.lanSession && !this.listFailed) {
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

  /** 前台点击和后台预取共用一个下载槽，避免冷启动时挤满相框的缩略图队列。 */
  async loadThumb(session, item, signal) {
    const key = thumbCacheKey(session, item)
    const current = () => !(signal && signal.aborted) && !this.pageHidden && session === workspace.current() &&
      this.data.pictures.some((picture) => thumbCacheKey(session, picture) === key)
    const start = Date.now()
    let thumb
    try {
      thumb = await session.thumbnail(this.data.source, item.id, 2, "lth2", signal)
    } catch (error) {
      if (error.status !== 429 || !current()) throw error
      await new Promise((resolve) => setTimeout(resolve, 180))
      if (!current()) return
      thumb = await session.thumbnail(this.data.source, item.id, 2, "lth2", signal)
    }
    if (!current()) return
    const received = Date.now()
    const bmp = bmpFromThumb(thumb.data, thumb.width, thumb.height)
    const decoded = Date.now()
    let path
    try {
      path = await writeThumbnail(bmp)
    } catch (error) {
      if (!/storage limit|quota|ENOSPC|no space left/i.test(error.message)) throw error
      // 预取遇到空间限制就停止。点击时只回收本程序生成的旧预览，复用已解码的数据。
      this.prefetchFull = true
      if (!current() || (signal && this.data.selected !== item.id)) throw error
      this.evictOldThumbs()
      path = await writeThumbnail(bmp)
    }
    if (!current()) {
      removeFile(path)
      return
    }
    console.log("[thumb]", item.id, {
      bytes: thumb.data.byteLength, netMs: received - start, bmpMs: decoded - received,
      writeMs: Date.now() - decoded, totalMs: Date.now() - start,
    })
    this.saveThumbCache(key, path)
    return path
  },

  async fetchThumb(session, item, signal) {
    const task = this.loadThumb(session, item, signal)
    this.thumbInFlight = task
    this.thumbInFlightId = item.id
    this.thumbSignal = signal || null
    try {
      return await task
    } finally {
      if (this.thumbInFlight === task) {
        this.thumbInFlight = null
        this.thumbInFlightId = ""
        this.thumbSignal = null
      }
    }
  },

  /** 只取消后台缩略图 GET。同一张图保留在途请求供点击复用。 */
  cancelPrefetch(exceptId) {
    const signal = this.prefetchSignal
    if (!signal || signal.id === exceptId || signal.aborted) return
    signal.aborted = true
    if (signal.cancel) signal.cancel()
  },

  /** 快速切图时取消上一张缩略图，避免它传完才轮到新选择。 */
  cancelThumb(exceptId) {
    const signal = this.thumbSignal
    if (!signal || signal.id === exceptId || signal.aborted) return
    signal.aborted = true
    if (signal.cancel) signal.cancel()
  },

  async prefetchThumbs() {
    const session = workspace.current()
    if (this.prefetchRunning || !session || this.pageHidden || this.data.previewLoading || this.data.busy) return
    if (this.data.diskBusy || this.data.snapshot || (session.link.kind !== "wifi" && !session.lanSession)) return
    this.prefetchRunning = true
    try {
      for (const item of this.data.pictures) {
        if (this.thumbInFlight) await this.thumbInFlight.catch(() => {})
        if (this.pageHidden || this.data.previewLoading || this.data.busy || session !== workspace.current()) break
        if (item.label && !item.title) {
          const channel = session.lanSession || session
          const model = await channel.widget(item.id).catch(() => null)
          if (this.pageHidden || session !== workspace.current() || this.data.busy) break
          const index = this.data.pictures.indexOf(item)
          if (index >= 0 && model && model.title) this.setData({ [`pictures[${index}].title`]: model.title })
          if (this.data.previewLoading) break
        }
        const key = thumbCacheKey(session, item)
        if (this.thumbCache && this.thumbCache.has(key)) continue
        if (this.prefetchFull || this.thumbCache?.size >= MAX_THUMB_CACHE) continue
        const signal = { id: item.id, aborted: false }
        this.prefetchSignal = signal
        try {
          await this.fetchThumb(session, item, signal)
        } catch (error) {
          if (error.cancelled) break
          console.warn("[thumb] prefetch", item.id, error.message)
          if (!error.status || error.status >= 500) break
        } finally {
          this.prefetchSignal = null
        }
      }
    } finally {
      this.prefetchRunning = false
    }
  },

  goConnect() {
    wx.switchTab({ url: "/pages/connect/index" })
  },

  goCompose() {
    wx.switchTab({ url: "/pages/compose/index" })
  },

  goWidgets() {
    wx.switchTab({ url: "/pages/widgets/index" })
  },

  onHide() {
    live.detach(this)
    clearTimeout(this.alignTimer)
    clearTimeout(this.refreshTimer)
    if (this.cachedSession) this.cachedSession.focusFrame = ""
    this.pageHidden = true
    this.inShow = false
    this.storageRefreshPending = false
    this.cancelPrefetch()
    this.previewRequest += 1
    this.previewStartAt = 0
    if (this.unsubscribe) {
      this.unsubscribe()
      this.unsubscribe = null
    }
  },

  onUnload() {
    this.onHide()
    this.resetDragState()
    this.thumbPath = ""
  },

  hydrateThumbCache() {
    if (!this.thumbCache) this.thumbCache = loadThumbIndex()
    this.thumbPath = ""
  },

  clearPictureCache(id) {
    if (!this.thumbCache) this.thumbCache = loadThumbIndex()
    const prefix = `${sessionScope(workspace.current())}::${id}::`
    let changed = false
    for (const [key, path] of this.thumbCache.entries()) {
      if (key.startsWith(prefix)) {
        this.thumbCache.delete(key)
        removeFile(path)
        changed = true
      }
    }
    if (changed) saveThumbIndex(this.thumbCache)
    this.thumbPath = ""
  },

  clearThumbCache() {
    if (this.thumbCache) {
      for (const path of this.thumbCache.values()) removeFile(path)
      this.thumbCache.clear()
      saveThumbIndex(this.thumbCache)
    }
    this.thumbPath = ""
  },

  pruneThumbCache(session, pictures) {
    if (!this.thumbCache || !session) return
    const prefix = `${sessionScope(session)}::`
    const valid = new Set(pictures.map((item) => thumbCacheKey(session, item)))
    let changed = false
    for (const [key, path] of this.thumbCache.entries()) {
      if (key.startsWith(prefix) && !valid.has(key)) {
        this.thumbCache.delete(key)
        removeFile(path)
        changed = true
      }
    }
    if (changed) saveThumbIndex(this.thumbCache)
  },

  /** 先等待空间释放再重试写入，保留正在显示的文件。 */
  evictOldThumbs() {
    if (!this.thumbCache) return
    const root = wx.env.USER_DATA_PATH + "/"
    const fs = wx.getFileSystemManager()
    let removed = 0
    for (const [key, path] of this.thumbCache) {
      if (path === this.data.preview || !path.startsWith(root) ||
          !/^frame-thumb-\d+-\d+\.bmp$/.test(path.slice(root.length))) continue
      try {
        fs.unlinkSync(path)
      } catch {
        continue
      }
      this.thumbCache.delete(key)
      if (++removed >= 3) break
    }
    if (removed) saveThumbIndex(this.thumbCache)
  },

  saveThumbCache(key, path) {
    if (!this.thumbCache) this.hydrateThumbCache()
    if (!cacheThumbnail(this.thumbCache, key, path, this.thumbPath)) {
      this.thumbCache.set(key, path)
      this.prefetchFull = true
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
    if (this.data.snapshot || this.data.busy || this.data.orderBusy || this.savingRule || this.data.pictures.length < 2) return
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
    if (this.data.snapshot || this.data.busy || this.data.orderBusy || this.savingRule) {
      if (!this.data.snapshot) wx.showToast({ title: "正在处理，请稍候", icon: "none" })
      return
    }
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
    if (this.dragActive || this.data.snapshot || this.data.busy || this.data.orderBusy ||
        this.savingRule || this.data.pictures.length < 2) return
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
      if (session === workspace.current()) saveGallery(session, this.data)
      wx.showToast({ title: "播放顺序已更新", icon: "none" })
    } catch (error) {
      this.setData({
        pictures: previous,
        error: userMessage(error, "保存播放顺序失败，请检查相框连接后重试。"),
      })
    } finally {
      this.setData({ orderBusy: false })
    }
  },

  async refresh(retrying = false, force = false) {
    const session = workspace.current()
    if (!session || this.data.diskBusy || session.lastStatus?.mounted === false) return
    this.loadingSession = session
    const refreshKey = {}
    this.refreshPending = refreshKey
    this.listFailed = false
    this.setData({ busy: true, error: "" })
    try {
      if (session.link.kind === "bluetooth") {
        const lan = session.lanSession
        if (lan) {
          try {
            await this.refreshWifi(lan, session, force)
            if (this.refreshPending !== refreshKey) return
            session.setWifiWarmState("ready", lan.link.host)
            return
          } catch {
            if (this.refreshPending !== refreshKey) return
            session.lanSession = null
            session.lastLanOkAt = 0
            session.setWifiWarmState("idle")
          }
        }
        await this.refreshBluetooth(session, force)
      } else {
        await this.refreshWifi(session, session, force)
      }
    } catch (error) {
      if (this.loadingSession !== session || this.refreshPending !== refreshKey) return
      this.listFailed = true
      this.setData({ error: userMessage(error, "读取图库失败，请检查相框连接后重试。") })
    } finally {
      const shouldForceRefresh = this.storageRefreshPending &&
        this.loadingSession === session && this.refreshPending === refreshKey
      if (this.loadingSession === session && this.refreshPending === refreshKey) {
        this.loadingSession = null
        this.setData({ busy: false })
        if (!this.listFailed || !retrying) this.prewarm()
      }
      if (this.refreshPending === refreshKey) this.refreshPending = false
      if (shouldForceRefresh && !this.pageHidden && session === workspace.current()) {
        this.storageRefreshPending = false
        this.queueRefresh(session)
      } else if (!this.listFailed && session === workspace.current() && !this.pageHidden && !this.data.diskBusy) {
        this.focusCurrent(session)
      }
    }
  },

  // 文件名相同也可能已换卡或被覆盖，预览必须匹配完整版本。
  selectionFor(session, pictures) {
    const previous = this.data.pictures.find(item => item.id === this.data.selected)
    const current = pictures.find(item => item.id === this.data.selected)
    if (previous && current && thumbCacheKey(session, previous) === thumbCacheKey(session, current)) {
      return { selected: current.id, rule: current.rule }
    }
    this.previewRequest = (this.previewRequest || 0) + 1
    return { selected: "", rule: null, preview: "", previewLoading: false, previewError: "" }
  },

  async refreshWifi(session, owner = session, force = false) {
    const key = this.refreshPending
    const [storage, page] = await Promise.all([
      force ? session.refreshStorage() : session.storage(),
      force ? session.refreshPictures(this.data.source) : session.pictures(this.data.source),
    ])
    if (owner !== workspace.current() || key !== this.refreshPending || this.data.diskBusy || this.unmounted) return
    const pictures = page.pictures.map((picture) => present(picture, this.data.source))
    if (!page.next) this.pruneThumbCache(owner, pictures)
    this.setData({
      snapshot: false, sd: storage.sd, sdMounted: storage.sdMounted,
      pictures,
      next: page.next,
      ...this.selectionFor(owner, pictures),
    })
    saveGallery(owner, this.data)
    this.focusCurrent(owner)
  },

  /**
   * 蓝牙同一时刻只跑一个 HTTP 请求，并发发出会让整页一起失败。
   * 先拿到列表，再补容量；失败只提示，不清掉已经显示的列表。
   */
  async refreshBluetooth(session, force = false) {
    const key = this.refreshPending
    const active = () => session === workspace.current() && key === this.refreshPending && !this.data.diskBusy && !this.unmounted
    const page = force
      ? await session.refreshPictures(this.data.source)
      : await session.pictures(this.data.source)
    if (!active()) return
    const pictures = page.pictures.map((picture) => present(picture, this.data.source))
    if (!page.next) this.pruneThumbCache(session, pictures)
    this.setData({
      snapshot: false, pictures,
      next: page.next,
      ...this.selectionFor(session, pictures),
    })
    saveGallery(session, this.data)
    this.focusCurrent(session)
    try {
      const storage = force ? await session.refreshStorage() : await session.storage()
      if (active()) this.setData({ sd: storage.sd, sdMounted: storage.sdMounted })
    } catch (error) {
      if (active()) this.setData({ error: userMessage(error, "读取相框容量失败，请检查连接后重试。") })
    }
  },

  async more() {
    const session = workspace.current()
    if (!session || this.data.diskBusy || this.unmounted || !this.data.next || this.data.busy || this.data.orderBusy) return
    const { source, next } = this.data
    const original = this.data.pictures
    const active = () => session === workspace.current() && this.data.source === source && this.data.pictures === original
    this.setData({ busy: true })
    try {
      const page = await session.pictures(source, next)
      if (!active() || this.data.diskBusy || this.unmounted || this.data.next !== next) return
      this.setData({ pictures: this.data.pictures.concat(page.pictures.map((picture) => present(picture, source))), next: page.next })
      saveGallery(session, this.data)
      if (page.next === next) session.focusFrame = ""
    } catch (error) {
      if (active()) this.setData({ error: userMessage(error, "加载更多图片失败，请检查相框连接后重试。") })
    } finally {
      if (session === workspace.current() && !this.refreshPending) {
        this.setData({ busy: false })
        if (!this.data.error && !this.data.diskBusy && !this.unmounted) this.focusCurrent(session)
        if (!session.focusFrame) this.prefetchThumbs()
      }
    }
  },

  async openPicture(event) {
    const session = workspace.current()
    if ((!session && !this.cacheOwner) || this.savingRule || this.dragActive || this.data.orderBusy) return
    const id = event.currentTarget.dataset.id
    const picture = this.data.pictures.find((item) => item.id === id)
    if (!picture) return
    const request = ++this.previewRequest
    if (this.data.selected === id) {
      this.setData({ selected: "", preview: "", previewLoading: false, previewError: "", rule: null, error: "" })
      this.prefetchThumbs()
      return
    }
    const key = thumbCacheKey(session || this.cacheOwner, picture)
    const current = () => this.previewRequest === request && !this.pageHidden && session === workspace.current()
    const cached = () => this.thumbCache && this.thumbCache.get(key)
    const hitPath = cached()
    this.previewStartAt = Date.now()
    this.previewRetried = false
    this.setData({ selected: id, rule: picture.rule, preview: hitPath || "", previewLoading: !hitPath, previewError: "", error: "" })
    if (hitPath) {
      this.thumbCache.delete(key)
      this.thumbCache.set(key, hitPath)
      this.thumbPath = hitPath
      console.log("[thumb] cache-hit", id)
      this.prefetchThumbs()
      return
    }
    if (!session || this.data.snapshot || this.data.diskBusy) {
      this.setData({ previewLoading: false, previewError: "这张照片尚未缓存，连接并同步后可查看。" })
      return
    }
    try {
      this.cancelPrefetch(id)
      // 连续切图时取消上一张，只让最后选中的照片占用缩略图通道。
      if (!cached() && this.thumbInFlight) {
        if (this.thumbInFlightId !== id) this.cancelThumb(id)
        await this.thumbInFlight.catch(() => {})
      }
      if (!current()) return
      const signal = { id, aborted: false }
      const path = cached() || await this.fetchThumb(session, picture, signal)
      if (!current() || !path) return
      this.thumbPath = path
      this.setData({ preview: path, previewLoading: false })
    } catch (error) {
      if (current()) {
        this.setData({
          preview: "",
          previewLoading: false,
          previewError: userMessage(error, "预览加载失败，请检查相框连接后重试。"),
        })
      }
    } finally {
      if (current()) this.prefetchThumbs()
    }
  },

  onPreviewLoad(event) {
    if (this.pageHidden || event.currentTarget.dataset.path !== this.data.preview) return
    if (this.data.selected && this.previewStartAt) {
      console.log("[thumb] image-load", this.data.selected, `${Date.now() - this.previewStartAt}ms`)
      this.previewStartAt = 0
    }
  },

  async onPreviewError(event) {
    if (this.pageHidden || event.currentTarget.dataset.path !== this.data.preview) return
    const session = workspace.current()
    const id = this.data.selected
    const picture = this.data.pictures.find((item) => item.id === id)
    if (!session || !picture) return
    const key = thumbCacheKey(session, picture)
    if (this.thumbCache && this.thumbCache.has(key)) {
      const broken = this.thumbCache.get(key)
      this.thumbCache.delete(key)
      removeFile(broken)
      saveThumbIndex(this.thumbCache)
      if (this.previewRetried) {
        this.setData({ preview: "", previewLoading: false, previewError: "预览图片渲染失败" })
        return
      }
      this.previewRetried = true
      const request = ++this.previewRequest
      this.setData({ preview: "", previewLoading: true, previewError: "" })
      try {
        this.cancelPrefetch(id)
        if (this.thumbInFlight) {
          if (this.thumbInFlightId !== id) this.cancelThumb(id)
          await this.thumbInFlight.catch(() => {})
        }
        if (this.previewRequest !== request || this.pageHidden || session !== workspace.current()) return
        const signal = { id, aborted: false }
        const path = this.thumbCache.get(key) || await this.fetchThumb(session, picture, signal)
        if (this.previewRequest === request && !this.pageHidden && session === workspace.current() && path) {
          this.thumbPath = path
          this.setData({ preview: path, previewLoading: false })
        }
      } catch (error) {
        if (this.previewRequest === request) {
          this.setData({
            preview: "",
            previewLoading: false,
            previewError: userMessage(error, "预览加载失败，请检查相框连接后重试。"),
          })
        }
      } finally {
        if (this.previewRequest === request) this.prefetchThumbs()
      }
      return
    }
    this.setData({ preview: "", previewLoading: false, previewError: "预览图片渲染失败" })
  },

  togglePhoto(event) {
    this.savePhotoRule({ ...this.data.rule, enabled: event.detail.value })
  },

  choosePhotoDuration() {
    const rule = this.data.rule
    if (this.data.diskBusy) {
      wx.showToast({ title: "请先在电脑上安全弹出相框磁盘", icon: "none" })
      return
    }
    if (this.data.liveBusy) {
      wx.showToast({ title: "相框正在刷新画面或更新天气", icon: "none" })
      return
    }
    if (this.data.busy) {
      wx.showToast({ title: "正在处理，请稍候", icon: "none" })
      return
    }
    chooseDuration(true, (minutes) => this.savePhotoRule({ ...rule, minutes }))
  },

  editRename(event) {
    const renameValue = event.detail.value
    const error = frameNameError(renameValue)
    this.setData({ renameValue, canRename: !error && !!normalizeFrameName(renameValue), error })
  },

  openRename() {
    const picture = this.data.pictures.find((item) => item.id === this.data.selected)
    if (!picture || picture.isWidget) return
    if (this.data.busy || this.data.orderBusy || this.data.renameBusy) {
      wx.showToast({ title: "正在处理，请稍候", icon: "none" })
      return
    }
    this.renameTarget = picture
    this.setData({ renameOpen: true, renameValue: picture.name, canRename: !!normalizeFrameName(picture.name), error: "" })
  },

  closeRename() {
    if (this.data.busy || this.data.orderBusy || this.data.renameBusy) return
    this.setData({ renameOpen: false, renameValue: "", error: "" })
  },

  cancelRename() {
    if (this.data.busy || this.data.orderBusy || this.data.renameBusy) return
    this.setData({ renameOpen: false, renameValue: "", error: "" })
  },

  confirmRename() {
    const picture = this.data.pictures.find((item) => item.id === this.data.selected)
    const name = normalizeFrameName(this.data.renameValue.trim())
    if (!picture || picture.isWidget || picture !== this.renameTarget || this.cachedSession !== workspace.current()) {
      this.cancelRename()
      return
    }
    if (!name || isProtectedFrameName(name)) {
      this.setData({ error: frameNameError(this.data.renameValue) || "请输入有效名称，不能包含路径或非法字符" })
      return
    }
    if (name.toLowerCase() === picture.id.toLowerCase()) {
      this.setData({ renameOpen: false, renameValue: "", error: "" })
      return
    }
    this.saveRename(name)
  },

  async saveRename(name) {
    const session = workspace.current()
    const picture = this.data.pictures.find((item) => item.id === this.data.selected)
    if (!session || !picture || picture.isWidget || this.data.busy || this.data.orderBusy || this.data.renameBusy) return
    const request = ++this.previewRequest
    this.setData({ busy: true, orderBusy: true, error: "", renameBusy: true })
    try {
      const result = await session.renameFrame(this.data.source, picture.id, name)
      if (this.previewRequest !== request || session !== workspace.current()) return
      this.clearPictureCache(picture.id)
      this.hydrateThumbCache()
      this.cancelPrefetch(result.id)
      const pictures = this.data.pictures.map((item) => {
        if (item.id !== picture.id) return item
        return present({
          ...item,
          id: result.id,
          name: result.name,
          enabled: item.enabled,
          minutes: item.minutes,
        }, this.data.source)
      })
      const stillSelected = this.data.selected === picture.id
      this.setData({
        pictures,
        selected: stillSelected ? result.id : this.data.selected,
        rule: stillSelected ? pictures.find((item) => item.id === result.id).rule : this.data.rule,
        preview: stillSelected ? "" : this.data.preview,
        previewLoading: false,
        previewError: "",
        renameOpen: false,
        renameValue: "",
        renameBusy: false,
      })
      wx.showToast({ title: "已重命名", icon: "none" })
      this.prefetchThumbs()
    } catch (error) {
      if (this.previewRequest === request) {
        this.setData({ error: userMessage(error, "重命名失败，请检查名称和相框连接后重试。") })
      }
    } finally {
      if (this.previewRequest === request) this.setData({ busy: false, orderBusy: false, renameBusy: false })
    }
  },

  async savePhotoRule(rule) {
    const session = workspace.current()
    if (!session || this.data.busy || this.data.diskBusy || this.data.liveBusy ||
        this.data.selected !== rule.id) return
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
      this.setData({
        error: userMessage(error, "保存轮播规则失败，请检查相框连接后重试。"),
        rule: this.data.rule,
      })
    } finally {
      this.savingRule = false
      this.setData({ busy: false })
    }
  },

  async display() {
    const session = workspace.current()
    if (!session || this.data.snapshot || this.data.diskBusy || this.data.liveBusy ||
        !this.data.selected) return
    this.setData({ busy: true, error: "" })
    try {
      await session.display(this.data.source, this.data.selected)
      wx.showToast({ title: "已安排刷新", icon: "none" })
    } catch (error) {
      this.setData({ error: userMessage(error, "安排显示失败，请检查相框连接后重试。") })
    } finally {
      this.setData({ busy: false })
      this.prefetchThumbs()
    }
  },

  remove() {
    const session = workspace.current()
    const picture = this.data.pictures.find((item) => item.id === this.data.selected)
    if (!picture || !picture.removable || this.data.busy || this.data.diskBusy) return
    wx.showModal({
      title: "删除图片",
      content: `删除 SD 卡中的「${picture.name}」？`,
      confirmText: "确认删除",
      success: (result) => { if (result.confirm && session && session === workspace.current() &&
          this.data.selected === picture.id && this.data.pictures.includes(picture)) this.confirmRemove() },
    })
  },

  async confirmRemove() {
    const session = workspace.current()
    this.previewRequest = (this.previewRequest || 0) + 1
    this.setData({ busy: true, error: "" })
    try {
      const removedId = this.data.selected
      await session.remove(this.data.source, removedId)
      if (session !== workspace.current()) return
      if (this.thumbCache && session) {
        const prefix = `${sessionScope(session)}::${removedId}::`
        let changed = false
        for (const [key, path] of this.thumbCache.entries()) {
          if (key.startsWith(prefix)) {
            this.thumbCache.delete(key)
            removeFile(path)
            changed = true
          }
        }
        if (changed) saveThumbIndex(this.thumbCache)
      }
      this.thumbPath = ""
      this.setData({ selected: "", preview: "", previewLoading: false })
      await this.refresh()
    } catch (error) {
      this.setData({ error: userMessage(error, "删除图片失败，请检查相框连接后重试。"), busy: false })
    }
  },
})

function present(picture, source) {
  const isWeather = Boolean(picture.id) && picture.id.toLowerCase() === "weather.bin"
  const component = /^LF-(calendar|memo|countdown)(?:-\d{13})?\.bin$/.exec(picture.id)
  const label = component && { calendar: "日历", memo: "备忘录", countdown: "纪念日" }[component[1]]
  const isWidget = Boolean(isWeather || label)
  const displayName = isWidget ? (isWeather ? "天气画报" : label) : String(picture.name || picture.id || "").replace(/\.bin$/i, "")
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
