const { readGallery, thumbCacheKey } = require("./gallery-cache")
const { loadThumbIndex, bmpFromThumb, writeThumbnail, removeFile } = require("./thumb")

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
function portrait(session, status) {
  const saved = readGallery(session?.identity)
  const id = status ? status.pending_frame || status.current_frame : saved?.current
  const compatible = !status || (saved?.card === status.card_id && saved?.usb === status.usb_revision &&
    saved?.version === status.gallery_version)
  const picture = compatible && saved?.pictures.find(item => item.id === id)
  const title = picture?.title || frameName(id)
  let image = ""
  if (picture) {
    image = loadThumbIndex().get(thumbCacheKey(saved, picture)) || ""
  }
  return { id, title, image }
}

function cancelCover(page) {
  clearTimeout(page.coverTimer)
  if (page.coverSignal) {
    page.coverSignal.aborted = true
    page.coverSignal.cancel?.()
    page.coverSignal = null
  }
}

/** 缺少缓存时只走当前主通道，不唤醒 Wi-Fi。离页、切图或电脑占卡后丢弃旧结果。 */
function syncCover(page, session, status, card, patch) {
  const id = card.id
  const key = [session?.identity, status?.card_id, status?.usb_revision, status?.gallery_version, id].join("|")
  const blocked = !id || patch.diskBusy || status?.mounted === false
  const cache = page.coverCache
  const cached = cache?.key === key && cache.path
  const path = card.image === page.brokenImage ? "" : card.image
  patch.liveImage = blocked ? "" : path || cached || ""
  if (page.coverKey !== key || page.coverSession !== session) {
    cancelCover(page)
    page.coverKey = key
    page.coverSession = session
    page.coverFailures = 0
  }
  const shouldFetch = page.coverFailures < 2 && session && !blocked && !patch.liveBusy && !patch.liveImage && status?.gallery_version != null
  patch.coverLoading = !!shouldFetch
  if (page.coverSignal?.key === key && shouldFetch) return
  cancelCover(page)
  if (!shouldFetch) return
  const signal = page.coverSignal = { key, aborted: false }
  page.coverTimer = setTimeout(async () => {
    try {
      const response = await session.link.request("GET", "/frame/thumb", {
        query: { source: "sd", id, scale: "20" }, timeout: 12000, signal,
      })
      if (signal.aborted) return
      if (response.status !== 200) throw new Error("缩略图读取失败 " + response.status)
      const file = await writeThumbnail(bmpFromThumb(response.body, 60, 80))
      if (signal.aborted) {
        removeFile(file)
        return
      }
      if (page.coverCache) removeFile(page.coverCache.path)
      page.coverFailures = 0
      page.coverCache = { key, path: file }
      page.setData({ liveImage: file })
    } catch (error) {
      if (!signal.aborted) {
        page.coverFailures++
        console.warn("[cover]", error.message)
      }
    } finally {
      if (page.coverSignal === signal) {
        page.coverSignal = null
        page.setData({ coverLoading: false })
      }
    }
  }, 550)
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
      const card = portrait(session, status)
      patch.liveTitle = locked ? "已连接电脑" : card.title || "我的相框"
      patch.nextTitle = status?.next_frame && status.next_frame !== card.id ? frameName(status.next_frame) : ""
      syncCover(page, session, status, card, patch)
      patch.hasLast = Boolean(card.title)
      patch.liveActivity = session ? detail : "上次显示 · 等待连接"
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
  page.coverSession = null
  clearInterval(page.liveClock)
  if (page.stopLive) page.stopLive()
  page.stopLive = null
}

module.exports = { diskBusy, activity, observe, detach }
