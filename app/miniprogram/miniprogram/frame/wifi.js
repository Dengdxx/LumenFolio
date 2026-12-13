/** Wi-Fi 配网页共用的展示、校验和状态轮询。 */


const WIFI_REASONS = {
  2: "认证超时",
  8: "连接被热点中断",
  15: "密码错误或握手超时",
  200: "信号超时，请靠近路由器",
  201: "找不到该 Wi-Fi（请确认名称并只使用 2.4GHz）",
  202: "认证失败，通常是密码错误",
  203: "连接请求被热点拒绝",
  204: "密码错误或握手超时",
  205: "连接热点失败",
}

const PASSWORD_REASONS = new Set([15, 202, 204])
const TERMINAL_REASONS = new Set([15, 200, 201, 202, 204])

/** 把 ESP-IDF 的 Wi-Fi reason 转成用户能处理的提示。 */
function wifiReasonLabel(reason) {
  const code = Number(reason) || 0
  if (!code) return ""
  return WIFI_REASONS[code] || `Wi-Fi 错误码 ${code}`
}

function wifiSummary(wifi) {
  if (!wifi) return "读取中…"
  const ssid = wifi.ssid || "该网络"
  if (wifi.connected) {
    return `已配网 · 已连接到 ${ssid}${wifi.ip ? ` · IP ${wifi.ip}` : ""}`
  }
  if (!wifi.configured) return "未配网"
  if (wifi.active === false) return "已配网 · 休眠"
  const reason = wifiReasonLabel(wifi.reason)
  return reason ? `已配网 · ${reason}` : "已配网 · 正在连接…"
}

/** 首页配网条只显示结论；SSID、IP 与错误原因放在点开的详情里。 */
function wifiBrief(wifi) {
  if (!wifi) return "读取中…"
  if (wifi.connected) return "已配网 · 已连接"
  if (!wifi.configured) return "未配网"
  if (wifi.active === false) return "已配网 · 休眠"
  if (Number(wifi.reason)) return "已配网 · 连接异常"
  return "已配网 · 连接中…"
}

/** 生成一次配网失败的可操作提示；超时时带上最后一次设备状态。 */
function wifiFailure(wifi, options = {}) {
  const ssid = wifi && wifi.ssid ? `「${wifi.ssid}」` : ""
  const reason = wifi && Number(wifi.reason) || 0
  if (PASSWORD_REASONS.has(reason)) {
    return `连接${ssid || " Wi-Fi"}失败：密码错误或认证失败，请重新输入 Wi-Fi 密码。`
  }
  if (reason === 201) {
    return `连接${ssid || " Wi-Fi"}失败：找不到这个热点。请确认名称正确，并且它是 2.4GHz 网络。`
  }
  const label = wifiReasonLabel(reason)
  if (label) return `连接${ssid || " Wi-Fi"}失败：${label}。`
  if (options.timedOut) {
    return `连接${ssid || " Wi-Fi"}超时。请确认密码正确、热点为 2.4GHz，并让相框靠近路由器。`
  }
  return `连接${ssid || " Wi-Fi"}失败，请检查 Wi-Fi 名称和密码。`
}

function validationError(ssid, password) {
  if (!String(ssid || "").trim()) return "请输入 Wi-Fi 名称"
  if (password && (password.length < 8 || password.length > 63)) return "Wi-Fi 密码必须为空或 8–63 位"
  return ""
}

const STANDBY_META = {
  0: { short: "关闭", desc: "关闭 · 空闲 2 分钟深睡" },
  1: { short: "间歇(推荐)", desc: "间歇（推荐） · 低频广播浅睡" },
  2: { short: "持续", desc: "持续 · 高频广播不休眠" },
}

/** 统一解析固件返回的蓝牙待机档位，兼容旧版布尔值字段 standby。 */
function standbyMode(wifi) {
  if (!wifi) return null
  if (typeof wifi.standby_mode === "number" && Number.isFinite(wifi.standby_mode)) {
    return Math.min(2, Math.max(0, Math.trunc(wifi.standby_mode)))
  }
  if (typeof wifi.standby === "boolean") return wifi.standby ? 1 : 0
  return null
}

function standbyInfo(wifi) {
  const mode = standbyMode(wifi)
  if (mode === null) return { mode: null, short: "", desc: "" }
  return { mode, ...STANDBY_META[mode] }
}

function delay(ms) {
  return new Promise((resolve) => setTimeout(resolve, ms))
}

/**
 * 每秒读一次相框状态，直到连上或超时。
 * @param {import("./session").FrameSession} session
 * @param {(wifi: object) => void} onStatus
 * @param {{timeoutMs?: number, cancelled?: () => boolean}} [options]
 */
async function pollWifi(session, onStatus, options = {}) {
  const deadline = Date.now() + (options.timeoutMs || 25000)
  let lastReason = 0
  let failureHits = 0
  while (Date.now() < deadline) {
    await delay(1000)
    if (options.cancelled && options.cancelled()) return null
    const status = await session.wifiStatus(4000).catch(() => null)
    if (options.cancelled && options.cancelled()) return null
    if (status && onStatus) onStatus(status)
    if (status && status.connected) return status
    const reason = status && Number(status.reason) || 0
    if (TERMINAL_REASONS.has(reason)) {
      failureHits = reason === lastReason ? failureHits + 1 : 1
      lastReason = reason
      if (failureHits >= 2) return status
    } else {
      lastReason = 0
      failureHits = 0
    }
  }
  return null
}

module.exports = {
  wifiSummary,
  wifiBrief,
  wifiReasonLabel,
  wifiFailure,
  validationError,
  standbyMode,
  standbyInfo,
  pollWifi,
}
