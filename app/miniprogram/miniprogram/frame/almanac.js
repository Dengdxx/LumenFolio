/** 香港天文台公历与农历日期对照表，2025–2099 北京时间。
 * https://www.hko.gov.hk/tc/gts/time/calendar/text/files/T2026c.txt
 * 月码自 A 起，每月两个取值表示 29 或 30 天，闰月在正常月份之后偏移 12。
 * 节气按年依序记录每月两个公历日，A 表示 1 号。
 */
const months = "WBCFGILcNORTVWBCFGILMORTVWBDEHIKNOQTVWBDFGJaKNOQTVWBDEHILMPQSVXADEHJKNORSVWADF]HILNORSVWBCEHILNORTUXADEGJKNORTVmXADEGJKNORTUXBCFGILMORTUXBDEHIKdMORSVXBDEHIKNOQTUXBDEHILMPQSVWBDEHJaLMPQTUWBCFHILMPRSVWADEHILNORTUXAD[EHILMPRSVXADEGJKMPRSVXBCFGILMePQTVXBCFGILMORSVXBCFGJKNOQTUXBCFHIbKNOQTUXADFGJLMPQSVWBCFGJLMPRSVWADE^GJKNPQTVWBCEHIKNPQTVXADEGJKMPgRTVXADEGJKMPQTVXADFGILMORSVXADFGJKdMORSVWBDFGJKNOQTUXADFGJKNORSVWBCFG`ILNORTUWBCFGJKNORTVWBCEHIKNORTVWBDE]HIKNORTVWBDEGJKMPQTVWBDEHILMePQTUXBDEHILMORSVWBDEHJKNOQTUXADEHJaLMPQTUXADEHILNORSVWBCFGILNORTUXADEH_ILMPRTUXADEHIKNORTUXBCFGJKMPgRSVXBCFGJKMPQTUXBCFHILMORSVWBCFHILcNORSVWBCFGJLMPQTUXADEHILMPRSVWBCFG_JKNPRSVWBCFGILMPRSVXADEHIKNORSVXBCF]HIKNOQTVXADFGJKMPQSVXADFHIKNePQSVXADFGJKNORSVWBCFGJLMPQTUXADEGJbKNPQTUXADEGJKNPQTVWBCFGILMPQTVXADEH_ILMORTVWBDEHIKMPQTVWBDFGJKMPgQTVWBDEHILMPQSVWBDEHJKNORSVWADFGJKdNORSVWADEHILNORTUXADEGJKNORTVWBCFG_JKMPRTUXBCFGIKNORTUXBDEHIKMPQTUXBD[FHIKNOQTU"
const terms = "ETCRETDTEUEUGVGWGWHWGVGUETDRETETEUEUGWGWGWHWGVGVETDSFUETFUFUGWHWHWHWGVGVFTDSETDSETEUFVGVGVHWGVFUETCRETDTEUEUGVGWGWHWGVGUETDRETETEUEUGWGWGWHWGVGVETDSFUETFUFUGWHWHWHWGVGVFTDSETDSETEUFVGVGVHWGVFUETCRETDTEUEUGVGWGWHWGVGUETDRETETEUEUGWGWGWHWGVGVETDSFUETEUFUGWGWHWHWGVGVFTDSETDSETEUFVGVGVHWGVFUETCRETDTEUEUGVGWGWHWGVGUETDRETETEUEUGWGWGWHWGVGVETDSFUETEUFUGWGWHWHWGVGVFTDSETDSETEUFVGVGVHWGVFUETCRETDTETEUGVGWGVHWGVGUETDRETDTEUEUGWGWGWHWGVGVETDSFUETEUFUGWGWHWHWGVGVFTDSETDSETEUFVGVGVGWGVFUETCRETDSETEUGVGWGVHWGVGUETDRETDTEUEUGVGWGWHWGVGVETDSFUETEUFUGWGWHWHWGVGVFTDSETDSETETFVGVGVGWGUFUESCRETDSETEUFVGVGVHWGVGUETCRETDTEUEUGVGWGWHWGVGVETDSETETEUFUGWGWGWHWGVGVETDSETDSETETFVGVGVGWGUFUESCRETDSETEUFVGVGVHWGVGUETCRETDTEUEUGVGWGWHWGVGVETDSETETEUEUGWGWGWHWGVGVETDSETDSETETFVGVGVGWGUFUESCRETDSETEUFVGVGVHWGVFUETCRETDTEUEUGVGWGWHWGVGUETDSETETEUEUGWGWGWHWGVGVETDSETDSETETFVGVGVGVFUFUESCRETDSETEUFVGVGVHWGVFUETCRETDTEUEUGVGWGWHWGVGUETDRETETEUEUGWGWGWHWGVGVETDSETDSETETFVGVGVGVFUFUESCRETDSETEUFVGVGVHWGVFUETCRETDTEUEUGVGWGWHWGVGUETDRETETEUEUGWGWGWHWGVGVETDSETDSDTETFVFVGVGVFUFUESCRETDSETEUFVGVGVHWGVFUETCRETDTETEUGVGWGVHWGVGUETDRETETEUEUGWGWGWHWGVGVETDSETDSDTETFVFVGVGVFUFUESCRETDSETEUFVGVGVGWGVFUETCRETDTETEUGVGWGVHWGVGUETDRETDTEUEUGVGWGWHWGVGVETDSETDSDTETFVFVGVGVFUFUESCRETDSETEUFVGVGVGWGVFUETCRETDSETEUFVGWGVHWGVGUETDRETDTEUEUGVGWGWHWGVGVETDSETDSDTETFVFVGVGVFUFUESCRETDSETETFVGVGVGWGUFUETCRETDSETEUFVGVGVHWGVGUETCRETDTEUEUGVGWGWHWGVGVETDSDSDSDTETFVFVFVGVFUFUDSCRETDSETETFVGVGVGWGUFUESCRETDSETEUFVGVGVHWGVGUETCRETDTEUEUGVGWGWHWGVGVETDSDSDSDTDTFVFVFVGVFUFUDSCRETDSETETFVGVGVGWGUFUESCRETDSETEUFVGVGVHWGVFUETCRETDTEUEUGVGWGWHWGVGUETDSDSDSDTDTFVFVFVGVFUFUDSCRETDSETETFVGVGVGVFUFUESCRETDSETEUFVGVGVHWGVFUETCRETDTEUEUGVGWGWHWGVGUETDRDSDSDTDTFVFVFVGVFUFUDSCRETDSETETFVFVGVGVFUFUESCRETDSETEUFVGVGVHWGVFUETCRETDTEUEUGVGWGWHWGVGU"
const first = -1

const DAY = 86400000
const BASE_DAY = 20089 // 2025-01-01 Unix 日序
const END_DAY = 47482  // 2100-01-01 Unix 日序（不含）

const LUNAR_DAYS = [
  "初一", "初二", "初三", "初四", "初五", "初六", "初七", "初八", "初九", "初十",
  "十一", "十二", "十三", "十四", "十五", "十六", "十七", "十八", "十九", "二十",
  "廿一", "廿二", "廿三", "廿四", "廿五", "廿六", "廿七", "廿八", "廿九", "三十",
]
const LUNAR_MONTHS = ["正月", "二月", "三月", "四月", "五月", "六月", "七月", "八月", "九月", "十月", "冬月", "腊月"]
const LEAP_MONTHS = LUNAR_MONTHS.map((name) => `闰${name}`)
const SOLAR_TERMS = [
  "小寒", "大寒", "立春", "雨水", "惊蛰", "春分", "清明", "谷雨",
  "立夏", "小满", "芒种", "夏至", "小暑", "大暑", "立秋", "处暑",
  "白露", "秋分", "寒露", "霜降", "立冬", "小雪", "大雪", "冬至",
]
const FESTIVALS = ["除夕", "春节", "元宵", "端午", "七夕", "中秋", "重阳", "腊八", "元旦", "劳动节", "国庆"]
const WEEKDAYS = ["星期一", "星期二", "星期三", "星期四", "星期五", "星期六", "星期日"]
const ZODIAC_YEARS = ["鼠年", "牛年", "虎年", "兔年", "龙年", "蛇年", "马年", "羊年", "猴年", "鸡年", "狗年", "猪年"]
const MONTHLY_QUOTES = [
  "新年伊始，万事顺遂，平安喜乐",
  "立春渐暖，微风和煦，万象更新",
  "春意正浓，不负花期，向阳而行",
  "人间四月，草长莺飞，清风自来",
  "初夏微澜，繁花似锦，自在从容",
  "蝉鸣渐起，晴日朗朗，热忱不减",
  "盛夏清欢，绿树成荫，心静自然",
  "立秋风起，暑退凉生，硕果可期",
  "金秋清爽，云淡风轻，顺心遂意",
  "桂香满院，岁物丰成，诸事皆安",
  "初冬晴暖，落叶知秋，顺问冬安",
  "岁暮清欢，常怀暖意，静待春归",
]

// 与固件 LFW2 点阵图集严格一一对应的 112 枚词条（0..111）
const ATLAS_LABELS = [
  ...LUNAR_DAYS,
  ...LUNAR_MONTHS,
  ...LEAP_MONTHS,
  ...SOLAR_TERMS,
  ...FESTIVALS,
  ...WEEKDAYS,
  ...ZODIAC_YEARS,
  "农历",
  "今日",
  "明天",
  "天后",
]

const MONTH_SPANS = (() => {
  const spans = []
  let day = BASE_DAY + first
  let lunarYear = 2024
  for (let i = 0; i < months.length; i++) {
    const code = months.charCodeAt(i) - 65
    const length = 29 + (code % 2)
    const encodedMonth = Math.floor(code / 2) + 1
    const leap = encodedMonth > 12
    const month = leap ? encodedMonth - 12 : encodedMonth
    if (!leap && month === 1) lunarYear += 1
    spans.push({ start: day, length, month, leap, lunarYear })
    day += length
  }
  return spans
})()

const TERM_ENTRIES = []
const TERM_BY_DAY = new Map()
for (let year = 2025; year <= 2099; year++) {
  const offset = (year - 2025) * 24
  for (let term = 0; term < 24; term++) {
    const gMonth = Math.floor(term / 2)
    const gDay = terms.charCodeAt(offset + term) - 64
    const day = Date.UTC(year, gMonth, gDay) / DAY
    TERM_ENTRIES.push({ day, index: term })
    TERM_BY_DAY.set(day, term)
  }
}

function findMonthSpan(unixDay) {
  let lo = 0
  let hi = MONTH_SPANS.length - 1
  while (lo <= hi) {
    const mid = (lo + hi) >> 1
    const span = MONTH_SPANS[mid]
    if (unixDay < span.start) hi = mid - 1
    else if (unixDay >= span.start + span.length) lo = mid + 1
    else return span
  }
  return null
}

function findNextTerm(unixDay) {
  let lo = 0
  let hi = TERM_ENTRIES.length
  while (lo < hi) {
    const mid = (lo + hi) >> 1
    if (TERM_ENTRIES[mid].day < unixDay) lo = mid + 1
    else hi = mid
  }
  if (lo >= TERM_ENTRIES.length) return { index: -1, days: -1 }
  return { index: TERM_ENTRIES[lo].index, days: TERM_ENTRIES[lo].day - unixDay }
}

function festivalFor(gMonth, gDay, lunarMonth, leap, lunarDay, monthLength) {
  if (!leap) {
    if (lunarMonth === 12 && lunarDay === monthLength) return 0 // 除夕
    if (lunarMonth === 1 && lunarDay === 1) return 1            // 春节
    if (lunarMonth === 1 && lunarDay === 15) return 2           // 元宵
    if (lunarMonth === 5 && lunarDay === 5) return 3            // 端午
    if (lunarMonth === 7 && lunarDay === 7) return 4            // 七夕
    if (lunarMonth === 8 && lunarDay === 15) return 5           // 中秋
    if (lunarMonth === 9 && lunarDay === 9) return 6            // 重阳
    if (lunarMonth === 12 && lunarDay === 8) return 7           // 腊八
  }
  if (gMonth === 0 && gDay === 1) return 8                      // 元旦
  if (gMonth === 4 && gDay === 1) return 9                      // 劳动节
  if (gMonth === 9 && gDay === 1) return 10                     // 国庆
  return -1
}

function lookup(unixDay) {
  const date = new Date(unixDay * DAY)
  const gYear = date.getUTCFullYear()
  const gMonth = date.getUTCMonth()
  const gDay = date.getUTCDate()
  const weekdayIndex = (date.getUTCDay() + 6) % 7
  const weekdayName = WEEKDAYS[weekdayIndex]

  if (unixDay < BASE_DAY || unixDay >= END_DAY) {
    return {
      valid: false, unixDay, gregorianYear: gYear, gregorianMonth: gMonth + 1, gregorianDay: gDay,
      weekdayIndex, weekdayName, cellText: "", cellKind: "none", cellLabelIndex: 255,
    }
  }

  const span = findMonthSpan(unixDay)
  const lunarDay = unixDay - span.start + 1
  const lunarMonth = span.month
  const leap = span.leap
  const monthIndex = (leap ? 12 : 0) + (lunarMonth - 1)
  const monthName = leap ? LEAP_MONTHS[lunarMonth - 1] : LUNAR_MONTHS[lunarMonth - 1]
  const dayName = LUNAR_DAYS[lunarDay - 1]
  const zodiacIndex = ((span.lunarYear - 4) % 12 + 12) % 12
  const zodiacName = ZODIAC_YEARS[zodiacIndex]
  const termIndex = TERM_BY_DAY.has(unixDay) ? TERM_BY_DAY.get(unixDay) : -1
  const termName = termIndex >= 0 ? SOLAR_TERMS[termIndex] : ""
  const festivalIndex = festivalFor(gMonth, gDay, lunarMonth, leap, lunarDay, span.length)
  const festivalName = festivalIndex >= 0 ? FESTIVALS[festivalIndex] : ""
  const next = findNextTerm(unixDay)

  let cellKind = "day"
  let cellText = dayName
  let cellLabelIndex = lunarDay - 1
  if (festivalIndex >= 0) {
    cellKind = "festival"
    cellText = festivalName
    cellLabelIndex = 78 + festivalIndex
  } else if (termIndex >= 0) {
    cellKind = "term"
    cellText = termName
    cellLabelIndex = 54 + termIndex
  } else if (lunarDay === 1) {
    cellKind = "month"
    cellText = monthName
    cellLabelIndex = 30 + monthIndex
  }

  const termHint = next.index < 0
    ? ""
    : next.days === 0
      ? `今日${SOLAR_TERMS[next.index]}`
      : next.days === 1
        ? `明天${SOLAR_TERMS[next.index]}`
        : `${next.days}天后${SOLAR_TERMS[next.index]}`

  return {
    valid: true,
    unixDay,
    gregorianYear: gYear,
    gregorianMonth: gMonth + 1,
    gregorianDay: gDay,
    weekdayIndex,
    weekdayName,
    lunarYear: span.lunarYear,
    zodiacIndex,
    zodiacName,
    lunarMonth,
    monthIndex,
    leap,
    lunarDay,
    monthLength: span.length,
    monthName,
    dayName,
    termIndex,
    termName,
    festivalIndex,
    festivalName,
    cellKind,
    cellText,
    cellLabelIndex,
    nextTermIndex: next.index,
    nextTermName: next.index >= 0 ? SOLAR_TERMS[next.index] : "",
    nextTermDays: next.days,
    summary: termHint
      ? `${zodiacName} · 农历${monthName}${dayName} · ${weekdayName} · ${termHint}`
      : `${zodiacName} · 农历${monthName}${dayName} · ${weekdayName}`,
  }
}

module.exports = {
  BASE_DAY,
  END_DAY,
  ATLAS_LABELS,
  MONTHLY_QUOTES,
  lookup,
}
