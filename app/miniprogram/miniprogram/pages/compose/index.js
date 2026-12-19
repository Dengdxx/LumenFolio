const live = require("../../frame/live")
const workspace = require("../../frame/workspace")
const dither = require("../../frame/dither")
const gesture = require("../../frame/gesture")
const { userMessage } = require("../../frame/errors")
const { normalizeFrameName, frameNameError } = require("../../frame/protocol")

const PANEL_WIDTH = dither.PANEL_WIDTH
const PANEL_HEIGHT = dither.PANEL_HEIGHT
/**
 * 预览只按面板像素的一半抖动。画布在屏幕上约 343 CSS px 宽，600×800 已经比屏幕密度高，
 * 抖动点每个仍小于一个 CSS 像素；再翻倍到 1200×1600 只多花四倍算力，看不出差别。
 * 上传帧依旧按 PANEL_WIDTH×PANEL_HEIGHT 生成，不受这里影响。
 */
const PREVIEW_DIVISOR = 2
const PREVIEW_WIDTH = PANEL_WIDTH / PREVIEW_DIVISOR
const PREVIEW_HEIGHT = PANEL_HEIGHT / PREVIEW_DIVISOR
const ALGORITHMS = [
  "最近色",
  "Floyd-Steinberg",
  "Bayer 4×4",
  "Bayer 8×8",
  "随机噪声",
  "Floyd-Steinberg（蛇形）",
  "Atkinson",
  "Sierra Lite",
  "Burkes",
  "Sierra Two-Row",
  "Sierra",
  "Stucki",
  "Jarvis–Judice–Ninke",
  "蓝噪声 64×64",
]
const INKS = [
  { name: "黑", color: "#171a39" },
  { name: "白", color: "#c8d0ce" },
  { name: "黄", color: "#c1a236" },
  { name: "红", color: "#8f432b" },
  { name: "蓝", color: "#415f9a" },
  { name: "绿", color: "#647242" },
]

/** 与 frame/dither.js 的 INKS 同序同值，打包成小端 ABGR 供 Uint32 直接写 ImageData。 */
const INK_PACKED = INKS.map((ink) => {
  const value = parseInt(ink.color.slice(1), 16)
  const red = (value >> 16) & 0xff
  const green = (value >> 8) & 0xff
  const blue = value & 0xff
  return ((0xff << 24) | (blue << 16) | (green << 8) | red) >>> 0
})
const LITTLE_ENDIAN = new Uint8Array(new Uint32Array([1]).buffer)[0] === 1

Page({
  data: {
    connected: false,
    label: "离线",
    picture: "",
    previewMode: false,
    previewing: false,
    algorithm: 1,
    algorithms: ALGORITHMS,
    inks: INKS,
    sdMounted: false,
    progress: "",
    percent: -1,
    error: "",
    busy: false,
    canCancel: false,
    checkGallery: false,
    photoName: "",
    photoNameError: "",
  },

  onLoad() {
    this.crop = { scale: 1, ox: 0, oy: 0, angle: 0, width: 0, height: 0 }
    this.token = 0
    this.samples = {}
    this.previewCache = null
    this.previewImage = null
    this.sampleCanvas = wx.createOffscreenCanvas({ type: "2d", width: PREVIEW_WIDTH, height: PREVIEW_HEIGHT })
  },

  onShow() {
    live.observe(this, workspace)
  },

  onFrameStatus(session, status, wasLocked) {
    const label = session ? session.label() : "离线"
    if (this.data.connected !== Boolean(session) || this.data.label !== label) {
      this.setData({ connected: Boolean(session), label })
    }
    if (!session) {
      this.storageSession = null
      if (this.data.sdMounted) this.setData({ sdMounted: false })
      return
    }
    if (session !== this.storageSession) {
      this.storageSession = session
      this.setData({ sdMounted: false })
      if (!this.data.diskBusy) this.detectStorage()
    }
    if (this.data.diskBusy) this.setData({ sdMounted: false })
    else if (session && wasLocked) this.detectStorage()
    if (this.waitingDisplay && status?.display_state === "busy") this.seenBusy = true
    if (this.waitingDisplay && this.seenBusy && status?.display_state === "idle") {
      this.waitingDisplay = false
      this.setData({ progress: status.display_result === "ok" ? "画面已更新" : "照片已保存，请检查相框显示状态。" })
    }
  },

  onHide() {
    live.detach(this)
    this.storageSession = null
  },
  onUnload() { live.detach(this) },

  async detectStorage() {
    try {
      const session = workspace.current()
      const storage = await session.storage()
      if (session !== workspace.current()) return
      this.setData({ sdMounted: storage.sdMounted })
    } catch (error) {
      this.setData({ error: userMessage(error, "读取相框存储信息失败，请检查连接后重试。") })
    }
  },

  clearResult() {
    this.retryFrame = null
    this.waitingDisplay = false
    if (this.data.progress || this.data.error || this.data.checkGallery) {
      this.setData({ progress: "", percent: -1, error: "", checkGallery: false })
    }
  },

  editPhotoName(event) {
    const photoName = event.detail.value
    this.setData({ photoName, photoNameError: frameNameError(photoName) })
  },

  choosePicture() {
    if (this.data.busy) return
    wx.chooseMedia({
      count: 1,
      mediaType: ["image"],
      sizeType: ["original"],
      success: (result) => {
        const file = result.tempFiles && result.tempFiles[0]
        if (!file) return
        wx.getImageInfo({
          src: file.tempFilePath,
          success: (info) => {
            if (this.data.busy) return
            this.clearResult()
            this.token += 1
            this.crop = {
              width: info.width,
              height: info.height,
              scale: Math.min(PANEL_WIDTH / info.width, PANEL_HEIGHT / info.height),
              ox: 0,
              oy: 0,
              angle: 0,
            }
            this.image = null
            this.samples = {}
            this.previewCache = null
            this.preview = null
            this.setData(
              { picture: file.tempFilePath, previewMode: false, previewing: false, error: "", progress: "", percent: -1 },
              () => this.paint()
            )
          },
          fail: () => this.setData({ error: "这张图片无法读取" }),
        })
      },
    })
  },

  setMode(event) {
    if (this.data.busy) return
    const previewMode = event.currentTarget.dataset.mode === "preview"
    this.setData({ previewMode, error: "" })
    if (previewMode) this.makePreview()
    else this.paint()
  },

  toggleMode() {
    if (this.data.busy) return
    if (!this.data.picture) {
      this.choosePicture()
      return
    }
    const previewMode = !this.data.previewMode
    this.setData({ previewMode, error: "" })
    if (previewMode) this.makePreview()
    else this.paint()
  },

  selectAlgorithm(event) {
    if (this.data.busy) return
    this.clearResult()
    this.setData({ algorithm: Number(event.detail.value) })
    if (this.data.previewMode) this.makePreview()
  },

  rotate(event) {
    this.rotateBy(Number(event.currentTarget.dataset.turn) * Math.PI / 180)
    this.afterCropChange()
  },

  reset() {
    const { width, height } = this.crop
    this.crop.scale = Math.min(PANEL_WIDTH / width, PANEL_HEIGHT / height)
    this.crop.ox = 0
    this.crop.oy = 0
    this.crop.angle = 0
    this.afterCropChange()
  },

  fillToFrame() {
    const crop = this.crop
    if (!crop || !(crop.width > 0) || !(crop.height > 0) || this.data.busy) return
    const cos = Math.abs(Math.cos(crop.angle))
    const sin = Math.abs(Math.sin(crop.angle))
    // 保持当前方向：把屏幕四角逆旋转回图片坐标后，全部落在图片范围内。
    crop.scale = Math.max(
      (PANEL_WIDTH * cos + PANEL_HEIGHT * sin) / crop.width,
      (PANEL_WIDTH * sin + PANEL_HEIGHT * cos) / crop.height,
    )
    crop.ox = 0
    crop.oy = 0
    this.afterCropChange()
  },

  touchStart(event) {
    if (this.data.busy) return
    this.measureViewport()
    this.gesture = this.touchPoints(event.touches)
  },

  touchMove(event) {
    if (this.data.busy || this.data.previewMode || !this.gesture) return
    this.clearResult()
    const next = this.touchPoints(event.touches)
    if (!next) {
      this.pendingGesture = (event.touches || []).map((touch) => ({ clientX: touch.clientX, clientY: touch.clientY }))
      return
    }
    this.pendingGesture = null
    if (next.length === 1 && this.gesture.length === 1) {
      this.crop = gesture.translate(this.crop, this.gesture[0], next[0], this.viewWidth, this.viewHeight)
    } else if (next.length >= 2 && this.gesture.length >= 2 && this.viewWidth > 0 && this.viewHeight > 0) {
      const before = pair(this.gesture)
      const after = pair(next)
      if (before.distance > 0) {
        const anchor = this.panelPoint(after.x, after.y)
        this.zoom(after.distance / before.distance, anchor.x, anchor.y)
      }
      const raw = after.angle - before.angle
      this.rotateBy(Math.atan2(Math.sin(raw), Math.cos(raw)))
    }
    this.gesture = next
    this.paint()
  },

  touchEnd(event) {
    this.gesture = event.touches && event.touches.length ? this.touchPoints(event.touches) : null
  },

  afterCropChange() {
    this.clearResult()
    if (this.data.previewMode) this.makePreview()
    else this.paint()
  },

  openGallery() {
    wx.switchTab({ url: "/pages/gallery/index" })
  },

  changeConnection() {
    workspace.close()
    wx.switchTab({ url: "/pages/connect/index" })
  },

  previewKey() {
    const crop = this.crop
    return [this.data.picture, crop.width, crop.height, crop.scale, crop.ox, crop.oy, crop.angle].join("|")
  },

  async makePreview() {
    const token = this.token + 1
    this.token = token
    this.setData({ previewing: true, error: "" })
    try {
      await yieldToPage()
      if (token !== this.token) return
      const key = this.previewKey()
      const algorithm = this.data.algorithm
      const cached = this.previewCache
      if (cached && cached.key === key && cached.algorithm === algorithm) {
        this.preview = cached
        this.setData({ previewing: false })
        await this.paintPreview()
        return
      }
      const pixels = await this.sampleFor(PREVIEW_WIDTH, PREVIEW_HEIGHT)
      if (token !== this.token) return
      await yieldToPage()
      if (token !== this.token) return
      const indices = dither.renderSync(pixels, PREVIEW_WIDTH, PREVIEW_HEIGHT, algorithm)
      if (token !== this.token) return
      this.previewCache = { key, algorithm, indices }
      this.preview = this.previewCache
      this.setData({ previewing: false })
      await this.paintPreview()
    } catch (error) {
      if (token !== this.token) return
      this.setData({
        previewing: false,
        previewMode: false,
        error: userMessage(error, "六色预览生成失败，请重试。"),
      })
      this.paint()
    }
  },

  cancelUpload() {
    if (!this.data.canCancel || !this.uploadSignal) return
    this.uploadSignal.aborted = true
    if (this.uploadSignal.cancel) this.uploadSignal.cancel()
    this.setData({ canCancel: false, progress: "正在取消上传…" })
  },

  async upload() {
    const session = workspace.current()
    if (!session || this.data.diskBusy || this.data.liveBusy || !this.data.sdMounted ||
        !this.data.picture || this.data.busy) return
    const customName = this.data.photoName.trim()
    const exactName = customName ? normalizeFrameName(customName) : ""
    const nameError = frameNameError(customName)
    if (customName && (!exactName || nameError)) {
      this.setData({ photoNameError: nameError || "请输入有效名称，不能包含路径或非法字符", error: "照片名称无效，请修改后重试。" })
      return
    }
    const token = this.token
    const signal = {
      aborted: false, cancel: null, sent: false,
      accepted: () => this.setData({ canCancel: false, progress: "相框已接收，正在准备刷新…" }),
    }
    this.uploadSignal = signal
    this.setData({ busy: true, error: "", canCancel: true, checkGallery: false, progress: "正在采样 1200×1600…", percent: 0 })
    try {
      const key = [session.identity, session.link.kind, this.previewKey(), this.data.algorithm].join("|")
      let frame = this.retryFrame?.key === key ? this.retryFrame.frame : null
      if (!frame) {
        const pixels = await this.sampleFor(PANEL_WIDTH, PANEL_HEIGHT)
        if (signal.aborted || token !== this.token) {
          this.setData({ error: "", progress: "已取消上传", percent: -1 })
          return
        }
        this.setData({ percent: 5, progress: "正在生成六色帧…" })
        await yieldToPage()
        const indices = dither.renderSync(pixels, PANEL_WIDTH, PANEL_HEIGHT, this.data.algorithm)
        if (signal.aborted || token !== this.token) {
          this.setData({ error: "", progress: "已取消上传", percent: -1 })
          return
        }
        // 局域网足以秒传完整帧，不再为省几百 KiB 在手机上做高开销的 EPD2 压缩。
        // 蓝牙仍保留压缩，避免慢速链路发送 960 KiB 原始点阵。
        frame = dither.encode(indices, {
          compress: session.link.kind !== "wifi",
          thumb: true,
        })
        this.retryFrame = { key, frame }
      }
      const started = Date.now()
      this.setData({ percent: 70, progress: "正在上传 0% · 正在估算剩余时间" })
      await yieldToPage()
      const uploadName = exactName || "Film 1.bin"
      const uploadOptions = exactName
        ? { signal, exactName: true }
        : { signal, film: true, exactName: true }
      const message = await session.uploadFrame(frame, "sd", uploadName, (sent, total) => {
        if (signal.aborted) return
        const fraction = Math.max(0, Math.min(1, total > 0 ? sent / total : 0))
        const uploaded = Math.min(99, Math.floor(fraction * 100))
        const seconds = (Date.now() - started) / 1000
        const rate = sent > 0 && seconds > 0 ? sent / seconds : 0
        let remaining = ""
        if (fraction >= 0.999) remaining = " · 等待相框确认"
        else if (rate > 0) remaining = ` · 预计剩余 ${formatDuration((total - sent) / rate)}`
        else remaining = " · 正在估算剩余时间"
        this.setData({
          percent: 70 + Math.floor(fraction * 29),
          progress: `正在上传 ${uploaded}%${remaining}`,
        })
      }, uploadOptions)
      const progress = !message || message === "画面已送达面板"
        ? "照片已保存，屏幕刷新约需 35 秒。期间闪烁属于正常现象。"
        : message
      this.retryFrame = null
      this.waitingDisplay = true
      this.seenBusy = this.data.liveBusy
      if (session.onStatusHint) session.onStatusHint()
      this.setData({ percent: 100, progress, checkGallery: true, photoName: "", photoNameError: "" })
    } catch (error) {
      if ((error && error.cancelled) || signal.aborted) {
        this.setData({
          error: "", percent: -1, checkGallery: signal.sent,
          progress: signal.sent ? "已停止等待，照片可能已保存。请先查看图库再决定是否重传。" : "已取消上传",
        })
      } else {
        this.setData({
          checkGallery: signal.sent,
          error: userMessage(error, "上传结果暂时无法确认，请检查相框图库。"),
          progress: "",
          percent: -1,
        })
      }
    } finally {
      if (this.uploadSignal === signal) this.uploadSignal = null
      this.setData({ busy: false, canCancel: false })
    }
  },

  rotateBy(delta) {
    const sin = Math.sin(delta)
    const cos = Math.cos(delta)
    const ox = this.crop.ox * cos - this.crop.oy * sin
    const oy = this.crop.ox * sin + this.crop.oy * cos
    this.crop.ox = ox
    this.crop.oy = oy
    this.crop.angle += delta
  },

  zoom(factor, anchorX, anchorY) {
    if (!(factor > 0)) return
    const centerX = PANEL_WIDTH / 2 + this.crop.ox
    const centerY = PANEL_HEIGHT / 2 + this.crop.oy
    const min = 0.05 * Math.min(PANEL_WIDTH / this.crop.width, PANEL_HEIGHT / this.crop.height)
    const max = 50 * Math.max(PANEL_WIDTH / this.crop.width, PANEL_HEIGHT / this.crop.height)
    const next = Math.min(max, Math.max(min, this.crop.scale * factor))
    const applied = next / this.crop.scale
    this.crop.scale = next
    this.crop.ox = anchorX - (anchorX - centerX) * applied - PANEL_WIDTH / 2
    this.crop.oy = anchorY - (anchorY - centerY) * applied - PANEL_HEIGHT / 2
  },

  measureViewport() {
    wx.createSelectorQuery().in(this).select("#viewport").boundingClientRect((rect) => {
      if (!rect || !(rect.width > 0) || !(rect.height > 0)) return
      this.viewWidth = rect.width
      this.viewHeight = rect.height
      this.viewLeft = rect.left
      this.viewTop = rect.top
      if (this.pendingGesture) {
        this.gesture = this.pendingGesture
        this.pendingGesture = null
        this.paint()
      }
    }).exec()
  },

  touchPoints(touches) {
    const points = []
    for (const touch of touches || []) {
      const located = gesture.canvasPoint(touch, {
        left: this.viewLeft,
        top: this.viewTop,
        width: this.viewWidth,
        height: this.viewHeight,
      })
      if (!located) return null
      points.push(located)
    }
    return points.length ? points : null
  },

  panelPoint(x, y) {
    return {
      x: x / this.viewWidth * PANEL_WIDTH,
      y: y / this.viewHeight * PANEL_HEIGHT,
    }
  },

  sample(width, height) {
    if (!this.sampleCanvas || this.sampleCanvas.width !== width || this.sampleCanvas.height !== height) {
      this.sampleCanvas = wx.createOffscreenCanvas({ type: "2d", width, height })
    }
    return this.draw(this.sampleCanvas, width, height, true)
  },

  /** 采样按尺寸分槽缓存：预览用 600×800，上传用 1200×1600，两者互不覆盖。 */
  async sampleFor(width, height) {
    const key = this.previewKey()
    const slot = width + "x" + height
    const hit = this.samples[slot]
    if (hit && hit.key === key) return hit.pixels
    const pixels = await this.sample(width, height)
    this.samples[slot] = { key, pixels }
    return pixels
  },

  paint() {
    if (!this.data.picture || this.data.previewMode) return
    this.canvas("#viewport").then((canvas) => {
      const width = Math.max(2, Math.round((canvas._displayWidth || 360) * 2))
      const height = Math.round(width * 4 / 3)
      return this.draw(canvas, width, height, false)
    }).catch((error) => this.setData({ error: userMessage(error, "画面预览失败，请重新选择图片。") }))
  },

  async paintPreview() {
    if (!this.preview) return
    const canvas = await this.canvas("#viewport")
    if (canvas.width !== PANEL_WIDTH) canvas.width = PANEL_WIDTH
    if (canvas.height !== PANEL_HEIGHT) canvas.height = PANEL_HEIGHT
    const context = canvas.getContext("2d")
    if (!this.previewImage) this.previewImage = context.createImageData(PANEL_WIDTH, PANEL_HEIGHT)
    upsample(this.previewImage.data, this.preview.indices, PREVIEW_WIDTH, PREVIEW_HEIGHT, PREVIEW_DIVISOR)
    context.putImageData(this.previewImage, 0, 0)
  },

  canvas(selector) {
    return new Promise((resolve, reject) => {
      wx.createSelectorQuery().in(this).select(selector).fields({ node: true, size: true }).exec((result) => {
        const found = result && result[0]
        if (!found || !found.node) {
          reject(new Error("取景画布还没有准备好"))
          return
        }
        found.node._displayWidth = found.width
        resolve(found.node)
      })
    })
  },

  draw(canvas, width, height, readPixels) {
    canvas.width = width
    canvas.height = height
    const context = canvas.getContext("2d")
    return this.loadImage(canvas).then((image) => {
      context.fillStyle = "#ffffff"
      context.fillRect(0, 0, width, height)
      context.save()
      const sx = width / PANEL_WIDTH
      const sy = height / PANEL_HEIGHT
      context.translate((PANEL_WIDTH / 2 + this.crop.ox) * sx, (PANEL_HEIGHT / 2 + this.crop.oy) * sy)
      context.rotate(this.crop.angle)
      context.drawImage(
        image,
        -this.crop.width * this.crop.scale * sx / 2,
        -this.crop.height * this.crop.scale * sy / 2,
        this.crop.width * this.crop.scale * sx,
        this.crop.height * this.crop.scale * sy,
      )
      context.restore()
      return readPixels ? context.getImageData(0, 0, width, height).data : null
    })
  },

  loadImage(canvas) {
    if (this.image && this.image.src === this.data.picture) return Promise.resolve(this.image)
    return new Promise((resolve, reject) => {
      const image = canvas.createImage()
      image.onload = () => {
        this.image = image
        resolve(image)
      }
      image.onerror = () => reject(new Error("这张图片无法读取"))
      image.src = this.data.picture
    })
  },
})

/** 让已经 setData 的进度先画出来，再进入下一段长计算。 */
function yieldToPage() {
  return new Promise((resolve) => setTimeout(resolve, 0))
}

function formatDuration(seconds) {
  const total = Math.max(0, Math.ceil(seconds || 0))
  if (total <= 1) return "不到 1 秒"
  if (total < 60) return `${total} 秒`
  const minutes = Math.floor(total / 60)
  const rest = total % 60
  return rest ? `${minutes} 分 ${rest} 秒` : `${minutes} 分钟`
}

/** 把半分辨率的抖动结果按块放大写回整幅 ImageData，省掉对每个面板像素重新求最近色。 */
function upsample(target, indices, width, height, scale) {
  const fullWidth = width * scale
  if (LITTLE_ENDIAN) {
    const out = new Uint32Array(target.buffer, target.byteOffset, target.length >> 2)
    for (let y = 0; y < height; y += 1) {
      for (let x = 0; x < width; x += 1) {
        const color = INK_PACKED[indices[y * width + x]]
        const left = x * scale
        for (let dy = 0; dy < scale; dy += 1) {
          const row = (y * scale + dy) * fullWidth + left
          for (let dx = 0; dx < scale; dx += 1) out[row + dx] = color
        }
      }
    }
    return
  }
  for (let y = 0; y < height; y += 1) {
    for (let x = 0; x < width; x += 1) {
      const color = INK_PACKED[indices[y * width + x]]
      const red = color & 0xff
      const green = (color >>> 8) & 0xff
      const blue = (color >>> 16) & 0xff
      for (let dy = 0; dy < scale; dy += 1) {
        for (let dx = 0; dx < scale; dx += 1) {
          const offset = ((y * scale + dy) * fullWidth + x * scale + dx) * 4
          target[offset] = red
          target[offset + 1] = green
          target[offset + 2] = blue
          target[offset + 3] = 255
        }
      }
    }
  }
}

function pair(touches) {
  const dx = touches[1].x - touches[0].x
  const dy = touches[1].y - touches[0].y
  return {
    x: (touches[0].x + touches[1].x) / 2,
    y: (touches[0].y + touches[1].y) / 2,
    distance: Math.hypot(dx, dy),
    angle: Math.atan2(dy, dx),
  }
}
