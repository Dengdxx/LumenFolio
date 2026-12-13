const { durationLabel, chooseDuration } = require("../../frame/duration")
const workspace = require("../../frame/workspace")

Page({
  data: {
    connected: false,
    source: "sd",
    pictures: [],
    next: "",
    sd: "",
    rule: null,
    selected: "",
    preview: "",
    previewLoading: false,
    canPreview: false,
    busy: false,
    orderBusy: false,
    draggingIndex: -1,
    error: "",
  },

  onShow() {
    this.resetDragState()
    const session = workspace.current()
    if (!session) {
      this.setData({
        connected: false,
        pictures: [],
        next: "",
        selected: "",
        preview: "",
        previewLoading: false,
        canPreview: false,
        orderBusy: false,
        draggingIndex: -1,
        error: "",
      })
      return
    }
    const canPreview = session.link.kind !== "bluetooth"
    if (!canPreview) {
      removeFile(this.thumbPath)
      this.thumbPath = ""
      this.setData({ preview: "", previewLoading: false, selected: "" })
    }
    this.setData({ connected: true, canPreview })
    this.refresh()
  },

  goConnect() {
    wx.switchTab({ url: "/pages/connect/index" })
  },

  onUnload() {
    this.resetDragState()
    removeFile(this.thumbPath)
    this.thumbPath = ""
  },

  noop() {},

  resetDragState() {
    this.dragActive = false
    this.dragFrom = -1
    this.dragTo = -1
    this.dragStartY = 0
    this.dragLastY = 0
    this.dragStepPx = 0
  },

  onDragTouchStart(event) {
    const touch = event.touches && event.touches[0]
    if (!touch) return
    this.dragStartY = touch.clientY
    this.dragLastY = touch.clientY
  },

  startDrag(event) {
    if (this.data.busy || this.data.orderBusy || this.savingRule || this.data.pictures.length < 2) return
    const index = Number(event.currentTarget.dataset.index)
    if (!Number.isInteger(index) || index < 0 || index >= this.data.pictures.length) return
    const touch = (event.touches && event.touches[0]) || (event.changedTouches && event.changedTouches[0])
    if (touch) {
      this.dragStartY = touch.clientY
      this.dragLastY = touch.clientY
    }
    this.dragActive = true
    this.dragFrom = index
    this.dragTo = index
    this.dragStepPx = 0
    if (wx.vibrateShort) wx.vibrateShort({ type: "light" })

    const collapse = this.data.selected ? { selected: "", preview: "", previewLoading: false, rule: null } : {}
    this.setData({ ...collapse, draggingIndex: index, error: "" }, () => this.measureDragStep())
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
    if (!this.dragActive) return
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
    if (!this.dragActive) return
    const from = this.dragFrom
    const to = this.dragTo
    this.resetDragState()

    const previous = this.data.pictures.map((item) => ({ ...item, dragStyle: "" }))
    if (from < 0 || to < 0 || from === to || from >= previous.length || to >= previous.length) {
      this.setData({ draggingIndex: -1, pictures: previous })
      return
    }
    const next = previous.slice()
    const [moved] = next.splice(from, 1)
    next.splice(to, 0, moved)
    this.setData({ draggingIndex: -1, pictures: next, orderBusy: true, error: "" })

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

  async refresh() {
    const session = workspace.current()
    this.setData({ busy: true, error: "" })
    try {
      if (session.link.kind === "bluetooth") await this.refreshBluetooth(session)
      else await this.refreshWifi(session)
    } catch (error) {
      this.setData({ error: error.message })
    } finally {
      this.setData({ busy: false })
    }
  },

  async refreshWifi(session) {
    const [storage, page] = await Promise.all([
      session.storage(),
      session.pictures(this.data.source),
    ])
    const pictures = page.pictures.map((picture) => present(picture, this.data.source))
    const current = pictures.find((item) => item.id === this.data.selected)
    this.setData({
      sd: storage.sd,
      pictures,
      next: page.next,
      selected: current ? current.id : "",
      rule: current ? current.rule : null,
      ...(current ? {} : { preview: "", previewLoading: false }),
    })
  },

  /**
   * 蓝牙同一时刻只跑一个 HTTP 请求，并发发出会让整页一起失败。
   * 先拿到列表，再补容量；失败只提示，不清掉已经显示的列表。
   */
  async refreshBluetooth(session) {
    const page = await session.pictures(this.data.source)
    const pictures = page.pictures.map((picture) => present(picture, this.data.source))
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
    }
  },

  async openPicture(event) {
    const session = workspace.current()
    if (this.savingRule || this.dragActive || this.data.orderBusy) return
    const id = event.currentTarget.dataset.id
    if (this.data.selected === id) {
      this.previewRequest = (this.previewRequest || 0) + 1
      this.setData({ selected: "", preview: "", previewLoading: false, rule: null, busy: false, error: "" })
      return
    }
    const picture = this.data.pictures.find((item) => item.id === id)
    this.setData({ rule: picture && picture.rule })
    const request = (this.previewRequest || 0) + 1
    this.previewRequest = request
    if (!this.data.canPreview) {
      this.setData({ selected: id, preview: "", previewLoading: false, busy: false, error: "" })
      return
    }
    this.setData({ selected: id, preview: "", previewLoading: true, busy: true, error: "" })
    try {
      const scale = 2
      const thumb = await session.thumbnail(this.data.source, id, scale)
      const path = await writeThumbnail(bmp(thumb.data, thumb.width, thumb.height))
      if (this.previewRequest !== request) {
        removeFile(path)
        return
      }
      const previous = this.thumbPath
      this.thumbPath = path
      this.setData({ preview: path, previewLoading: false })
      if (previous && previous !== path) removeFile(previous)
    } catch (error) {
      if (this.previewRequest === request) {
        this.setData({ preview: "", previewLoading: false, error: error.message })
      }
    } finally {
      if (this.previewRequest === request) this.setData({ busy: false })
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
      await session.remove(this.data.source, this.data.selected)
      this.setData({ selected: "", preview: "", previewLoading: false })
      await this.refresh()
    } catch (error) {
      this.setData({ error: error.message, busy: false })
    }
  },
})

/** 相框缩略图是 RGB565，图片组件需要 24 位 BMP。 */
function bmp(data, width, height) {
  const pixels = new Uint8Array(data)
  const row = width * 3
  const stride = Math.ceil(row / 4) * 4
  const image = new Uint8Array(54 + stride * height)
  const view = new DataView(image.buffer)
  image.set([0x42, 0x4d])
  view.setUint32(2, image.length, true)
  view.setUint32(10, 54, true)
  view.setUint32(14, 40, true)
  view.setInt32(18, width, true)
  view.setInt32(22, height, true)
  view.setUint16(26, 1, true)
  view.setUint16(28, 24, true)
  let source = 0
  for (let y = 0; y < height; y += 1) {
    let offset = 54 + (height - 1 - y) * stride
    for (let x = 0; x < width; x += 1) {
      const pixel = pixels[source] | (pixels[source + 1] << 8)
      image[offset] = BLUE5[pixel & 31]
      image[offset + 1] = GREEN6[(pixel >> 5) & 63]
      image[offset + 2] = RED5[(pixel >> 11) & 31]
      source += 2
      offset += 3
    }
  }
  return image.buffer
}

const RED5 = Uint8Array.from({ length: 32 }, (_, value) => Math.round(value * 255 / 31))
const GREEN6 = Uint8Array.from({ length: 64 }, (_, value) => Math.round(value * 255 / 63))
const BLUE5 = RED5

/** data URI 在真机上可能被图片组件拒绝，改写到本地临时文件再用路径显示。 */
function writeThumbnail(data) {
  const path = `${wx.env.USER_DATA_PATH}/frame-thumb-${Date.now()}-${Math.floor(Math.random() * 100000)}.bmp`
  return new Promise((resolve, reject) => {
    wx.getFileSystemManager().writeFile({
      filePath: path,
      data,
      success: () => resolve(path),
      fail: (error) => reject(new Error(error.errMsg || "缩略图暂时无法保存")),
    })
  })
}

function removeFile(path) {
  if (!path) return
  wx.getFileSystemManager().unlink({ filePath: path, fail: () => {} })
}

function present(picture, source) {
  const isWeather = Boolean(picture.id) && picture.id.toLowerCase() === "weather.bin"
  return {
    ...picture,
    isWeather,
    dragStyle: "",
    rule: typeof picture.enabled === "boolean" ? {
      id: picture.id, enabled: picture.enabled, minutes: picture.minutes, label: durationLabel(picture.minutes),
    } : null,
    removable: source === "sd" && Boolean(picture.id) && !isWeather,
  }
}
