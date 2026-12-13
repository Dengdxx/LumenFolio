const workspace = require("../../frame/workspace")
const { formatBattery, formatEnvironment } = require("../../frame/protocol")

Component({
  properties: {
    showEnvironment: { type: Boolean, value: false },
  },

  data: {
    connected: false,
    state: "offline",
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
          if (this.visible) this.syncConnectionLabel()
        })
      }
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
    start() {
      this.stop()
      this.refresh()
      this.timer = setInterval(() => this.refresh(), 5000)
    },

    stop() {
      if (this.timer) clearInterval(this.timer)
      this.timer = null
    },

    syncConnectionLabel() {
      const session = workspace.current()
      if (!session) return
      const kind = session.activeKind() === "bluetooth" ? "蓝牙" : "Wi-Fi"
      this.setData({ connectionText: `已连接 · ${kind}` })
      this.scheduleMeasure()
    },

    async refresh() {
      if (!this.visible || this.polling) return
      const session = workspace.current()
      if (!session) {
        this.setData({
          connected: false,
          state: "offline",
          connectionText: "未连接",
          batteryText: "",
          environmentText: "",
        })
        this.scheduleMeasure()
        return
      }

      this.polling = true
      const kind = session.activeKind() === "bluetooth" ? "蓝牙" : "Wi-Fi"
      this.setData({ connected: true, state: "online", connectionText: `已连接 · ${kind}` })
      this.scheduleMeasure()
      try {
        const status = await session.liveStatus()
        if (!this.visible || workspace.current() !== session) return
        const latestKind = session.activeKind() === "bluetooth" ? "蓝牙" : "Wi-Fi"
        this.setData({
          connected: true,
          state: "online",
          connectionText: `已连接 · ${latestKind}`,
          batteryText: formatBattery(status),
          environmentText: formatEnvironment(status),
        })
        this.scheduleMeasure()
      } catch (error) {
        if (!this.visible || workspace.current() !== session) return
        const latestKind = session.activeKind() === "bluetooth" ? "蓝牙" : "Wi-Fi"
        this.setData({
          connected: true,
          state: "error",
          connectionText: `连接异常 · ${latestKind}`,
          batteryText: "",
          environmentText: "",
        })
        this.scheduleMeasure()
      } finally {
        this.polling = false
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
