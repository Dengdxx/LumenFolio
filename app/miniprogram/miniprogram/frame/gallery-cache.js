/** 每台相框只保留最近一次清单。离线副本仅供浏览，设备回包决定可写状态。 */
function revisionTag(usb) {
  return usb ? ":usb" + usb : ""
}

const prefix = "lf-gallery-v1:"

function readGallery(identity) {
  try {
    const id = identity || wx.getStorageSync("lastFrame").identity
    const saved = id && wx.getStorageSync(prefix + id)
    if (saved && saved.identity === id && Array.isArray(saved.pictures) &&
        saved.pictures.every(item => item && typeof item.id === "string")) return saved
  } catch {}
  return null
}

function saveGallery(session, data) {
  if (!session || !session.identity) return
  const { identity, lastStatus } = session
  const pictures = data.pictures.map(({ id, name, revision, title, enabled, minutes }) =>
    ({ id, name, revision, title, enabled, minutes }))
  try {
    wx.setStorageSync(prefix + identity, {
      identity, pictures, updated: Date.now(), current: lastStatus && lastStatus.current_frame,
      card: lastStatus && lastStatus.card_id, usb: lastStatus && lastStatus.usb_revision, next: data.next || "",
    })
  } catch {}
}

function forgetGallery(identity) {
  if (!identity) return
  try { wx.removeStorageSync(prefix + identity) } catch {}
}

module.exports = { revisionTag, readGallery, saveGallery, forgetGallery }
