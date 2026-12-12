const assert = require("node:assert/strict")
const { FrameLink } = require("../miniprogram/frame/link")
const { isComplete } = require("../miniprogram/frame/http")

function installReadMock(packets, successDelay = 40) {
  let reads = 0
  let onValue = null
  global.wx = {
    onBLECharacteristicValueChange(callback) {
      onValue = callback
    },
    offBLECharacteristicValueChange() {},
    readBLECharacteristicValue({ characteristicId, success }) {
      const value = packets[reads++]
      assert.ok(value, "读取次数超过预置数据")
      setTimeout(() => onValue({ characteristicId, value: value.buffer }), 0)
      // 微信可能先送达值事件，稍后才调用本次读接口的 success。
      setTimeout(success, successDelay)
    },
  }
  return () => reads
}

function link() {
  const instance = new FrameLink("bluetooth", { deviceId: "frame", name: "LumenFolio" })
  instance.connected = true
  instance.writeId = "write"
  instance.readId = "read"
  return instance
}

async function completesByContentLength() {
  const response = Buffer.from("HTTP/1.1 200 OK\r\nContent-Length: 5\r\n\r\nhello")
  const packets = [
    new Uint8Array([1, ...response.subarray(0, response.length - 1)]),
    new Uint8Array([0]),
    new Uint8Array([1, ...response.subarray(response.length - 1)]),
  ]
  const reads = installReadMock(packets)
  const decoded = await link().readResponse(500)
  assert.equal(reads(), 3)
  assert.equal(decoded.status, 200)
  assert.equal(Buffer.from(decoded.body).toString(), "hello")
  console.log("link content-length ok")
}

async function eventBeforeSuccess() {
  const response = Buffer.from("HTTP/1.1 204 No Content\r\nContent-Length: 0\r\n\r\n")
  const reads = installReadMock([new Uint8Array([1, ...response])])
  const decoded = await link().readResponse(500)
  assert.equal(reads(), 1)
  assert.equal(decoded.status, 204)
  console.log("link event-before-success ok")
}

function chunkedComplete() {
  const response = Buffer.from(
    "HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n\r\n5\r\nhello\r\n0\r\n\r\n",
  )
  assert.equal(isComplete(response), true)
  assert.equal(isComplete(response.subarray(0, response.length - 1)), false)
  console.log("http chunked ok")
}

async function wifiUploadProgress() {
  global.wx = {
    uploadFile(options) {
      assert.equal(options.name, "frame")
      assert.match(options.url, /\/frame\/transfer\?source=sd/)
      assert.equal(options.header["X-Lumen-Frame-Bytes"], "960")
      let progress = null
      const task = {
        onProgressUpdate(callback) {
          progress = callback
        },
      }
      setTimeout(() => {
        progress({ totalBytesSent: 480, totalBytesExpectedToSend: 960 })
        options.success({ statusCode: 202, header: {}, data: "{\"id\":7}" })
      }, 0)
      return task
    },
  }
  const events = []
  const response = await new FrameLink("wifi", { host: "192.168.1.2" }).upload(
    "/frame/transfer",
    "frame.bin",
    {
      query: { source: "sd" },
      headers: { "X-Lumen-Frame-Bytes": "960" },
      expectedBytes: 960,
      onUpload: (sent, total) => events.push([sent, total]),
    },
  )
  assert.deepEqual(events, [[480, 960]])
  assert.equal(response.status, 202)
  assert.equal(Buffer.from(response.body).toString(), "{\"id\":7}")
  console.log("wifi upload progress ok")
}

async function main() {
  await completesByContentLength()
  await eventBeforeSuccess()
  chunkedComplete()
  await wifiUploadProgress()
}

main().then(() => console.log("link read ok"))
