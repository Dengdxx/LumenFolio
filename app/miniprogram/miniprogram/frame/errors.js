const DEFAULT_FALLBACK = "操作失败，请稍后重试。"

const RULES = [
  [/storage limit|quota|ENOSPC|no space left/i,
    "微信本地文件空间不足，请清理缓存后重试。"],
  [/requirePrivacyAuthorize:fail|privacy.*(?:deny|denied|fail)/i,
    "需要同意隐私保护指引才能获取当前位置；也可以直接输入城市名称。"],
  [/-80424|getFuzzyLocation.*not authorized/i,
    "小程序尚未开通模糊定位接口权限，请在微信公众平台「开发管理 → 接口设置」中申请开通；也可以直接输入城市名称。"],
  [/getFuzzyLocation.*(?:no permission|auth deny|auth denied)|scope\.userFuzzyLocation/i,
    "未获得定位权限，请到微信设置中允许位置权限；也可以直接输入城市名称。"],
  [/getFuzzyLocation.*(?:system permission denied|permission denied)/i,
    "手机未允许微信使用定位，请在系统设置中开启；也可以直接输入城市名称。"],
  [/getFuzzyLocation.*(?:LOCATIONSWITCHOFF|location.*disabled|service.*disabled)/i,
    "手机定位服务未开启，请开启后重试；也可以直接输入城市名称。"],
  [/getFuzzyLocation.*(?:timeout|timed out)/i,
    "获取当前位置超时，请重试；也可以直接输入城市名称。"],
  [/getFuzzyLocation.*(?:not support|unsupported)|当前微信版本不支持模糊定位/i,
    "当前微信版本不支持模糊定位，请直接输入城市名称。"],
  [/url not in domain list|合法域名/i,
    "城市查询服务域名未加入小程序合法域名，请联系维护者配置。"],
  [/ssl|certificate|handshake/i,
    "网络连接证书校验失败，请检查网络后重试。"],
  [/request:fail.*(?:timeout|timed out)|timeout|timed out/i,
    "网络请求超时，请检查网络后重试。"],
  [/request:fail|ERR_NAME_NOT_RESOLVED|ERR_CONNECTION|ERR_INTERNET_DISCONNECTED|network error/i,
    "网络连接失败，请检查网络后重试。"],
  [/device busy|already resetting|busy/i,
    "相框正在处理其他任务，请稍后重试。"],
  [/\b429\b|too many requests/i,
    "请求过于频繁，请稍后再试。"],
  [/\b(?:401|403)\b|unauthorized|forbidden/i,
    "服务认证失败，请检查配置后重试。"],
  [/\b5\d\d\b|internal server error|service unavailable|bad gateway/i,
    "服务暂时不可用，请稍后重试。"],
  [/蓝牙.*(?:断开|中断)|not connected to device/i,
    "蓝牙连接已断开，请重新连接相框。"],
  [/sd.?unmounted|SD 卡未挂载|sd card.*not mounted/i,
    "SD 卡未挂载，请装入 SD 卡后重试。"],
]

const TECHNICAL_TEXT = /(?:errMsg|errCode|appId=|:fail\b|\b(?:TypeError|ReferenceError|SyntaxError|Error):|is not defined|undefined|null|\[object|stack|FunctionName|callFunction|request:fail|ENOENT|Unexpected token|invalid json|statusCode|HTTP\s*\d{3}|url not in domain list)/i

function rawText(error) {
  if (typeof error === "string") return error.trim()
  if (!error || typeof error !== "object") return ""
  for (const key of ["errMsg", "message", "error", "detail"]) {
    if (typeof error[key] === "string" && error[key].trim()) return error[key].trim()
  }
  return ""
}

function envelopeMessage(text) {
  if (!text || (text[0] !== "{" && text[0] !== "[")) return ""
  try {
    const value = JSON.parse(text)
    if (!value || typeof value !== "object" || Array.isArray(value)) return ""
    for (const key of ["message", "error", "detail", "reason"]) {
      if (typeof value[key] === "string" && value[key].trim()) return value[key].trim()
    }
  } catch (_) {
    return ""
  }
  return ""
}

function sentence(text) {
  const value = String(text || "").trim()
  if (!value) return ""
  return /[。！？.!?]$/.test(value) ? value : `${value}。`
}

/**
 * 把微信、网络或服务端原始字段转换为用户能理解的提示。
 * 已知错误给出对应原因，未知技术字段一律退回当前操作的说明。
 */
function userMessage(error, fallback = DEFAULT_FALLBACK) {
  const raw = rawText(error)
  const nested = envelopeMessage(raw)
  const candidates = [raw, nested].filter(Boolean)
  for (const text of candidates) {
    for (const [pattern, message] of RULES) {
      if (pattern.test(text)) return message
    }
  }
  const candidate = nested || raw
  if (candidate && /[\u3400-\u9fff]/.test(candidate) && !TECHNICAL_TEXT.test(candidate)) {
    return sentence(candidate)
  }
  return sentence(fallback || DEFAULT_FALLBACK)
}

module.exports = {
  userMessage,
}
