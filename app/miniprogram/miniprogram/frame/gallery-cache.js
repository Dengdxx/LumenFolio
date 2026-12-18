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

const uploadedPrefix = "lf-uploaded-v1:"
const prefix = "lf-gallery-v1:"
const currentPrefix = "lf-current-v1:"

function readCurrent(identity) {
  try {
    const saved = wx.getStorageSync(currentPrefix + identity)
    if (saved?.identity === identity && typeof saved.current === "string") return saved
  } catch {}
  return null
}

/** 每台相框只保留最近一次清单。离线副本仅供浏览，设备回包决定可写状态。 */
function readGallery(identity) {
  try {
    const id = identity || wx.getStorageSync("lastFrame").identity
    const saved = id && wx.getStorageSync(prefix + id)
    if (saved && saved.identity === id && Array.isArray(saved.pictures) &&
        saved.pictures.every(item => item && typeof item.id === "string")) {
      const last = readCurrent(id)
      if (last && last.card === saved.card && last.usb === saved.usb) saved.current = last.current
      return saved
    }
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
  if (!identity || typeof status?.current_frame !== "string" || status.mounted === false ||
      ["connected", "ejecting"].includes(status.usb_state)) return
  const last = readCurrent(identity)
  if (last && last.current === status.current_frame && last.card === status.card_id &&
      last.usb === status.usb_revision && last.version === status.gallery_version) return
  try {
    wx.setStorageSync(currentPrefix + identity, {
      identity, current: status.current_frame, card: status.card_id,
      usb: status.usb_revision, version: status.gallery_version,
    })
  } catch {}
}

// 刚上传时图库可能尚未读取，或新照片在后续分页。只为最近一次上传保留版本映射。
async function cacheUpload(session, id, receipt, frame) {
  const { identity } = session
  if (!identity || !receipt.revision || receipt.gallery_version == null || receipt.card_id == null ||
      receipt.usb_revision == null || session.closed) return
  const data = require("./dither").frameThumbnail(frame)
  if (!data) return
  const { bmpFromThumb, writeThumbnail, removeFile, loadThumbIndex, cacheThumbnail } = require("./thumb")
  const path = await writeThumbnail(bmpFromThumb(data, 600, 800))
  const picture = { id, revision: receipt.revision }
  const key = thumbCacheKey({ identity, usb: receipt.usb_revision }, picture)
  if (session.closed || session.identity !== identity || !cacheThumbnail(loadThumbIndex(), key, path)) {
    removeFile(path)
    return
  }
  if (session.readState) session.readState.uploadKey = key
  wx.setStorageSync(uploadedPrefix + identity, {
    ...picture, version: receipt.gallery_version, card: receipt.card_id, usb: receipt.usb_revision,
  })
}

function uploadedPicture(identity, id, card, usb, version) {
  try {
    const saved = wx.getStorageSync(uploadedPrefix + identity)
    if (saved && saved.id === id && saved.card === card && saved.usb === usb && saved.version === version) return saved
  } catch {}
  return null
}

function forgetGallery(identity) {
  if (!identity) return
  try { wx.removeStorageSync(uploadedPrefix + identity) } catch {}
  try { wx.removeStorageSync(prefix + identity) } catch {}
  try { wx.removeStorageSync(currentPrefix + identity) } catch {}
}

module.exports = { cacheUpload, uploadedPicture, thumbCacheKey, sessionScope, readGallery, readCurrent, saveGallery, rememberCurrent, forgetGallery }
