const { clearAllThumbCaches } = require("./thumb")

const KNOWN_KEYS = [
  "lastFrame",
  "lumenfolio-frame",
  "lumenfolio-frame-addresses",
  "lf-covers-v1",
  "lumenfolio-thumb-cache-v1",
  "lumenfolio-sim-url",
]

/** 恢复出厂后清空小程序本地状态，避免旧设备历史、图库和预览继续显示。 */
function clearMiniProgramCaches() {
  const keys = new Set(KNOWN_KEYS)
  try {
    const info = wx.getStorageInfoSync && wx.getStorageInfoSync()
    for (const key of (info && info.keys) || []) keys.add(key)
  } catch {}
  for (const key of keys) {
    try { wx.removeStorageSync(key) } catch {}
  }
  clearAllThumbCaches()
}

function resetEpochKey(identity) {
  return "lumenfolio-reset-epoch-" + (identity || "global")
}

function handledResetEpoch(identity) {
  try {
    return Number(wx.getStorageSync(resetEpochKey(identity))) || 0
  } catch {
    return 0
  }
}

function rememberResetEpoch(identity, epoch) {
  try {
    wx.setStorageSync(resetEpochKey(identity), Number(epoch) || 0)
  } catch {}
}

module.exports = { clearMiniProgramCaches, handledResetEpoch, rememberResetEpoch }
