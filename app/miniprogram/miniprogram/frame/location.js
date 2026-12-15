const LOCATION_PURPOSE = "获取当前经纬度，设置天气小组件的地点；经用户确认后才保存到相框。"

function privacyAuthorize() {
  return new Promise((resolve, reject) => {
    if (typeof wx.requirePrivacyAuthorize !== "function") return resolve()
    wx.requirePrivacyAuthorize({
      success: resolve,
      fail: ({ errMsg }) => reject(Object.assign(new Error(errMsg || "需要用户同意隐私协议"), { stage: "privacy" })),
    })
  })
}

function getWxLocation() {
  return new Promise((resolve, reject) => {
    wx.getLocation({
      type: "wgs84",
      isHighAccuracy: true,
      highAccuracyExpireTime: 5000,
      success: resolve,
      fail: ({ errMsg }) => reject(Object.assign(new Error(errMsg || "获取定位失败"), { stage: "location" })),
    })
  })
}

function isValidCoordinate(latitude, longitude) {
  return Number.isFinite(latitude) && Number.isFinite(longitude) &&
    Math.abs(latitude) <= 90 && Math.abs(longitude) <= 180
}

function roundCoordinate(value) {
  return Number(Number(value).toFixed(2))
}

/**
 * 用户点击后的唯一定位入口。
 *
 * 只在明确授权并定位成功时返回坐标；不缓存结果、不后台重试。
 * @returns {Promise<{latitude:number, longitude:number}>}
 */
async function requestLocationOnce() {
  await privacyAuthorize()
  const { latitude, longitude } = await getWxLocation()
  if (!isValidCoordinate(latitude, longitude)) {
    throw Object.assign(new Error("定位结果无效"), { stage: "location" })
  }
  return { latitude: roundCoordinate(latitude), longitude: roundCoordinate(longitude) }
}

module.exports = {
  LOCATION_PURPOSE,
  isValidCoordinate,
  roundCoordinate,
  requestLocationOnce,
}
