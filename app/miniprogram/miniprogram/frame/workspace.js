/** 当前小程序只保留一台相框会话。页面切换不重新连接。 */

let session = null

function open(next) {
  if (session && session !== next) session.close()
  session = next
  if (next && next.identity) {
    next.syncClock().catch(() => {})
    const previous = wx.getStorageSync("lastFrame") || {}
    const deviceId = next.link.kind === "bluetooth" ? next.link.deviceId :
      (previous.identity === next.identity ? previous.deviceId : "")
    wx.setStorageSync("lastFrame", { identity: next.identity, deviceId, name: next.link.name })
  }
}

function current() {
  return session
}

function close() {
  if (session) session.close()
  session = null
}

module.exports = { open, current, close }
