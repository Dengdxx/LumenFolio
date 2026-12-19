const assert = require("node:assert/strict")
const { wifiSummary, wifiBrief, wifiFailure, wifiReasonLabel, validationError, standbyMode, standbyInfo, usbDiskMode, usbDiskInfo } = require("../miniprogram/frame/wifi")

assert.equal(
  wifiSummary({ connected: true, configured: true, ssid: "smd", ip: "192.168.1.23" }),
  "已配网 · 已连接到 smd · IP 192.168.1.23",
)
assert.equal(wifiSummary({ configured: false, active: false }), "未配网")
assert.equal(wifiSummary({ configured: true, active: false }), "已配网 · 休眠")
assert.equal(
  wifiSummary({ connected: false, configured: true, active: true, ssid: "smd", reason: 201 }),
  "已配网 · 找不到该 Wi-Fi（请确认名称并只使用 2.4GHz）",
)
assert.equal(wifiSummary({ connected: false, configured: true, active: true }), "已配网 · 正在连接…")
assert.equal(wifiBrief({ connected: true, configured: true, ssid: "smd", ip: "192.168.1.23" }), "已配网 · 已连接")
assert.equal(wifiBrief({ configured: false, active: false }), "未配网")
assert.equal(wifiBrief({ configured: true, active: false }), "已配网 · 休眠")
assert.equal(wifiBrief({ configured: true, active: true, reason: 201 }), "已配网 · 连接异常")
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
assert.equal(usbDiskMode(null), null)
assert.equal(usbDiskMode({ usb_disk: false }), 0)
assert.equal(usbDiskMode({ usb_disk: true }), 1)
assert.equal(usbDiskMode({ usb_disk: 0 }), 0)
assert.equal(usbDiskMode({ usb_disk: 1 }), 1)
assert.equal(usbDiskMode({}), null)
assert.equal(usbDiskInfo({ usb_disk: false, usb_state: "disabled" }).desc, "仅供电与正常运行")
assert.equal(usbDiskInfo({ usb_disk: true, usb_state: "connected" }).stateLabel, "已连接")
assert.match(usbDiskInfo({ usb_disk: true, usb_state: "ejecting" }).message, /安全弹出/)
assert.match(usbDiskInfo({ usb_disk: true, usb_state: "error", usb_error: "no_card" }).error, /SD 卡/)
console.log("wifi ok")

const { FrameSession } = require("../miniprogram/frame/session")
const { test } = require("node:test")
test("unconfigured firmware fallback is not a saved network", async () => {
  const status = { configured: false, connected: false, ssid: "fallback" }
  const session = new FrameSession({
    kind: "bluetooth",
    async request() {
      const body = Uint8Array.from(Buffer.from(JSON.stringify(status))).buffer
      return { status: 200, body }
    },
  })
  assert.equal((await session.wifiStatus()).ssid, "")
  status.configured = true
  assert.equal((await session.wifiStatus()).ssid, "fallback")
})
