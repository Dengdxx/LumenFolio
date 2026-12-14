const assert = require("node:assert/strict")
const { durationLabel, validateCustomMinutes } = require("../miniprogram/frame/duration")

assert.equal(durationLabel(0), "跟随默认")
assert.equal(durationLabel(5), "5 分钟")
assert.equal(durationLabel(60), "1 小时")

assert.equal(validateCustomMinutes("5"), 5)
assert.equal(validateCustomMinutes(" 15 "), 15)
assert.equal(validateCustomMinutes("1440"), 1440)
assert.equal(validateCustomMinutes("0"), 0)
assert.equal(validateCustomMinutes("3"), 0)
assert.equal(validateCustomMinutes("17"), 0)
assert.equal(validateCustomMinutes("1445"), 0)
assert.equal(validateCustomMinutes("15.5"), 0)

console.log("duration ok")
