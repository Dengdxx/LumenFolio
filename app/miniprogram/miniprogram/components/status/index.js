const workspace = require("../../frame/workspace")
const { formatBattery, formatEnvironment } = require("../../frame/protocol")

Component({
  properties: {
    showEnvironment: { type: Boolean, value: true },
  },

  data: {
    connected: false,
    state: "offline",
    refreshing: false,
    connectionText: "未连接",
    batteryText: "",
    environmentText: "",
    marquee: false,
    marqueeDuration: 0,
  },

  pageLifetimes: {
    show() {
      this.visible = true
      if (!this.unsubscribe) {
        this.unsubscribe = workspace.subscribe(() => {
          if (this.visible) this.syncFromSession()
        })
      }
      this.syncFromSession()
      this.start()
    },
    hide() {
      this.visible = false
      if (this.unsubscribe) {
        this.unsubscribe()
        this.unsubscribe = null
      }
      this.stop()
    },
  },

  lifetimes: {
    detached() {
      this.visible = false
      if (this.unsubscribe) {
        this.unsubscribe()
        this.unsubscribe = null
      }
      this.stop()
    },
  },

  methods: {
    pollIntervalMs() {
      const session = workspace.current()
      return session && session.activeKind() === "bluetooth" ? 10000 : 5000
    },

    scheduleNext(delayMs = this.pollIntervalMs()) {
      this.stop()
      if (!this.visible) return
      const generation = this.pollGeneration || 0
      this.timer = setTimeout(async () => {
        this.timer = null
        if (!this.visible || generation !== (this.pollGeneration || 0)) return
        await this.refresh(false)
        if (this.visible && generation === (this.pollGeneration || 0)) {
          this.scheduleNext()
        }
      }, Math.max(500, delayMs))
    },

    start() {
      this.stop()
      const generation = this.pollGeneration || 0
      const session = workspace.current()
      const interval = this.pollIntervalMs()
      const age = session && session.lastStatusAt ? Date.now() - session.lastStatusAt : Infinity
      if (session && age < interval) {
        this.scheduleNext(interval - age)
        return
      }
      this.refresh(false).finally(() => {
        if (this.visible && generation === (this.pollGeneration || 0)) {
          this.scheduleNext()
        }
      })
    },

    stop() {
      this.pollGeneration = (this.pollGeneration || 0) + 1
      if (this.timer) clearTimeout(this.timer)
      this.timer = null
    },

    syncFromSession() {
      const session = workspace.current()
      if (!session) {
        this.setData({
          connected: false,
          state: "offline",
          refreshing: false,
          connectionText: "未连接",
          batteryText: "",
          environmentText: "",
        })
        this.scheduleMeasure()
        return
      }
      const kind = session.activeKind() === "bluetooth" ? "蓝牙" : "Wi-Fi"
      const last = session.lastStatus
      const hasError = Boolean(session.statusError)
      this.setData({
        connected: true,
        state: hasError ? "error" : "online",
        connectionText: hasError ? `连接异常 · ${kind}` : `已连接 · ${kind}`,
        batteryText: last ? formatBattery(last) : "",
        environmentText: last ? formatEnvironment(last) : "",
      })
      this.scheduleMeasure()
    },

    tapStatus() {
      const session = workspace.current()
      if (!session) {
        wx.showToast({ title: "尚未连接相框", icon: "none" })
        return
      }
      this.refresh(true)
    },

    async refresh(manual = false) {
      if (!this.visible) return
      const session = workspace.current()
      if (!session) {
        this.syncFromSession()
        return
      }
      // 蓝牙通道繁忙或正在切换局域网时跳过定时轮询，避免争抢 GATT 串行队列和射频时隙。
      const queueBusy = Boolean(session.link && session.link.queue && session.link.queue.pending > 0)
      if (!manual && session.link.kind === "bluetooth" &&
          (session.prewarming || session.preparing || session.previewBusy > 0 || session.borrowingWifi > 0 || queueBusy)) return
      if (this.polling && !manual) return

      this.polling = true
      if (manual) this.setData({ refreshing: true })
      this.syncFromSession()
      try {
        await session.liveStatus()
        if (!this.visible || workspace.current() !== session) return
        this.syncFromSession()
        if (manual) wx.showToast({ title: "状态已刷新", icon: "none" })
      } catch (error) {
        if (!this.visible || workspace.current() !== session) return
        this.syncFromSession()
        if (manual) wx.showToast({ title: "刷新失败，请稍后重试", icon: "none" })
      } finally {
        this.polling = false
        if (this.visible && this.data.refreshing) this.setData({ refreshing: false })
      }
    },

    scheduleMeasure() {
      if (!this.visible) return
      wx.nextTick(() => {
        if (!this.visible) return
        const query = this.createSelectorQuery()
        query.select("#status-scroll").boundingClientRect()
        query.select("#status-segment").boundingClientRect()
        query.exec((result) => {
          const box = result && result[0]
          const segment = result && result[1]
          if (!box || !segment || !box.width || !segment.width) return
          const overflow = segment.width > box.width + 1
          const duration = overflow ? Math.max(6, Math.min(20, Math.round(segment.width / 40))) : 0
          if (this.data.marquee !== overflow || this.data.marqueeDuration !== duration) {
            this.setData({ marquee: overflow, marqueeDuration: duration })
          }
        })
      })
    },
  },
})
