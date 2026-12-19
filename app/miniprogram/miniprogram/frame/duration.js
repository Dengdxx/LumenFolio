/** 轮播用整分钟保存（固定为 5 的倍数），照片可选 0 继承默认值。 */
function durationLabel(minutes) {
  if (!minutes) return "跟随默认"
  return minutes % 60 ? `${minutes} 分钟` : `${minutes / 60} 小时`
}

function validateCustomMinutes(content) {
  const trimmed = String(content || "").trim()
  if (!/^\d{1,4}$/.test(trimmed)) return 0
  const value = Number(trimmed)
  if (value < 5 || value > 1440 || value % 5 !== 0) return 0
  return value
}

function chooseDuration(inherit, save) {
  const choices = inherit ? [0, 5, 15, 30, 60] : [5, 15, 30, 60, 120]
  wx.showActionSheet({
    itemList: [...choices.map(durationLabel), "自定义时长"],
    success({ tapIndex }) {
      if (tapIndex < choices.length) return save(choices[tapIndex])
      wx.showModal({
        title: "展示时长（5 的倍数，分钟）",
        editable: true,
        placeholderText: "输入 5 至 1440 且为 5 的倍数",
        success({ confirm, content }) {
          if (!confirm) return
          const value = validateCustomMinutes(content)
          if (!value) {
            wx.showToast({ title: "请输入 5 至 1440 的 5 的倍数", icon: "none" })
            return
          }
          save(value)
        },
      })
    },
  })
}

module.exports = { chooseDuration, durationLabel, validateCustomMinutes }
