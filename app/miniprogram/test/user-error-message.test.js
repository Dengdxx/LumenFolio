const assert = require("node:assert/strict")
const { userMessage } = require("../miniprogram/frame/errors")

function testLocationPermissionMessageHidesRawFields() {
  const message = userMessage({
    errMsg: "getFuzzyLocation:fail no permission, appId=wx16927295ab81a2c5",
  })
  assert.equal(message, "未获得定位权限，请到微信设置中允许位置权限；也可以直接输入城市名称。")
  assert.doesNotMatch(message, /getFuzzyLocation|appId|wx16927295/)

  const unauthorized = userMessage(
    "系统错误，错误码：-80424,error: [getFuzzyLocation] is not authorized [20261216 19:19:00] [2.02.2609250][win32-x64]",
  )
  assert.equal(
    unauthorized,
    "小程序尚未开通模糊定位接口权限，请在微信公众平台「开发管理 → 接口设置」中申请开通；也可以直接输入城市名称。",
  )
  assert.doesNotMatch(unauthorized, /-80424|getFuzzyLocation|win32-x64/)
}

function testKnownNetworkAndServiceErrorsMapToSpecificMessages() {
  assert.equal(
    userMessage({ errMsg: "request:fail url not in domain list" }),
    "城市查询服务域名未加入小程序合法域名，请联系维护者配置。",
  )
  assert.equal(
    userMessage({ errMsg: "request:fail timeout" }),
    "网络请求超时，请检查网络后重试。",
  )
  assert.equal(
    userMessage({ message: "getFuzzyLocation:fail timeout" }),
    "获取当前位置超时，请重试；也可以直接输入城市名称。",
  )
  assert.equal(
    userMessage({ message: "getFuzzyLocation:fail system permission denied" }),
    "手机未允许微信使用定位，请在系统设置中开启；也可以直接输入城市名称。",
  )
  assert.equal(
    userMessage({ message: "getFuzzyLocation:fail:ERROR_NOCELL&WIFI_LOCATIONSWITCHOFF" }),
    "手机定位服务未开启，请开启后重试；也可以直接输入城市名称。",
  )
  assert.equal(
    userMessage({ message: "request:fail SSL handshake failed" }),
    "网络连接证书校验失败，请检查网络后重试。",
  )
  assert.equal(
    userMessage({ message: "HTTP 429 too many requests" }),
    "请求过于频繁，请稍后再试。",
  )
}

function testJsonEnvelopeAndFallbackNeverLeakRawFields() {
  assert.equal(
    userMessage({ message: '{"code":"invalid_name","message":"文件名无效"}' }),
    "文件名无效。",
  )
  assert.equal(
    userMessage({ message: '{"error":"device busy"}' }),
    "相框正在处理其他任务，请稍后重试。",
  )
  assert.equal(
    userMessage({ errMsg: "wx._internal unexpectedfield=opaque" }, "读取相框数据失败，请稍后重试。"),
    "读取相框数据失败，请稍后重试。",
  )
  assert.equal(
    userMessage({ message: "getFuzzyLocation:fail something new" }, "不能获取当前位置，请手动输入城市。"),
    "不能获取当前位置，请手动输入城市。",
  )
  assert.equal(
    userMessage(new Error("相框 Wi-Fi 未响应，请检查局域网连接")),
    "相框 Wi-Fi 未响应，请检查局域网连接。",
  )
}

testLocationPermissionMessageHidesRawFields()
testKnownNetworkAndServiceErrorsMapToSpecificMessages()
testJsonEnvelopeAndFallbackNeverLeakRawFields()
console.log("user-error-message ok")
