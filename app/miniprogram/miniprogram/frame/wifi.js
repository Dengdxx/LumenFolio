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

const USB_DISK_META = {
  0: { short: "仅供电", desc: "仅供电与正常运行" },
  1: { short: "移动磁盘", desc: "连接电脑作为移动磁盘" },
}

const USB_STATE_META = {
  disabled: { label: "仅供电", message: "" },
  idle: { label: "待连接", message: "已开启移动磁盘模式；接入电脑后先确认 USB 握手，再暂停相框。" },
  ejected: { label: "已弹出", message: "已安全弹出，相框已恢复运行。重新插线或切换模式可再次连接。" },
  waiting_host: { label: "等待电脑", message: "正在等待电脑完成 USB 握手；充电器接入不会暂停相框。" },
  waiting_idle: { label: "等待空闲", message: "已识别电脑，正在等待相框完成当前任务后交接 SD 卡。" },
  connected: { label: "已连接", message: "电脑已连接，可像 U 盘一样管理 SD 卡。完成后请在电脑上安全弹出。" },
  ejecting: { label: "请安全弹出", message: "设置已关闭，请先在电脑上安全弹出磁盘；弹出后相框会自动恢复轮播。" },
  error: { label: "连接异常", message: "USB 磁盘连接异常，请拔线重试或关闭后重新开启。" },
}

function usbDiskMode(wifi) {
  if (!wifi) return null
  if (wifi.usb_disk === true || wifi.usb_disk === 1) return 1
  if (wifi.usb_disk === false || wifi.usb_disk === 0) return 0
  return null
}

function usbDiskError(code) {
  switch (code) {
    case "no_card": return "相框里没有可用的 SD 卡。"
    case "sd_not_mounted": return "SD 卡尚未挂载，请稍后重试。"
    case "sd_unmount": return "无法安全卸载 SD 卡，请确认没有正在进行的任务。"
    case "sd_host_init":
    case "sd_slot_init":
    case "sd_card_init":
    case "sd_geometry":
      return "SD 卡初始化失败，请检查卡是否插好。"
    case "sd_remount": return "SD 卡恢复失败，请检查卡片并重启相框。"
    case "io_error": return "USB 读写中断，请重新连接电脑。"
    case "usb_phy":
    case "usb_init":
      return "USB 设备启动失败，请拔线后重试。"
    case "serial_busy": return "串口控制台正忙，请稍后重试。"
    default: return code ? "USB 磁盘连接异常，请重试。" : ""
  }
}

function usbDiskInfo(wifi) {
  const mode = usbDiskMode(wifi)
  if (mode === null) {
    return { mode: null, short: "", desc: "", state: "", stateLabel: "", message: "", error: "" }
  }
  const state = wifi && typeof wifi.usb_state === "string" ? wifi.usb_state : ""
  const meta = USB_STATE_META[state] || { label: "", message: "" }
  return {
    mode,
    ...USB_DISK_META[mode],
    state,
    stateLabel: meta.label,
    message: meta.message,
    error: usbDiskError(wifi && wifi.usb_error),
  }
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
  usbDiskMode,
  usbDiskInfo,
  pollWifi,
}
