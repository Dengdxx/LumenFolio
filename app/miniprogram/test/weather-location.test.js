const assert = require("node:assert/strict")
const fs = require("node:fs")
const path = require("node:path")

const current = { session: null }
let pageDefinition = null

function deferred() {
  let resolve
  let reject
  const promise = new Promise((res, rej) => {
    resolve = res
    reject = rej
  })
  return { promise, resolve, reject }
}

function placeLabel(place) {
  if (!place) return ""
  const parts = []
  const add = (value) => {
    const text = String(value || "").trim()
    if (!text || parts.some((item) => item.includes(text) || text.includes(item))) return
    parts.push(text)
  }
  add(place.province)
  add(place.city)
  add(place.name)
  return parts.join(" · ")
}

function loadPage(session, options = {}) {
  const runtime = {
    modal: options.modal || [],
    holdModal: Boolean(options.holdModal),
    modalOptions: null,
    modalSuccess: null,
    toast: [],
  }
  global.wx = {
    nextTick: (resolve) => resolve(),
    createOffscreenCanvas: () => ({
      getContext: () => ({
        getImageData: () => ({ data: new Uint8ClampedArray(1200 * 1600 * 4) }),
        measureText: () => ({ width: 10 }),
        fillRect() {}, clearRect() {}, drawImage() {}, beginPath() {},
        moveTo() {}, lineTo() {}, stroke() {}, fill() {}, arc() {},
        save() {}, restore() {}, translate() {}, rotate() {}, fillText() {},
        set fillStyle(value) {}, set strokeStyle(value) {}, set lineWidth(value) {},
        set font(value) {}, set textAlign(value) {}, set textBaseline(value) {},
      }),
    }),
    showModal: (options) => {
      runtime.modalOptions = options
      runtime.modalSuccess = options.success
      if (!runtime.holdModal) {
        options.success({ confirm: runtime.modal.shift() === true, cancel: false })
      }
    },
    showToast: (options) => runtime.toast.push(options),
    getStorageSync: () => "",
    switchTab: () => {},
  }
  const workspacePath = require.resolve("../miniprogram/frame/workspace")
  const locationPath = require.resolve("../miniprogram/frame/location")
  const modulePath = path.resolve(__dirname, "../miniprogram/pages/widgets/index.js")
  const originalWorkspace = require.cache[workspacePath]
  const originalLocation = require.cache[locationPath]
  if (originalLocation) delete require.cache[locationPath]
  delete require.cache[modulePath]
  require.cache[workspacePath] = {
    id: workspacePath, filename: workspacePath, loaded: true,
    exports: { current: () => current.session, subscribe: () => () => {} },
  }
  require.cache[locationPath] = {
    id: locationPath, filename: locationPath, loaded: true,
    exports: {
      isValidCoordinate: (latitude, longitude) => Number.isFinite(latitude) && Number.isFinite(longitude) &&
        Math.abs(latitude) <= 90 && Math.abs(longitude) <= 180,
      placeLabel,
      roundCoordinate: (value) => Number(Number(value).toFixed(2)),
      requestLocationOnce: () => session.locationResult().then(({ latitude, longitude }) => ({
        latitude: Number(Number(latitude).toFixed(2)),
        longitude: Number(Number(longitude).toFixed(2)),
      })),
    },
  }
  pageDefinition = null
  const originalPage = global.Page
  global.Page = (definition) => { pageDefinition = definition }
  try {
    delete require.cache[modulePath]
    require(modulePath)
  } finally {
    global.Page = originalPage
    if (originalWorkspace) require.cache[workspacePath] = originalWorkspace
    else delete require.cache[workspacePath]
    if (originalLocation) require.cache[locationPath] = originalLocation
    else delete require.cache[locationPath]
  }
  const page = { ...pageDefinition }
  page.data = { ...pageDefinition.data }
  page.setData = function setData(patch) { Object.assign(this.data, patch) }
  page.data.kind = "weather"
  page.data.title = "天气"
  page.data.body = ""
  page.pageSession = session
  page.pageHidden = false
  return { page, runtime }
}

function baseWeather(overrides = {}) {
  return {
    enabled: false, minutes: 30, hours: 12, latitude: 0, longitude: 0,
    configured: true, location_configured: false, credential_configured: true,
    busy: false, status: "",
    ...overrides,
  }
}

function makeSession(weather) {
  let currentWeather = { ...weather }
  return {
    locationResult: () => Promise.resolve({ latitude: 31.2304, longitude: 121.4737 }),
    lookupCalls: [],
    lookupPlaceResult: { province: "上海市", city: "上海市", name: "黄浦区" },
    lookupPlaceError: null,
    searchCalls: [],
    searchResults: [
      { province: "江苏省", city: "苏州市", name: "姑苏区", latitude: 31.31799, longitude: 120.6175 },
      { province: "江苏省", city: "苏州市", name: "吴中区", latitude: 31.26256, longitude: 120.63187 },
    ],
    searchCityError: null,
    playlistCalls: [],
    thumbnailCalls: 0,
    picturesCalls: [],
    async lookupWeatherPlace(latitude, longitude) {
      this.lookupCalls.push({ latitude, longitude })
      if (this.lookupPlaceError) throw this.lookupPlaceError
      return { ...this.lookupPlaceResult, latitude, longitude }
    },
    async searchWeatherCity(query) {
      this.searchCalls.push(query)
      if (this.searchCityError) throw this.searchCityError
      return typeof this.searchResults === "function" ? this.searchResults(query) : this.searchResults
    },
    async playlist(rule) {
      this.playlistCalls.push(rule)
      if (!rule) return { enabled: false, minutes: 30, weather: currentWeather }
      const hasCoordinates = Number.isFinite(rule.latitude) && Number.isFinite(rule.longitude)
      currentWeather = {
        ...currentWeather,
        ...rule,
        location_configured: hasCoordinates ? true : currentWeather.location_configured,
        configured: currentWeather.credential_configured !== false &&
          (hasCoordinates || currentWeather.location_configured),
        busy: false,
      }
      return { enabled: false, minutes: 30, weather: currentWeather }
    },
    async thumbnail() {
      this.thumbnailCalls += 1
      throw new Error("preview unavailable in test")
    },
    async pictures(source, after) {
      this.picturesCalls.push({ source, after })
      return { pictures: [], next: "" }
    },
  }
}

function weatherPostCalls(session) {
  return session.playlistCalls.filter((rule) => rule !== undefined && rule !== null)
}

function loadWidgetPage(session, playlist) {
  const page = Object.assign({
    data: {
      kind: "weather", title: "", body: "", date: "", weatherReady: true,
      playlist, editing: "", error: "", progress: "", busy: false,
    },
    setData(patch) { Object.assign(this.data, patch) },
    saveWidgetCalls: [],
    async saveWidget(frame, id, onProgress) {
      this.saveWidgetCalls.push({ frame, id, onProgress })
    },
  }, pageDefinition)
  page.pageSession = session
  return page
}

async function testFuzzyLocationShowsChineseCityBeforeSaving() {
  const weather = baseWeather({ configured: false })
  const session = makeSession(weather)
  current.session = session
  const { page, runtime } = loadPage(session, { holdModal: true })
  page.data.playlist = { enabled: false, minutes: 30, weather }
  const pending = page.detectLocation()
  await new Promise((resolve) => setImmediate(resolve))
  assert.deepEqual(session.lookupCalls, [{ latitude: 31.23, longitude: 121.47 }])
  assert.equal(runtime.modalOptions.title, "确认天气位置")
  assert.match(runtime.modalOptions.content, /上海市 · 黄浦区/)
  assert.ok(!runtime.modalOptions.content.includes("31.23"))
  assert.equal(weatherPostCalls(session).length, 0)
  assert.equal(page.data.locating, true)
  runtime.modalSuccess({ confirm: true })
  await pending
  assert.equal(weatherPostCalls(session).length, 1)
  const saved = weatherPostCalls(session)[0]
  assert.equal(saved.id, "@weather")
  assert.equal(saved.latitude, 31.23)
  assert.equal(saved.longitude, 121.47)
  assert.equal(saved.province, "上海市")
  assert.equal(saved.city, "上海市")
  assert.equal(saved.name, "黄浦区")
  assert.match(saved.city_bitmap, /^[0-9a-f]{4800}$/)
  assert.equal(saved.jwt, undefined)
  assert.equal(saved.credentials, undefined)
  assert.equal(page.data.editingPlace, false)
  assert.equal(page.data.locating, false)
}

async function testCancelFuzzyConfirmationEntersCitySearchWithoutSaving() {
  const weather = baseWeather({ configured: false })
  const session = makeSession(weather)
  current.session = session
  const { page } = loadPage(session, { modal: [false] })
  page.data.playlist = { enabled: false, minutes: 30, weather }
  await page.detectLocation()
  assert.equal(weatherPostCalls(session).length, 0)
  assert.equal(page.data.editingPlace, true)
  assert.equal(page.data.cityQuery, "上海市")
  assert.deepEqual(page.data.cityResults, [])
  assert.equal(page.data.selectedPlace, null)
  assert.match(page.data.weatherError, /搜索并选择城市/)
}

async function testLookupFailureEntersCitySearchWithoutCoordinates() {
  const weather = baseWeather({ configured: false })
  const session = makeSession(weather)
  session.lookupPlaceError = new Error("未识别到中文城市")
  current.session = session
  const { page, runtime } = loadPage(session)
  page.data.playlist = { enabled: false, minutes: 30, weather }
  await page.detectLocation()
  assert.equal(weatherPostCalls(session).length, 0)
  assert.equal(runtime.modalOptions, null)
  assert.equal(page.data.editingPlace, true)
  assert.equal(page.data.cityQuery, "")
  assert.equal(page.data.selectedPlace, null)
  assert.match(page.data.weatherError, /未识别到中文城市/)
}

async function testFuzzyLocationFailureEntersCitySearch() {
  const weather = baseWeather({ configured: false })
  const session = makeSession(weather)
  session.locationResult = () => Promise.reject(new Error("getFuzzyLocation:fail auth deny"))
  current.session = session
  const { page } = loadPage(session)
  page.data.playlist = { enabled: false, minutes: 30, weather }
  await page.detectLocation()
  assert.equal(session.lookupCalls.length, 0)
  assert.equal(weatherPostCalls(session).length, 0)
  assert.equal(page.data.editingPlace, true)
  assert.equal(page.data.cityQuery, "")
  assert.equal(page.data.selectedPlace, null)
  assert.match(page.data.weatherError, /未获得定位权限.*城市名称/)
  assert.doesNotMatch(page.data.weatherError, /getFuzzyLocation|auth deny|appId/)
  assert.equal(page.data.locating, false)
}

async function testCitySearchAndSelectionOnlySaveAfterConfirmation() {
  const weather = baseWeather({ configured: false })
  const session = makeSession(weather)
  current.session = session
  const { page } = loadPage(session)
  page.data.playlist = { enabled: false, minutes: 30, weather }
  page.editPlace()
  page.changeCityQuery({ detail: { value: "苏州" } })
  await page.searchCity()
  assert.deepEqual(session.searchCalls, ["苏州"])
  assert.equal(weatherPostCalls(session).length, 0)
  assert.equal(page.data.cityResults.length, 2)
  assert.equal(page.data.cityResults[0].label, "江苏省 · 苏州市 · 姑苏区")
  assert.equal("coordinateLabel" in page.data.cityResults[0], false)
  assert.equal(page.data.selectedPlace, null)
  assert.equal(page.data.searchingCity, false)

  page.chooseCity({ currentTarget: { dataset: { index: 1 } } })
  assert.equal(page.data.selectedIndex, 1)
  assert.equal(page.data.selectedPlace.name, "吴中区")
  assert.equal(page.data.locatedPlace, "江苏省 · 苏州市 · 吴中区")
  assert.equal(weatherPostCalls(session).length, 0)

  await page.savePlace()
  assert.equal(weatherPostCalls(session).length, 1)
  const saved = weatherPostCalls(session)[0]
  assert.equal(saved.id, "@weather")
  assert.equal(saved.latitude, 31.26)
  assert.equal(saved.longitude, 120.63)
  assert.equal(saved.province, "江苏省")
  assert.equal(saved.city, "苏州市")
  assert.equal(saved.name, "吴中区")
  assert.match(saved.city_bitmap, /^[0-9a-f]{4800}$/)
  assert.equal(saved.enabled, false)
  assert.equal(saved.hours, 12)
  assert.equal(saved.minutes, 30)
  assert.equal(saved.jwt, undefined)
  assert.equal(saved.credentials, undefined)
  assert.equal(page.data.editingPlace, false)
  assert.equal(page.data.selectedPlace, null)
  assert.deepEqual(page.data.cityResults, [])
  assert.equal(page.data.cityQuery, "")
  assert.equal(page.data.weatherReady, true)
}

async function testInvalidCitySearchStaysUnsaved() {
  const weather = baseWeather({ configured: false })
  const session = makeSession(weather)
  current.session = session
  const { page } = loadPage(session)
  page.data.playlist = { enabled: false, minutes: 30, weather }
  page.editPlace()

  page.changeCityQuery({ detail: { value: "   " } })
  await page.searchCity()
  assert.equal(session.searchCalls.length, 0)
  assert.match(page.data.weatherError, /请输入城市名称/)

  session.searchResults = []
  page.changeCityQuery({ detail: { value: "不存在市" } })
  await page.searchCity()
  assert.deepEqual(session.searchCalls, ["不存在市"])
  assert.match(page.data.weatherError, /未查到“不存在市”匹配的城市/)
  assert.deepEqual(page.data.cityResults, [])

  session.searchCityError = new Error("城市查询服务暂时不可用，请稍后重试")
  page.changeCityQuery({ detail: { value: "苏州" } })
  await page.searchCity()
  assert.match(page.data.weatherError, /城市查询服务暂时不可用/)
  assert.equal(page.data.searchingCity, false)
  assert.equal(weatherPostCalls(session).length, 0)

  await page.savePlace()
  assert.equal(weatherPostCalls(session).length, 0)
  assert.match(page.data.weatherError, /请先查询并选择一个城市/)
}

async function testLateCitySearchCannotReplaceNewerQuery() {
  const weather = baseWeather({ configured: false })
  const session = makeSession(weather)
  const pending = []
  session.searchResults = () => {
    const task = deferred()
    pending.push(task)
    return task.promise
  }
  current.session = session
  const { page } = loadPage(session)
  page.data.playlist = { enabled: false, minutes: 30, weather }
  page.editPlace()

  page.changeCityQuery({ detail: { value: "苏州" } })
  const first = page.searchCity()
  assert.equal(page.data.searchingCity, true)
  page.changeCityQuery({ detail: { value: "无锡" } })
  assert.equal(page.data.searchingCity, false)
  const second = page.searchCity()
  assert.equal(page.data.searchingCity, true)
  assert.deepEqual(session.searchCalls, ["苏州", "无锡"])

  pending[1].resolve([
    { province: "江苏省", city: "无锡市", name: "梁溪区", latitude: 31.57, longitude: 120.3 },
  ])
  await second
  assert.equal(page.data.cityResults.length, 1)
  assert.equal(page.data.cityResults[0].city, "无锡市")
  assert.equal(page.data.searchingCity, false)

  pending[0].resolve([
    { province: "江苏省", city: "苏州市", name: "姑苏区", latitude: 31.31799, longitude: 120.6175 },
  ])
  await first
  assert.equal(page.data.cityResults.length, 1)
  assert.equal(page.data.cityResults[0].city, "无锡市")
  assert.equal(page.data.searchingCity, false)

  page.chooseCity({ currentTarget: { dataset: { index: 0 } } })
  assert.equal(page.data.selectedPlace.city, "无锡市")
  page.changeCityQuery({ detail: { value: "常州" } })
  assert.equal(page.data.selectedPlace, null)
  assert.equal(page.data.selectedIndex, -1)
  assert.deepEqual(page.data.cityResults, [])
  assert.equal(weatherPostCalls(session).length, 0)
}

async function testStaleFuzzyLocationCallbackDoesNotSave() {
  const weather = baseWeather({ configured: false })
  const session = makeSession(weather)
  const located = deferred()
  session.locationResult = () => located.promise
  current.session = session
  const { page, runtime } = loadPage(session, { modal: [true] })
  page.data.playlist = { enabled: false, minutes: 30, weather }
  const pending = page.detectLocation()
  page.onHide()
  located.resolve({ latitude: 31.2304, longitude: 121.4737 })
  await pending
  assert.equal(session.lookupCalls.length, 0)
  assert.equal(runtime.modalOptions, null)
  assert.equal(weatherPostCalls(session).length, 0)
  assert.equal(page.data.locating, false)
}

async function testStalePlaceLookupDoesNotOpenModalOrSave() {
  const weather = baseWeather({ configured: false })
  const session = makeSession(weather)
  const lookup = deferred()
  session.lookupWeatherPlace = (latitude, longitude) => {
    session.lookupCalls.push({ latitude, longitude })
    return lookup.promise
  }
  current.session = session
  const { page, runtime } = loadPage(session, { modal: [true] })
  page.data.playlist = { enabled: false, minutes: 30, weather }
  const pending = page.detectLocation()
  await new Promise((resolve) => setImmediate(resolve))
  assert.equal(session.lookupCalls.length, 1)
  page.onHide()
  lookup.resolve({ province: "上海市", city: "上海市", name: "黄浦区", latitude: 31.23, longitude: 121.47 })
  await pending
  assert.equal(runtime.modalOptions, null)
  assert.equal(weatherPostCalls(session).length, 0)
  assert.equal(page.data.locating, false)
}

async function testWeatherPreviewOnlyLoadsWhenVisible() {
  const weather = {
    enabled: false, minutes: 30, hours: 12, latitude: 31.23, longitude: 121.47,
    configured: true, location_configured: true, credential_configured: true, busy: false,
  }
  const session = makeSession(weather)
  current.session = session
  const { page } = loadPage(session)
  page.data.kind = "weather"
  page.data.playlist = { enabled: false, minutes: 30, weather }
  await page.syncPlaylist()
  assert.equal(page.data.weatherReady, true)
  assert.equal(page.data.weatherVisible, false)
  assert.equal(session.thumbnailCalls, 0)

  await page.updateWeather({ enabled: true })
  await new Promise((resolve) => setImmediate(resolve))
  const toggleRule = weatherPostCalls(session).at(-1)
  assert.equal(toggleRule.latitude, undefined)
  assert.equal(toggleRule.longitude, undefined)
  assert.equal(toggleRule.city_bitmap, undefined)
  assert.equal(page.data.weatherVisible, true)
  assert.equal(session.thumbnailCalls, 1)
}

async function testEditPlaceStartsBlankCitySearch() {
  const weather = baseWeather({ configured: false, latitude: null, longitude: null })
  const session = makeSession(weather)
  current.session = session
  const { page } = loadPage(session)
  page.data.playlist = { enabled: false, minutes: 30, weather }
  page.editPlace()
  assert.equal(page.data.editingPlace, true)
  assert.equal(page.data.cityQuery, "")
  assert.deepEqual(page.data.cityResults, [])
  assert.equal(page.data.selectedPlace, null)
  assert.equal(page.data.selectedIndex, -1)
  page.editPlace()
  assert.equal(page.data.editingPlace, false)
  assert.equal(page.data.cityQuery, "")
  assert.equal(weatherPostCalls(session).length, 0)
}

async function testDefaultCoordinatesStillRequireConfirmation() {
  const weather = baseWeather({ latitude: 39.12, longitude: 117.20 })
  const session = makeSession(weather)
  current.session = session
  const { page } = loadPage(session)
  page.data.playlist = { enabled: false, minutes: 30, weather }
  page.setData({ weatherReady: true })
  assert.throws(() => page.model(), /尚未确认天气位置/)
}

async function testUserConfirmedFuzzyLocationSaves() {
  const weather = baseWeather({ configured: false })
  const session = makeSession(weather)
  session.locationResult = () => Promise.resolve({ latitude: 39.12, longitude: 117.20 })
  session.lookupPlaceResult = { province: "北京市", city: "北京", name: "东城区" }
  current.session = session
  const { page, runtime } = loadPage(session, { modal: [true] })
  page.data.playlist = { enabled: false, minutes: 30, weather }
  await page.detectLocation()
  assert.match(runtime.modalOptions.content, /北京市 · 东城区/)
  const saved = weatherPostCalls(session)[0]
  assert.equal(saved.latitude, 39.12)
  assert.equal(saved.longitude, 117.2)
  assert.equal(saved.city, "北京")
  assert.match(saved.city_bitmap, /^[0-9a-f]{4800}$/)
  assert.equal(page.data.weatherReady, true)
}

async function testWeatherSaveBlocksWithoutConfirmedLocation() {
  const playlist = {
    enabled: false, minutes: 30,
    weather: {
      enabled: false, minutes: 30, hours: 12, latitude: 39.12, longitude: 117.2,
      configured: true, location_configured: true,
    },
  }
  const session = {
    async playlist() { return playlist },
    saveWidgetCalls: [],
    async saveWidget(frame, id) {
      this.saveWidgetCalls.push({ frame, id })
    },
  }
  current.session = session
  const blockedPage = loadWidgetPage(session, playlist)
  blockedPage.setData({ kind: "weather", title: "天气", body: "", weatherReady: false })
  assert.throws(() => blockedPage.model(), /尚未确认天气位置/)
  assert.equal(session.saveWidgetCalls.length, 0)

  const confirmedPage = loadWidgetPage(session, playlist)
  confirmedPage.setData({ kind: "weather", title: "天气", body: "", weatherReady: true, playlist })
  current.session = confirmedPage.pageSession = session
  const model = confirmedPage.model()
  assert.equal(model.latitude, 39.12)
  assert.equal(model.longitude, 117.2)
}

async function testEditingConfiguredPlaceCanReacquire() {
  const weather = baseWeather({
    enabled: true, hours: 24, latitude: 39.12, longitude: 117.2, location_configured: true,
  })
  const session = makeSession(weather)
  current.session = session
  const { page } = loadPage(session, { modal: [true] })
  page.data.playlist = { enabled: true, minutes: 30, weather }
  page.setData({ weatherReady: true })
  page.editPlace()
  assert.equal(page.data.editingPlace, true)
  assert.equal(page.data.cityQuery, "")

  const pending = page.detectLocation()
  assert.equal(page.data.locating, true)
  await pending
  assert.equal(weatherPostCalls(session).length, 1)
  const saved = weatherPostCalls(session)[0]
  assert.equal(saved.id, "@weather")
  assert.equal(saved.enabled, true)
  assert.equal(saved.hours, 24)
  assert.equal(saved.minutes, 30)
  assert.equal(saved.latitude, 31.23)
  assert.equal(saved.longitude, 121.47)
  assert.equal(saved.city, "上海市")
  assert.match(saved.city_bitmap, /^[0-9a-f]{4800}$/)
  assert.equal(saved.jwt, undefined)
  assert.equal(page.data.editingPlace, false)
  assert.equal(page.data.locating, false)
}

async function testCancelledReacquireKeepsSavedLocation() {
  const weather = baseWeather({
    latitude: 39.12, longitude: 117.2, location_configured: true,
  })
  const session = makeSession(weather)
  current.session = session
  const { page } = loadPage(session, { modal: [false] })
  page.data.playlist = { enabled: false, minutes: 30, weather }
  page.setData({ weatherReady: true })
  page.editPlace()
  await page.detectLocation()
  assert.equal(weatherPostCalls(session).length, 0)
  assert.equal(page.data.editingPlace, true)
  assert.equal(page.data.cityQuery, "上海市")
  assert.equal(page.data.weatherReady, true)
  assert.equal(page.data.playlist.weather.latitude, 39.12)
  assert.equal(page.data.playlist.weather.longitude, 117.2)
  assert.equal(page.data.locating, false)
}

async function testReacquireFailureKeepsSavedLocation() {
  const weather = baseWeather({
    latitude: 39.12, longitude: 117.2, location_configured: true,
  })
  const session = makeSession(weather)
  session.locationResult = () => Promise.reject(new Error("getFuzzyLocation:fail timeout"))
  current.session = session
  const { page } = loadPage(session)
  page.data.playlist = { enabled: false, minutes: 30, weather }
  page.setData({ weatherReady: true })
  page.editPlace()
  await page.detectLocation()
  assert.equal(weatherPostCalls(session).length, 0)
  assert.equal(page.data.editingPlace, true)
  assert.equal(page.data.weatherReady, true)
  assert.equal(page.data.playlist.weather.latitude, 39.12)
  assert.equal(page.data.playlist.weather.longitude, 117.2)
  assert.match(page.data.weatherError, /获取当前位置超时.*城市名称/)
  assert.doesNotMatch(page.data.weatherError, /getFuzzyLocation|timeout/)
  assert.equal(page.data.locating, false)
}

async function testCancelClosesEditorAndIgnoresInFlightRequests() {
  const weather = baseWeather({ configured: false })
  const session = makeSession(weather)
  current.session = session
  const { page, runtime } = loadPage(session, { modal: [true] })
  page.data.playlist = { enabled: false, minutes: 30, weather }
  page.editPlace()

  const lookup = deferred()
  session.lookupWeatherPlace = (latitude, longitude) => {
    session.lookupCalls.push({ latitude, longitude })
    return lookup.promise
  }
  const locating = page.detectLocation()
  await new Promise((resolve) => setImmediate(resolve))
  assert.equal(page.data.locating, true)
  page.editPlace()
  assert.equal(page.data.editingPlace, false)
  assert.equal(page.data.locating, false)
  lookup.resolve({ province: "上海市", city: "上海市", name: "黄浦区", latitude: 31.23, longitude: 121.47 })
  await locating
  assert.equal(runtime.modalOptions, null)
  assert.equal(weatherPostCalls(session).length, 0)

  page.editPlace()
  const searching = deferred()
  session.searchResults = () => searching.promise
  page.changeCityQuery({ detail: { value: "苏州" } })
  const pendingSearch = page.searchCity()
  assert.equal(page.data.searchingCity, true)
  page.editPlace()
  assert.equal(page.data.editingPlace, false)
  assert.equal(page.data.searchingCity, false)
  searching.resolve([
    { province: "江苏省", city: "苏州市", name: "姑苏区", latitude: 31.31799, longitude: 120.6175 },
  ])
  await pendingSearch
  assert.equal(page.data.editingPlace, false)
  assert.deepEqual(page.data.cityResults, [])
  assert.equal(weatherPostCalls(session).length, 0)
}

async function testLegacyConfiguredLocationBackfillsCityLabel() {
  const weather = baseWeather({
    latitude: 31.23, longitude: 121.47, location_configured: true,
  })
  const session = makeSession(weather)
  session.lookupPlaceResult = { province: "上海市", city: "上海市", name: "黄浦区" }
  current.session = session
  const { page } = loadPage(session)
  page.data.playlist = { enabled: false, minutes: 30, weather }
  await page.backfillWeatherCity()
  assert.deepEqual(session.lookupCalls, [{ latitude: 31.23, longitude: 121.47 }])
  assert.equal(weatherPostCalls(session).length, 1)
  const saved = weatherPostCalls(session)[0]
  assert.equal(saved.latitude, 31.23)
  assert.equal(saved.longitude, 121.47)
  assert.equal(saved.province, "上海市")
  assert.equal(saved.city, "上海市")
  assert.equal(saved.name, "黄浦区")
  assert.match(saved.city_bitmap, /^[0-9a-f]{4800}$/)
  await page.backfillWeatherCity()
  assert.equal(session.lookupCalls.length, 1)

  const failing = makeSession(weather)
  failing.lookupPlaceError = new Error("城市查询服务不可用")
  current.session = failing
  const missing = loadPage(failing)
  missing.page.data.playlist = { enabled: false, minutes: 30, weather }
  await missing.page.backfillWeatherCity()
  assert.equal(weatherPostCalls(failing).length, 0)
}

async function testWeatherLocationWxmlUsesCitySearchNotCoordinateInputs() {
  const wxml = fs.readFileSync(
    path.resolve(__dirname, "../miniprogram/pages/widgets/index.wxml"),
    "utf8",
  )
  const activeWxml = wxml.replace(/<!--[\s\S]*?-->/g, "")
  assert.ok(!wxml.includes("纬度 · 北为正"), "不应再要求手动输入纬度")
  assert.ok(!wxml.includes("经度 · 东为正"), "不应再要求手动输入经度")
  assert.ok(!wxml.includes('changeCoordinate'), "不应保留坐标输入回填")
  assert.ok(!wxml.includes("coordinateLabel"), "城市候选不应显示坐标")
  assert.ok(wxml.includes("{{weatherPlaceLabel || '已设置位置'}}"), "位置入口应显示中文城市")
  assert.match(activeWxml, /bindinput="changeCityQuery"/)
  assert.match(activeWxml, /bindtap="searchCity"/)
  assert.match(activeWxml, /wx:for="\{\{cityResults\}\}"/)
  assert.match(activeWxml, /bindtap="chooseCity"/)
  assert.match(activeWxml, /bindtap="savePlace"/)
  assert.ok(!activeWxml.includes('bindtap="detectLocation"'), "真机调试期间不应显示自动定位按钮")
  assert.ok(!activeWxml.includes("获取当前位置"), "真机调试期间不应显示自动定位文案")
  assert.ok(!activeWxml.includes("重新获取位置"), "真机调试期间不应显示重新定位入口")
  const manualButton = activeWxml.match(/<button[^>]*bindtap="editPlace"[^>]*>手动输入城市<\/button>/)
  assert.ok(manualButton, "应提供手动输入城市按钮")
  assert.match(manualButton[0], /wx:if="\{\{!weatherReady && !editingPlace\}\}"/)
  assert.match(activeWxml, /class="[^"]*weather-place-row[^"]*" bindtap="editPlace"/)
  assert.match(activeWxml, /class="capsule-value weather-place-value">\{\{weatherPlaceLabel \|\| '已设置位置'\}\}<\/view>/)
  assert.match(activeWxml, /class="muted weather-place-edit">修改<\/view>/)

  assert.ok(activeWxml.includes('wx:if="{{!playlist.weather.location_configured}}"'))
  assert.match(activeWxml, /尚未设置天气位置。请手动输入城市/)
  assert.ok(activeWxml.includes('wx:if="{{!playlist.weather.credential_configured}}"'))
  assert.match(activeWxml, /天气凭据未配置：请通过 USB 为相框配置和风天气凭据/)
  assert.ok(activeWxml.includes('wx:if="{{playlist.weather.credential_configured && playlist.weather.location_configured && weatherReady}}"'))
  assert.match(activeWxml, /天气位置已确认。开启天气后/)
  const editorIndex = activeWxml.indexOf('<block wx:if="{{editingPlace}}">')
  const errorIndex = activeWxml.indexOf('<view wx:if="{{weatherError}}" class="error-banner">')
  const previewIndex = activeWxml.indexOf('<view class="weather-preview-box" wx:if="{{weatherVisible}}">')
  const refreshIndex = activeWxml.indexOf('<button class="task-bar tone-yellow" wx:if="{{weatherVisible}}" bindtap="refreshWeather"')
  assert.ok(editorIndex >= 0 && errorIndex >= 0 && previewIndex >= 0 && refreshIndex >= 0)
  assert.ok(previewIndex > editorIndex, "天气预览应位于位置编辑区下方")
  assert.ok(previewIndex > errorIndex, "天气预览应位于错误提示下方")
  assert.ok(refreshIndex > previewIndex, "立即更新按钮应位于预览下方")

  const wxss = fs.readFileSync(
    path.resolve(__dirname, "../miniprogram/pages/widgets/index.wxss"),
    "utf8",
  )
  assert.match(activeWxml, /class="field capsule-field city-search-input"/)
  assert.match(activeWxml, /class="place-actions"/)
  assert.match(wxss, /\.city-search-row \.city-search-input,\s*\.city-search-row \.city-search-btn\s*\{[^}]*flex: 1 1 0;[^}]*width: 0;/s)
  assert.match(wxss, /\.place-actions > button\s*\{[^}]*flex: 1 1 0;[^}]*width: 0;/s)
  assert.match(wxss, /\.weather-place-value\s*\{[^}]*flex: 1 1 0;[^}]*min-width: 0;/s)
  assert.match(wxss, /\.weather-place-edit\s*\{[^}]*flex-shrink: 0;[^}]*white-space: nowrap;/s)
}

Promise.resolve()
  .then(testFuzzyLocationShowsChineseCityBeforeSaving)
  .then(testCancelFuzzyConfirmationEntersCitySearchWithoutSaving)
  .then(testLookupFailureEntersCitySearchWithoutCoordinates)
  .then(testFuzzyLocationFailureEntersCitySearch)
  .then(testCitySearchAndSelectionOnlySaveAfterConfirmation)
  .then(testInvalidCitySearchStaysUnsaved)
  .then(testLateCitySearchCannotReplaceNewerQuery)
  .then(testStaleFuzzyLocationCallbackDoesNotSave)
  .then(testStalePlaceLookupDoesNotOpenModalOrSave)
  .then(testWeatherPreviewOnlyLoadsWhenVisible)
  .then(testEditPlaceStartsBlankCitySearch)
  .then(testDefaultCoordinatesStillRequireConfirmation)
  .then(testUserConfirmedFuzzyLocationSaves)
  .then(testWeatherSaveBlocksWithoutConfirmedLocation)
  .then(testEditingConfiguredPlaceCanReacquire)
  .then(testCancelledReacquireKeepsSavedLocation)
  .then(testReacquireFailureKeepsSavedLocation)
  .then(testCancelClosesEditorAndIgnoresInFlightRequests)
  .then(testLegacyConfiguredLocationBackfillsCityLabel)
  .then(testWeatherLocationWxmlUsesCitySearchNotCoordinateInputs)
  .then(() => console.log("weather-location ok"))
  .catch((error) => {
    console.error(error)
    process.exitCode = 1
  })
