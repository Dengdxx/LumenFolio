const { uploadedPicture, readGallery, readCurrent, thumbCacheKey } = require("./gallery-cache")
const { findThumb, findCover, saveCover, bmpFromThumb, writeThumbnail, removeFile } = require("./thumb")

function diskBusy(status) {
  return !!status && ["connected", "ejecting"].includes(status.usb_state)
}

function frameName(id) {
  if (!id) return ""
  if (/^weather\.bin$/i.test(id)) return "天气画报"
  const widget = /^LF-(calendar|memo|countdown)(?:-\d+)?\.bin$/i.exec(id)
  return widget ? { calendar: "日历", memo: "备忘录", countdown: "纪念日" }[widget[1].toLowerCase()]
    : id.replace(/\.bin$/i, "")
}

function activity(status, age) {
  if (!status) return ""
  if (diskBusy(status)) return "电脑正在管理 SD 卡，请在电脑上安全弹出"
  if (status.mounted === false) return "请检查 SD 卡，插入后自动恢复"
  if (status.weather_busy && !status.pending_frame) return "正在更新天气"
  if (status.display_state === "busy") {
    if (status.refresh_left < 0) return status.weather_busy ? "正在更新天气" : "正在准备画面"
    const left = status.refresh_left - age
    return left > 0 ? "正在刷新 · 预计还需 " + left + " 秒" : "正在完成刷新"
  }
  if (/failed|no-fb/.test(status.display_result || "")) return "画面更新失败，请检查相框后重试"
  if (status.power_mode === "protect") return "低电保护中，建议充电"
  if (status.rtc === 0) return "等待校准相框时间"
  if (status.remaining < 0) return "手动切换"
  if (status.remaining >= 0 && status.next_frame) {
    const left = Math.max(0, status.remaining - age)
    const action = status.next_frame === status.current_frame ? "更新" : "切换"
    if (!left) return "等待" + action
    return (left >= 60 ? Math.ceil(left / 60) + " 分钟" : left + " 秒") + "后" + action
  }
  return "相框已连接"
}

/** 首页与图库按相同的组件日期和文件版本查找缓存。 */
function portrait(page, session, status) {
  const identity = session?.identity || wx.getStorageSync("lastFrame")?.identity
  if (!identity) return {}
  const last = status ? null : readCurrent(identity) || readGallery(identity)
  const id = status ? status.pending_frame || status.current_frame : last?.current
  if (!id) return {}
  const card = status ? status.card_id : last.card
  const usb = status ? status.usb_revision : last.usb
  const version = status ? status.gallery_version : last.version
  const key = JSON.stringify([thumbCacheKey({ identity, usb }, { id }), card, version])
  // 同一页收到电量或进度通知时，复用已解析的图库项，避免反复读取整份清单。
  const uploadKey = session?.readState?.uploadKey
  if (page.portrait?.key === key && page.portrait.uploadKey === uploadKey) return page.portrait
  const saved = readGallery(identity)
  const compatible = saved && saved.card === card && saved.usb === usb && saved.version === version
  const picture = (compatible && saved.pictures.find(item => item.id === id)) ||
    uploadedPicture(identity, id, card, usb, version)
  const title = picture?.title || frameName(id)
  const image = picture ? findThumb(thumbCacheKey({ identity, usb }, picture)) : ""
  page.portrait = { id, title, key, image, uploadKey }
  return page.portrait
}

function cancelCover(page) {
  clearTimeout(page.coverTimer)
  if (page.coverSignal) {
    page.coverSignal.aborted = true
    page.coverSignal.cancel?.()
    page.coverSignal = null
  }
}

/** 复用已核验且未超时的局域网会话，失败时沿用主通道。首页不主动拉起无线网络。 */
async function fetchCover(session, id, signal) {
  const query = { source: "sd", id, scale: "20", format: "lth3" }
  const lan = session.lanSession
  if (lan && !lan.closed && lan.identity === session.identity &&
      Date.now() - session.lastLanOkAt < session.lanIdleWindowMs()) {
    try {
      const response = await lan.link.request("GET", "/frame/thumb", { query, timeout: 2500, signal })
      if (response.status === 200) session.lastLanOkAt = Date.now()
      return response
    } catch (error) {
      if (signal.aborted || error.cancelled || session.closed || session.lanSession !== lan) throw error
      session.lanSession = null
      session.lastLanOkAt = 0
      session.setWifiWarmState("idle")
    }
  }
  if (signal.aborted) return
  return session.link.request("GET", "/frame/thumb", { query, timeout: 12000, signal })
}

/** 离页、切图或电脑占卡后丢弃旧结果。 */
function syncCover(page, session, status, card, patch) {
  const { id, key } = card
  const blocked = !id || patch.diskBusy || status?.mounted === false
  const cache = page.coverCache
  const cached = cache && cache.key === key ? cache.path : ""
  const path = page.brokenImages?.has(card.image) ? "" : card.image
  if (!blocked && !path && !cached && card.small === undefined) card.small = findCover(key)
  const small = cached || card.small || ""
  patch.liveImage = blocked ? "" : path || (page.brokenImages?.has(small) ? "" : small)
  if (page.coverKey !== key || page.coverSession !== session) {
    cancelCover(page)
    page.coverKey = key
    page.coverSession = session
    page.coverFailures = 0
  }
  const shouldFetch = page.coverFailures < 2 && session && !blocked && !patch.liveBusy && !patch.liveImage && status?.gallery_version != null
  patch.coverLoading = !!shouldFetch
  patch.coverRetry = !!(session && !blocked && !patch.liveBusy && !patch.liveImage &&
    !shouldFetch && status?.gallery_version != null)
  if (page.coverSignal?.key === key && shouldFetch) return
  cancelCover(page)
  if (!shouldFetch) return
  const signal = page.coverSignal = { key, aborted: false }
  page.coverTimer = setTimeout(async () => {
    try {
      const response = await fetchCover(session, id, signal)
      if (signal.aborted) return
      if (response.status !== 200) throw new Error("缩略图读取失败 " + response.status)
      const file = await writeThumbnail(bmpFromThumb(response.body, 60, 80))
      if (signal.aborted) {
        removeFile(file)
        return
      }
      if (page.coverCache) removeFile(page.coverCache.path)
      // 存储配额不足时仍可在本页查看，卸载时仅回收临时文件。
      page.coverCache = saveCover(session.identity, key, file) ? null : { key, path: file }
      card.small = file
      page.setData({ liveImage: file, coverRetry: false })
    } catch (error) {
      if (!signal.aborted) {
        page.coverFailures++
        console.warn("[cover]", error.message)
      }
    } finally {
      if (page.coverSignal === signal) {
        page.coverSignal = null
        page.setData({ coverLoading: false, coverRetry: !page.data.liveImage })
      }
    }
  }, session.link.kind === "wifi" || session.lanSession ? 100 : 350)
}

/** 每页只监听可见期间的会话。秒数在本地递减，状态刷新由公共状态栏负责。 */
function observe(page, workspace, home = false) {
  detach(page)
  const sync = () => {
    const session = workspace.current()
    const status = session?.lastStatus
    const wasLocked = page.data.diskBusy
    const locked = diskBusy(status)
    const age = Math.max(0, Math.floor((Date.now() - (session?.lastStatusAt || Date.now())) / 1000))
    const detail = activity(status, age)
    const patch = {
      diskBusy: locked, liveCurrent: status?.current_frame || "", liveNext: status?.next_frame || "",
      livePending: status?.pending_frame || "", liveActivity: detail,
      liveBusy: status?.display_state === "busy" || !!status?.weather_busy,
    }
    if (home) {
      const card = portrait(page, session, status)
      patch.liveTitle = locked ? "已连接电脑" : card.title || "我的相框"
      patch.nextTitle = status?.next_frame && status.next_frame !== card.id ? frameName(status.next_frame) : ""
      syncCover(page, session, status, card, patch)
      patch.hasLast = Boolean(card.title)
      patch.liveActivity = session ? detail : "连接后同步当前画面"
    }
    page.setData(patch)
    if (page.onFrameStatus) page.onFrameStatus(session, status, wasLocked)
    clearInterval(page.liveClock)
    if (home && status && (status.remaining >= 0 || status.display_state === "busy")) {
      const sampled = session.lastStatusAt
      page.liveClock = setInterval(() => {
        const label = activity(status, Math.floor((Date.now() - sampled) / 1000))
        if (label !== page.data.liveActivity) page.setData({ liveActivity: label })
      }, 1000)
    }
  }
  if (workspace.subscribe) page.stopLive = workspace.subscribe(sync)
  sync()
}

function detach(page) {
  cancelCover(page)
  page.portrait = null
  page.coverSession = null
  clearInterval(page.liveClock)
  if (page.stopLive) page.stopLive()
  page.stopLive = null
}

module.exports = { diskBusy, activity, observe, detach }
