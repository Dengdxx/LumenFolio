/** 当前小程序只保留一台相框会话。页面切换不重新连接。 */

const { updateInfo } = require("./firmware")
let session = null
let badgeVisible = false
const listeners = new Set()

function notify() {
  const show = !!updateInfo(session?.lastStatus).available
  if (show !== badgeVisible && typeof wx !== "undefined") {
    badgeVisible = show
    const method = show ? "showTabBarRedDot" : "hideTabBarRedDot"
    if (wx[method]) wx[method]({ index: 4, fail() {} })
  }
  for (const listener of [...listeners]) {
    try {
      listener(session)
    } catch {}
  }
}

function subscribe(listener) {
  listeners.add(listener)
  return () => listeners.delete(listener)
}

function open(next) {
  if (session && session !== next) session.close()
  session = next
  if (next) {
    next.onTransferState = () => {
      if (session !== next) return
      if (!next.upgrading && next.link.kind === "bluetooth" && next.link.connected === false) {
        close()
        return
      }
      notify()
    }
  }
  if (next && next.identity) {
    next.syncClock().catch(() => {})
    const previous = wx.getStorageSync("lastFrame") || {}
    const deviceId = next.link.kind === "bluetooth" ? next.link.deviceId :
      (previous.identity === next.identity ? previous.deviceId : "")
    const deviceName = next.lastStatus && typeof next.lastStatus.device_name === "string" && next.lastStatus.device_name.trim()
      ? next.lastStatus.device_name.trim()
      : next.link.name
    wx.setStorageSync("lastFrame", { identity: next.identity, deviceId, name: deviceName })
  }
  notify()
}

function current() {
  return session
}

function close() {
  if (session) session.close()
  session = null
  notify()
}

module.exports = { open, current, close, subscribe, notify }
