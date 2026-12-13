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
    error: "",
  },

  onShow() {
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
    removeFile(this.thumbPath)
    this.thumbPath = ""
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
    this.setData({
      sd: storage.sd,
      pictures: page.pictures.map((picture) => present(picture, this.data.source)),
      next: page.next,
    })
  },

  /**
   * 蓝牙同一时刻只跑一个 HTTP 请求，并发发出会让整页一起失败。
   * 先拿到列表，再补容量；失败只提示，不清掉已经显示的列表。
   */
  async refreshBluetooth(session) {
    const page = await session.pictures(this.data.source)
    this.setData({
      pictures: page.pictures.map((picture) => present(picture, this.data.source)),
      next: page.next,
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
    if (!session || !this.data.next || this.data.busy) return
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
    if (this.savingRule) return
    const id = event.currentTarget.dataset.id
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
  return {
    ...picture,
    rule: typeof picture.enabled === "boolean" ? {
      id: picture.id, enabled: picture.enabled, minutes: picture.minutes, label: durationLabel(picture.minutes),
    } : null,
    removable: source === "sd" && Boolean(picture.id),
  }
}
