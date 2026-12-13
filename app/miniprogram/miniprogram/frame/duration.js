/** 轮播用整分钟保存，照片可选 0 继承默认值。 */
function durationLabel(minutes) {
  if (!minutes) return "跟随默认"
  return minutes % 60 ? `${minutes} 分钟` : `${minutes / 60} 小时`
}

function chooseDuration(inherit, save) {
  const choices = inherit ? [0, 15, 30, 60, 120] : [15, 30, 60, 120, 240]
  wx.showActionSheet({
    itemList: [...choices.map(durationLabel), "自定义时长"],
    success({ tapIndex }) {
      if (tapIndex < choices.length) return save(choices[tapIndex])
      wx.showModal({
        title: "展示时长（分钟）",
        editable: true,
        placeholderText: "输入 1 至 1440 的整数",
        success({ confirm, content }) {
          if (!confirm) return
          if (!/^\d{1,4}$/.test(content) || Number(content) < 1 || Number(content) > 1440) {
            wx.showToast({ title: "请输入 1 至 1440 的整数", icon: "none" })
            return
          }
          save(Number(content))
        },
      })
    },
  })
}

module.exports = { chooseDuration, durationLabel }
