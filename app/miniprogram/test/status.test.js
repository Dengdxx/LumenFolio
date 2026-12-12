const assert = require("node:assert/strict")
const { formatBattery, formatEnvironment, formatStatus } = require("../miniprogram/frame/protocol")

assert.equal(formatBattery({ battery_percent: 93, charge: "charging" }), "电量 93% · 充电中")
assert.equal(formatEnvironment({ temperature_c: 28.3, humidity_pct: 19 }), "28.3°C · 湿度 19%")
assert.equal(
  formatStatus({ battery_percent: 93, charge: "charging", temperature_c: 28.3, humidity_pct: 19 }),
  "电量 93% · 充电中 · 28.3°C · 湿度 19%",
)
console.log("status ok")
