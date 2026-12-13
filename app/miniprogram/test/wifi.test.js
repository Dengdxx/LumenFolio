const assert = require("node:assert/strict")
const { wifiSummary, wifiFailure, wifiReasonLabel, validationError, standbyMode, standbyInfo } = require("../miniprogram/frame/wifi")

assert.equal(wifiSummary({ connected: true, ssid: "smd", ip: "192.168.1.23" }), "smd · 192.168.1.23")
assert.equal(
  wifiSummary({ connected: false, configured: true, ssid: "smd", reason: 201 }),
  "smd · 找不到该 Wi-Fi（请确认名称并只使用 2.4GHz）",
)
assert.equal(wifiReasonLabel(15), "密码错误或握手超时")
assert.match(wifiFailure({ ssid: "smd", reason: 15 }), /密码错误/)
assert.match(wifiFailure({ ssid: "smd", reason: 201 }), /2\.4GHz/)
assert.match(wifiFailure({ ssid: "smd", reason: 0 }, { timedOut: true }), /超时/)
assert.equal(validationError("", ""), "请输入 Wi-Fi 名称")
assert.equal(validationError("smd", "1234567"), "Wi-Fi 密码必须为空或 8–63 位")
assert.equal(validationError("smd", ""), "")
assert.equal(validationError("smd", "88888888"), "")
assert.equal(standbyMode(null), null)
assert.equal(standbyMode({ standby: false }), 0)
assert.equal(standbyMode({ standby: true }), 1)
assert.equal(standbyMode({ standby: true, standby_mode: 2 }), 2)
assert.equal(standbyMode({ standby: false, standby_mode: 9 }), 2)
assert.equal(standbyInfo({ standby_mode: 1 }).short, "间歇(推荐)")
assert.equal(standbyInfo({ standby_mode: 2 }).short, "持续")
console.log("wifi ok")
