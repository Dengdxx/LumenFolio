const assert = require("node:assert/strict")
const { FrameLink } = require("../miniprogram/frame/link")

const response = Buffer.from("HTTP/1.1 200 OK\r\nContent-Length: 0\r\n\r\n")
const packets = [new Uint8Array([1, ...response]), new Uint8Array([0]), new Uint8Array([2])]
let reads = 0
let onValue = null

global.wx = {
  onBLECharacteristicValueChange(callback) {
    onValue = callback
  },
  offBLECharacteristicValueChange() {},
  readBLECharacteristicValue({ characteristicId, success }) {
    const value = packets[reads++]
    assert.ok(value)
    setTimeout(() => onValue({ characteristicId, value: value.buffer }), 0)
    // 微信可能先送达值事件，稍后才调用本次读接口的 success。
    setTimeout(success, 40)
  },
}

async function main() {
  const link = new FrameLink("bluetooth", { deviceId: "frame", name: "LumenFolio" })
  link.connected = true
  link.writeId = "write"
  link.readId = "read"

  const decoded = await link.readResponse(500)
  assert.equal(reads, 3)
  assert.equal(decoded.status, 200)
}

main().then(() => console.log("link read ok"))
