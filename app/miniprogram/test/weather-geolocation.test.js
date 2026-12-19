const assert = require("node:assert/strict")
const fs = require("node:fs")
const path = require("node:path")

const locationPath = require.resolve("../miniprogram/frame/location")
const weatherPath = require.resolve("../miniprogram/frame/weather")
const citiesPath = require.resolve("../miniprogram/frame/china-cities")
const boundaryPath = require.resolve("../miniprogram/frame/china-boundary")
const sessionPath = require.resolve("../miniprogram/frame/session")

function loadLocationModule(wxMock) {
  global.wx = wxMock
  delete require.cache[locationPath]
  return require(locationPath)
}

function loadWeatherModule(responder) {
  const calls = []
  global.wx = {
    request(options) {
      calls.push(options)
      if (!responder) throw new Error("城市索引查询不应发出网络请求")
      const result = typeof responder === "function" ? responder(options) : responder
      if (result && result.fail) options.fail(result.fail)
      else options.success(result)
    },
  }
  delete require.cache[weatherPath]
  delete require.cache[citiesPath]
  delete require.cache[boundaryPath]
  return { weather: require(weatherPath), calls }
}

async function testFuzzyLocationAfterPrivacy() {
  const calls = []
  const wxMock = {
    requirePrivacyAuthorize({ success }) {
      calls.push("privacy")
      success()
    },
    getFuzzyLocation(options) {
      calls.push("fuzzy")
      assert.equal(options.type, "wgs84")
      assert.equal("isHighAccuracy" in options, false)
      options.success({ latitude: 31.2345, longitude: 121.4745 })
    },
    getLocation() {
      calls.push("precise")
    },
  }
  const location = loadLocationModule(wxMock)
  assert.deepEqual(await location.requestLocationOnce(), { latitude: 31.23, longitude: 121.47 })
  assert.deepEqual(calls, ["privacy", "fuzzy"])
  wxMock.requirePrivacyAuthorize = ({ fail }) => fail({ errMsg: "requirePrivacyAuthorize:fail" })
  await assert.rejects(location.requestLocationOnce(), /隐私/)
  assert.deepEqual(calls, ["privacy", "fuzzy"])
  delete wxMock.requirePrivacyAuthorize
  wxMock.getFuzzyLocation = ({ success }) => success({ latitude: NaN, longitude: 121 })
  await assert.rejects(location.requestLocationOnce(), /定位结果无效/)
  delete wxMock.getFuzzyLocation
  await assert.rejects(location.requestLocationOnce(), /不支持模糊定位/)
}

async function testPlaceLabelPreservesChineseNamesWithoutDuplicates() {
  const location = loadLocationModule({})
  assert.equal(location.placeLabel({ province: "北京市", city: "北京", name: "东城区" }),
    "北京市 · 东城区")
  assert.equal(location.placeLabel({ province: "上海市", city: "上海市", name: "黄浦区" }),
    "上海市 · 黄浦区")
  assert.equal(location.placeLabel({ province: "江苏省", city: "苏州市", name: "姑苏区" }),
    "江苏省 · 苏州市 · 姑苏区")
  assert.equal(location.placeLabel({ province: "", city: "苏州市", name: "姑苏区" }),
    "苏州市 · 姑苏区")
  assert.equal(location.placeLabel(null), "")
}

async function testAppJsonDeclaresFuzzyLocation() {
  const appJson = JSON.parse(fs.readFileSync(
    path.resolve(__dirname, "../miniprogram/app.json"),
    "utf8",
  ))
  assert.deepEqual(appJson.requiredPrivateInfos, ["getFuzzyLocation"])
  assert.match(appJson.permission["scope.userFuzzyLocation"].desc, /天气/)
  assert.ok(appJson.permission["scope.userLocation"], "保留原有蓝牙发现权限配置")
}

async function testCityIndexLoadsOnlyWhenSearchRuns() {
  global.wx = {
    request() {
      throw new Error("城市索引查询不应发出网络请求")
    },
  }
  delete require.cache[weatherPath]
  delete require.cache[citiesPath]
  delete require.cache[boundaryPath]
  const weather = require(weatherPath)
  assert.equal(require.cache[citiesPath], undefined)
  assert.equal(require.cache[boundaryPath], undefined)
  const results = await weather.searchCity("松江")
  assert.ok(require.cache[citiesPath], "首次搜索时才加载城市索引")
  assert.equal(require.cache[boundaryPath], undefined, "搜索不需要加载国界数据")
  assert.equal(results[0].province, "上海市")
}

async function testLocalCitySearchFindsShanghaiSongjiangWithoutNetwork() {
  const { weather, calls } = loadWeatherModule()
  for (const query of [" 松江 ", "松江区", "上海松江", "上海市松江区", "Songjiang"]) {
    const results = await weather.searchCity(query)
    assert.deepEqual(results[0], {
      province: "上海市", city: "上海市", name: "松江",
      latitude: 31.0305, longitude: 121.2235,
    }, `应优先匹配上海松江：${query}`)
  }
  assert.equal(calls.length, 0)

  const xian = await weather.searchCity("西安")
  assert.equal(xian[0].province, "陕西省")
  assert.equal(xian[0].city, "西安市")
  assert.equal(xian[0].name, "西安")

  const chaoyang = await weather.searchCity("朝阳")
  assert.equal(chaoyang[0].province, "北京市")
  assert.equal(chaoyang[0].name, "朝阳")

  assert.deepEqual(await weather.searchCity("东京"), [])
  assert.deepEqual(await weather.searchCity("不存在市"), [])
  assert.equal(calls.length, 0)
}

async function testLocalCitySearchValidatesInput() {
  const { weather, calls } = loadWeatherModule()
  await assert.rejects(() => weather.searchCity("   "), /请输入城市名称/)
  await assert.rejects(() => weather.searchCity("松\u0000江"), /包含无效字符/)
  await assert.rejects(() => weather.searchCity("苏州".repeat(40)), /城市名称过长/)
  assert.equal(calls.length, 0)
}

async function testLocalCoordinateLookupUsesNearestChineseCityWithoutNetwork() {
  const { weather, calls } = loadWeatherModule()
  assert.equal(require.cache[boundaryPath], undefined)
  const place = await weather.lookupPlace(31.2304, 121.4737)
  assert.deepEqual(place, {
    province: "上海市", city: "上海市", name: "上海",
    latitude: 31.23, longitude: 121.47,
  })
  assert.ok(require.cache[boundaryPath], "首次坐标反查时才加载国界数据")
  const songjiang = await weather.lookupPlace(31.0344, 121.2232)
  assert.equal(songjiang.province, "上海市")
  assert.equal(songjiang.city, "上海市")
  assert.equal(songjiang.name, "松江")
  assert.equal((await weather.lookupPlace(39.9042, 116.4074)).city, "北京市")
  assert.equal((await weather.lookupPlace(43.8256, 87.6168)).city, "乌鲁木齐市")
  assert.equal((await weather.lookupPlace(22.3193, 114.1694)).province, "香港特别行政区")
  assert.equal((await weather.lookupPlace(25.033, 121.5654)).province, "台湾省")
  assert.equal(calls.length, 0)

  await assert.rejects(() => weather.lookupPlace(91, 121), /定位结果无效/)
  await assert.rejects(() => weather.lookupPlace(35.68, 139.69), /不在中国境内/)
  await assert.rejects(() => weather.lookupPlace(37.566, 126.978), /不在中国境内/)
  await assert.rejects(() => weather.lookupPlace(43.1155, 131.8855), /不在中国境内/)
  await assert.rejects(() => weather.lookupPlace(50.29, 127.54), /不在中国境内/)
  await assert.rejects(() => weather.lookupPlace(1.3521, 103.8198), /不在中国境内/)
  assert.equal(calls.length, 0)
}

async function testSessionDelegatesCityQueriesToLocalIndex() {
  const { calls } = loadWeatherModule()
  global.wx.getStorageSync = () => ""
  global.wx.setStorageSync = () => {}
  delete require.cache[sessionPath]
  const { FrameSession } = require(sessionPath)
  const session = new FrameSession({
    kind: "wifi",
    host: "192.168.1.20",
    port: 8080,
    name: "192.168.1.20",
    async request() {
      throw new Error("城市查询不应经过相框链路")
    },
    async close() {},
  })
  const place = await session.lookupWeatherPlace(31.23, 121.47)
  assert.equal(place.city, "上海市")
  const results = await session.searchWeatherCity("松江")
  assert.equal(results[0].province, "上海市")
  assert.equal(results[0].city, "上海市")
  assert.equal(results[0].name, "松江")
  assert.equal(calls.length, 0)
}

Promise.resolve()
  .then(testFuzzyLocationAfterPrivacy)
  .then(testPlaceLabelPreservesChineseNamesWithoutDuplicates)
  .then(testAppJsonDeclaresFuzzyLocation)
  .then(testCityIndexLoadsOnlyWhenSearchRuns)
  .then(testLocalCitySearchFindsShanghaiSongjiangWithoutNetwork)
  .then(testLocalCitySearchValidatesInput)
  .then(testLocalCoordinateLookupUsesNearestChineseCityWithoutNetwork)
  .then(testSessionDelegatesCityQueriesToLocalIndex)
  .then(() => console.log("weather-geolocation ok"))
  .catch((error) => {
    console.error(error)
    process.exitCode = 1
  })
