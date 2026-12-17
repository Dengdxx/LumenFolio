const LOCATION_PURPOSE = "获取当前模糊位置和中文城市名，设置天气小组件地点；经用户确认后才保存到相框。"
const { userMessage } = require("./errors")

function privacyAuthorize() {
  return new Promise((resolve, reject) => {
    if (typeof wx.requirePrivacyAuthorize !== "function") return resolve()
    wx.requirePrivacyAuthorize({
      success: resolve,
      fail: (error) => reject(Object.assign(
        new Error(userMessage(error, "需要同意隐私保护指引才能获取当前位置；也可以直接输入城市名称。")),
        { stage: "privacy" },
      )),
    })
  })
}

function getWxFuzzyLocation() {
  return new Promise((resolve, reject) => {
    if (typeof wx.getFuzzyLocation !== "function") {
      reject(Object.assign(new Error("当前微信版本不支持模糊定位"), { stage: "location" }))
      return
    }
    wx.getFuzzyLocation({
      type: "wgs84",
      success: resolve,
      fail: (error) => reject(Object.assign(
        new Error(userMessage(error, "未能获取当前位置，请允许定位后重试；也可以直接输入城市名称。")),
        { stage: "location" },
      )),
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

/** 把地理编码结果中的省、市、区名整理成便于人工确认的中文地点。 */
function placeLabel(place) {
  if (!place) return ""
  const province = String(place.province || "").trim()
  const city = String(place.city || "").trim()
  const name = String(place.name || "").trim()
  const parts = []
  const add = (value) => {
    if (!value || parts.some((item) => item.includes(value) || value.includes(item))) return
    parts.push(value)
  }
  add(province)
  add(city)
  add(name)
  return parts.join(" · ")
}

// 只在用户点击获取位置后申请隐私授权，坐标按天气接口的精度保留两位。
async function requestLocationOnce() {
  await privacyAuthorize()
  const { latitude, longitude } = await getWxFuzzyLocation()
  if (!isValidCoordinate(latitude, longitude)) {
    throw Object.assign(new Error("定位结果无效，请重新获取位置。"), { stage: "location" })
  }
  return { latitude: roundCoordinate(latitude), longitude: roundCoordinate(longitude) }
}

module.exports = {
  LOCATION_PURPOSE,
  isValidCoordinate,
  placeLabel,
  roundCoordinate,
  requestLocationOnce,
}
