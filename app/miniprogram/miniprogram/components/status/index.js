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
      this.detachHints()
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
      this.detachHints()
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
      if (session?.lastStatus?.display_state === "busy" || session?.lastStatus?.weather_busy) return 3000
      if (session?.link?.statusNotify) return 45000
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

    detachHints() {
      clearTimeout(this.hintTimer)
      if (this.observed && this.observed.onStatusHint === this.hint) this.observed.onStatusHint = null
      this.observed = null
    },

    syncFromSession() {
      const session = workspace.current()
      if (this.observed !== session) {
        this.detachHints()
        if (session) {
          this.observed = session
          this.hint = () => {
            clearTimeout(this.hintTimer)
            this.hintTimer = setTimeout(() => {
              if (!this.visible || workspace.current() !== session) return
              if (this.polling || session.statusPending || session.borrowingWifi || session.link?.queue?.pending) {
                this.hint()
                return
              }
              this.scheduleNext(500)
            }, 250)
          }
          session.onStatusHint = this.hint
        }
      }
      if (!session) {
        this.setData({
          connected: false,
          state: "offline",
          refreshing: false,
          connectionText: "未连接",
          batteryText: "",
          environmentText: "",
        })
        return
      }
      const kind = session.activeKind() === "bluetooth" ? "蓝牙" : "Wi-Fi"
      const last = session.lastStatus
      const hasError = Boolean(session.statusError)
      this.setData({
        connected: true,
        state: hasError ? "error" : "online",
        connectionText: hasError ? `${kind}异常` : `${kind}已连接`,
        batteryText: formatBattery(last, true),
        environmentText: last ? formatEnvironment(last) : "",
      })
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
      if (session.upgrading) return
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
  },
})
