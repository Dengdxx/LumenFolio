function localDateTag() {
  const now = new Date()
  const y = now.getFullYear()
  const m = String(now.getMonth() + 1).padStart(2, "0")
  const d = String(now.getDate()).padStart(2, "0")
  return `${y}-${m}-${d}`
}

function sessionScope(session) {
  return session ? String(session.identity || session.label() || "default") : ""
}

function thumbCacheKey(session, picture) {
  const id = picture && picture.id ? picture.id : ""
  const rev = picture && picture.revision ? picture.revision : ""
  const day = picture && (picture.isWidget || /^(weather|LF-(calendar|memo|countdown)(-\d{13})?)\.bin$/i.test(id)) ? `:${localDateTag()}` : ""
  const usb = session?.lastStatus?.usb_revision || session?.usb
  return `${sessionScope(session)}::${id}::${rev}${day}${revisionTag(usb)}`
}
function revisionTag(usb) {
  return usb ? ":usb" + usb : ""
}

const prefix = "lf-gallery-v1:"

/** 每台相框只保留最近一次清单。离线副本仅供浏览，设备回包决定可写状态。 */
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
      identity, pictures, version: lastStatus?.gallery_version, updated: Date.now(), current: lastStatus && lastStatus.current_frame,
      card: lastStatus && lastStatus.card_id, usb: lastStatus && lastStatus.usb_revision, next: data.next || "",
    })
  } catch {}
}

// 仅记录真正完成刷新的画面，保留清单的同步时间与版本。
function rememberCurrent(identity, status) {
  if (!identity || !status?.current_frame || status.mounted === false) return
  const saved = readGallery(identity)
  if (!saved || saved.current === status.current_frame || saved.card !== status.card_id ||
      saved.usb !== status.usb_revision) return
  try { wx.setStorageSync(prefix + identity, { ...saved, current: status.current_frame }) } catch {}
}

function forgetGallery(identity) {
  if (!identity) return
  try { wx.removeStorageSync(prefix + identity) } catch {}
}

module.exports = { thumbCacheKey, sessionScope, readGallery, saveGallery, rememberCurrent, forgetGallery }
