const assert = require("node:assert/strict")
const fs = require("node:fs")
const path = require("node:path")

const current = { session: null }
let pageDefinition = null

function loadPage(session, options = {}) {
  const runtime = {
    modal: options.modal || [],
    holdModal: Boolean(options.holdModal),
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
    showModal: ({ success }) => {
      runtime.modalSuccess = success
      if (!runtime.holdModal) success({ confirm: runtime.modal.shift() === true })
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
      requestLocationOnce: () => session.locationResult(),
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
  const page = {
    data: {
      connected: true, kind: "weather", busy: false, playlist: null, playlistBusy: false,
      playlistError: "", weatherError: "", weatherLabel: "", editingPlace: false, locating: false,
      latitude: "", longitude: "", weatherPreview: "", weatherPreviewLoading: false,
      weatherPreviewError: "",
      weatherReady: false,
    },
    setData(patch) { Object.assign(this.data, patch) },
    updateWeather(change) {
      return this.syncPlaylist(change)
    },
    syncPlaylist(change) {
      current.session.playlist(change)
    },
    watchWeather() {},
    loadWeatherPreview() {},
  }
  page.pageSession = session
  Object.assign(page, pageDefinition)
  return { page, runtime }
}

function makeSession(weather) {
  return {
    locationResult: () => Promise.resolve({ latitude: 31.2304, longitude: 121.4737 }),
    playlistCalls: [],
    thumbnailCalls: 0,
    async playlist(rule) {
      this.playlistCalls.push(rule)
      if (!rule) return { enabled: false, minutes: 30, weather }
      return {
        enabled: false,
        minutes: 30,
        weather: {
          ...weather, ...rule, location_configured: true, credential_configured: true,
          configured: true, busy: false,
        },
      }
    },
    async thumbnail() {
      this.thumbnailCalls += 1
      throw new Error("preview unavailable in test")
    },
  }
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

async function testLocationRequiresConfirmation() {
  const weather = { enabled: false, minutes: 30, hours: 12, latitude: 0, longitude: 0, configured: true, location_configured: false }
  const session = makeSession(weather)
  current.session = session
  const { page } = loadPage(session, { modal: [false] })
  page.data.playlist = { enabled: false, minutes: 30, weather }
  await page.detectLocation()
  assert.equal(session.playlistCalls.length, 0)
  assert.equal(page.data.editingPlace, true)
  assert.equal(page.data.latitude, "31.2304")
  assert.equal(page.data.longitude, "121.4737")
  assert.match(page.data.weatherError, /请在下方确认.*保存位置/)
}

async function testNoPostBeforeLocationConfirmation() {
  const weather = { enabled: false, minutes: 30, hours: 12, latitude: 0, longitude: 0, configured: false }
  const session = makeSession(weather)
  current.session = session
  const { page, runtime } = loadPage(session, { holdModal: true })
  page.data.playlist = { enabled: false, minutes: 30, weather }
  const pending = page.detectLocation()
  await new Promise((resolve) => setImmediate(resolve))
  assert.equal(session.playlistCalls.length, 0)
  assert.equal(typeof runtime.modalSuccess, "function")
  runtime.modalSuccess({ confirm: true })
  await pending
  assert.equal(session.playlistCalls.length, 1)
  assert.equal(session.playlistCalls[0].id, "@weather")
}

async function testConfirmedLocationIsSaved() {
  const weather = { enabled: false, minutes: 30, hours: 12, latitude: 0, longitude: 0, configured: true, location_configured: false }
  const session = makeSession(weather)
  current.session = session
  const { page, runtime } = loadPage(session, { modal: [true] })
  page.data.playlist = { enabled: false, minutes: 30, weather }
  page.setData({ weatherReady: false })
  await page.detectLocation()
  assert.equal(session.playlistCalls.length, 1)
  const saved = session.playlistCalls[0]
  assert.equal(saved.id, "@weather")
  assert.equal(saved.enabled, false)
  assert.equal(saved.hours, 12)
  assert.equal(saved.minutes, 30)
  assert.equal(saved.latitude, 31.2304)
  assert.equal(saved.longitude, 121.4737)
  assert.equal(saved.jwt, undefined)
  assert.equal(saved.credentials, undefined)
  assert.equal(page.data.editingPlace, false)
  assert.equal(page.data.weatherVisible, false)
}

async function testWeatherPreviewOnlyLoadsWhenVisible() {
  const weather = {
    enabled: false, minutes: 30, hours: 12, latitude: 31.23, longitude: 121.47,
    configured: true, location_configured: true, credential_configured: true,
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
  assert.equal(page.data.weatherVisible, true)
  assert.equal(session.thumbnailCalls, 1)
}

async function testEditPlaceStartsBlankWhenUnconfigured() {
  const weather = { enabled: false, minutes: 30, hours: 12, latitude: null, longitude: null, configured: false, location_configured: false }
  const session = makeSession(weather)
  current.session = session
  const { page } = loadPage(session)
  page.data.playlist = { enabled: false, minutes: 30, weather }
  page.editPlace()
  assert.equal(page.data.editingPlace, true)
  assert.equal(page.data.latitude, "")
  assert.equal(page.data.longitude, "")
  page.editPlace()
  assert.equal(page.data.editingPlace, false)
  assert.equal(page.data.latitude, "")
  assert.equal(page.data.longitude, "")
}

async function testLocationFailureOpensManualInput() {
  const weather = { enabled: false, minutes: 30, hours: 12, latitude: 0, longitude: 0, configured: true, location_configured: false }
  const session = makeSession(weather)
  session.locationResult = () => Promise.reject(new Error("getLocation:fail auth deny"))
  current.session = session
  const { page } = loadPage(session)
  page.data.playlist = { enabled: false, minutes: 30, weather }
  await page.detectLocation()
  assert.equal(session.playlistCalls.length, 0)
  assert.equal(page.data.editingPlace, true)
  assert.equal(page.data.latitude, "")
  assert.equal(page.data.longitude, "")
  assert.match(page.data.weatherError, /getLocation:fail auth deny.*手动输入/)
}

async function testManualInputDoesNotTouchCredentials() {
  const weather = { enabled: false, minutes: 30, hours: 12, latitude: 0, longitude: 0, configured: true, location_configured: false }
  const session = makeSession(weather)
  current.session = session
  const { page } = loadPage(session)
  page.data.playlist = { enabled: false, minutes: 30, weather }
  page.setData({ latitude: "39.9042", longitude: "116.4074" })
  await page.savePlace()
  const saved = session.playlistCalls[0]
  assert.equal(saved.id, "@weather")
  assert.equal(saved.latitude, 39.9)
  assert.equal(saved.longitude, 116.41)
  assert.equal(saved.enabled, false)
  assert.equal(saved.hours, 12)
  assert.equal(saved.minutes, 30)
  assert.equal(saved.jwt, undefined)
}

async function testBlankManualInputStaysUnsaved() {
  const weather = { enabled: false, minutes: 30, hours: 12, latitude: 0, longitude: 0, configured: true }
  const session = makeSession(weather)
  current.session = session
  const { page } = loadPage(session)
  page.data.playlist = { enabled: false, minutes: 30, weather }
  page.setData({ latitude: "", longitude: "" })
  await page.savePlace()
  assert.equal(session.playlistCalls.length, 0)
  assert.match(page.data.weatherError, /纬度范围|经度范围/)
}

async function testDefaultCoordinatesStillRequireConfirmation() {
  const weather = { enabled: false, minutes: 30, hours: 12, latitude: 39.12, longitude: 117.20, configured: true, location_configured: false }
  const session = makeSession(weather)
  current.session = session
  const { page } = loadPage(session)
  page.data.playlist = { enabled: false, minutes: 30, weather }
  page.setData({ weatherReady: true })
  assert.equal(page.model().latitude, undefined)
}

async function testOneMatchingDefaultCoordinateStillRequiresConfirmation() {
  const weather = { enabled: false, minutes: 30, hours: 12, latitude: 39.12, longitude: 121.4737, configured: true, location_configured: false }
  const session = makeSession(weather)
  current.session = session
  const { page } = loadPage(session)
  page.data.playlist = { enabled: false, minutes: 30, weather }
  page.setData({ weatherReady: true })
  assert.equal(page.model().latitude, undefined)
}

async function testUserConfirmedDefaultCoordinatesSave() {
  const weather = { enabled: false, minutes: 30, hours: 12, latitude: 0, longitude: 0, configured: true, location_configured: false }
  const session = makeSession(weather)
  session.locationResult = () => Promise.resolve({ latitude: 39.12, longitude: 117.20 })
  current.session = session
  const { page } = loadPage(session, { modal: [true] })
  page.data.playlist = { enabled: false, minutes: 30, weather }
  page.setData({ weatherReady: false })
  await page.detectLocation()
  const saved = session.playlistCalls[0]
  assert.equal(saved.latitude, 39.12)
  assert.equal(saved.longitude, 117.2)
  assert.equal(page.data.weatherReady, true)
}

async function testStaleLocationCallbackDoesNotSave() {
  const weather = { enabled: false, minutes: 30, hours: 12, latitude: 0, longitude: 0, configured: true, location_configured: false }
  const session = makeSession(weather)
  current.session = session
  const staleSession = makeSession(weather)
  current.session = staleSession
  const { page } = loadPage(session, { modal: [true] })
  page.data.playlist = { enabled: false, minutes: 30, weather }
  page.setData({ weatherReady: false, pageSession: staleSession })
  await page.detectLocation()
  assert.equal(session.playlistCalls.length, 0)
}

async function testWeatherSaveBlocksWithoutConfirmedLocation() {
  const playlist = { enabled: false, minutes: 30, weather: { enabled: false, minutes: 30, hours: 12, latitude: 39.12, longitude: 117.2, configured: true, location_configured: true } }
  const session = {
    async playlist() { return playlist },
    saveWidgetCalls: [],
    async saveWidget(frame, id) {
      this.saveWidgetCalls.push({ frame, id })
    },
  }
  current.session = session
  const blockedPage = loadWidgetPage(session, playlist)
  blockedPage.setData({ kind: "weather", title: "天气", body: "" })
  blockedPage.setData({ weatherReady: false })
  assert.throws(() => blockedPage.model(), /尚未确认天气位置/)
  assert.equal(session.saveWidgetCalls.length, 0)

  const confirmedPage = loadWidgetPage(session, playlist)
  confirmedPage.setData({ kind: "weather", title: "天气", body: "", weatherReady: true, playlist: { ...playlist, weather: { ...playlist.weather, latitude: 39.12, longitude: 117.2 } } })
  current.session = confirmedPage.pageSession = session
  const model = confirmedPage.model()
  assert.equal(model.latitude, 39.12)
  assert.equal(model.longitude, 117.2)
}

async function testEditingConfiguredPlaceCanReacquire() {
  const weather = {
    enabled: true, minutes: 30, hours: 24, latitude: 39.12, longitude: 117.2,
    configured: true, location_configured: true, credential_configured: true,
  }
  const session = makeSession(weather)
  current.session = session
  const { page } = loadPage(session, { modal: [true] })
  page.data.playlist = { enabled: true, minutes: 30, weather }
  page.setData({ weatherReady: true })
  page.editPlace()
  assert.equal(page.data.editingPlace, true)
  assert.equal(page.data.latitude, "39.12")
  assert.equal(page.data.longitude, "117.2")

  const pending = page.detectLocation()
  assert.equal(page.data.locating, true)
  await pending
  assert.equal(session.playlistCalls.length, 1)
  const saved = session.playlistCalls[0]
  assert.equal(saved.id, "@weather")
  assert.equal(saved.enabled, true)
  assert.equal(saved.hours, 24)
  assert.equal(saved.minutes, 30)
  assert.equal(saved.latitude, 31.2304)
  assert.equal(saved.longitude, 121.4737)
  assert.equal(saved.jwt, undefined)
  assert.equal(page.data.editingPlace, false)
  assert.equal(page.data.locating, false)
}

async function testReacquiredCoordinatesCanBeEditedBeforeSave() {
  const weather = {
    enabled: false, minutes: 30, hours: 12, latitude: 39.12, longitude: 117.2,
    configured: true, location_configured: true, credential_configured: true,
  }
  const session = makeSession(weather)
  current.session = session
  const { page } = loadPage(session, { modal: [false] })
  page.data.playlist = { enabled: false, minutes: 30, weather }
  page.setData({ weatherReady: true })
  page.editPlace()
  await page.detectLocation()
  assert.equal(session.playlistCalls.length, 0)
  assert.equal(page.data.editingPlace, true)
  assert.equal(page.data.latitude, "31.2304")
  assert.equal(page.data.longitude, "121.4737")
  assert.match(page.data.weatherError, /请在下方确认.*保存位置/)
  assert.equal(page.data.locating, false)
}

async function testReacquireFailureKeepsCurrentCoordinates() {
  const weather = {
    enabled: false, minutes: 30, hours: 12, latitude: 39.12, longitude: 117.2,
    configured: true, location_configured: true, credential_configured: true,
  }
  const session = makeSession(weather)
  session.locationResult = () => Promise.reject(new Error("getLocation:fail timeout"))
  current.session = session
  const { page } = loadPage(session)
  page.data.playlist = { enabled: false, minutes: 30, weather }
  page.setData({ weatherReady: true })
  page.editPlace()
  await page.detectLocation()
  assert.equal(session.playlistCalls.length, 0)
  assert.equal(page.data.editingPlace, true)
  assert.equal(page.data.latitude, "39.12")
  assert.equal(page.data.longitude, "117.2")
  assert.match(page.data.weatherError, /getLocation:fail timeout.*重试定位或手动修改/)
  assert.equal(page.data.locating, false)
}

async function testWeatherLocationControlsAndStates() {
  const wxml = fs.readFileSync(
    path.resolve(__dirname, "../miniprogram/pages/widgets/index.wxml"),
    "utf8",
  )
  const detectButton = wxml.match(/<button[^>]*bindtap="detectLocation"[^>]*>/)
  const manualButton = wxml.match(/<button[^>]*bindtap="editPlace"[^>]*>手动输入位置<\/button>/)
  assert.ok(detectButton, "应提供获取当前位置按钮")
  assert.match(detectButton[0], /wx:if="\{\{!weatherReady && !editingPlace\}\}"/)
  assert.ok(manualButton, "应提供手动输入位置按钮")
  assert.match(manualButton[0], /wx:if="\{\{!weatherReady && !editingPlace\}\}"/)
  const reacquireButton = [...wxml.matchAll(/<button\b([^>]*)>([\s\S]*?)<\/button>/g)]
    .find((match) => /bindtap="detectLocation"/.test(match[1]) && /重新获取位置/.test(match[2]))
  assert.ok(reacquireButton, "编辑天气位置时应提供重新获取位置按钮")
  assert.match(reacquireButton[1], /locating/)

  assert.ok(wxml.includes('wx:if="{{!playlist.weather.location_configured}}"'))
  assert.match(wxml, /尚未设置天气位置。首次使用请点击“获取当前位置”或手动输入/)
  assert.ok(wxml.includes('wx:if="{{!playlist.weather.credential_configured}}"'))
  assert.match(wxml, /天气凭据未配置：请通过 USB 为相框配置和风天气凭据/)
  assert.ok(wxml.includes('wx:if="{{playlist.weather.credential_configured && playlist.weather.location_configured && weatherReady}}"'))
  assert.match(wxml, /天气位置已确认。开启天气后/)
  assert.ok(wxml.includes('<view class="weather-preview-box" wx:if="{{weatherVisible}}">'))
  assert.ok(wxml.includes('<button class="task-bar tone-yellow" wx:if="{{weatherVisible}}" bindtap="refreshWeather"'))
}

Promise.resolve()
  .then(testLocationRequiresConfirmation)
  .then(testNoPostBeforeLocationConfirmation)
  .then(testConfirmedLocationIsSaved)
  .then(testWeatherPreviewOnlyLoadsWhenVisible)
  .then(testEditPlaceStartsBlankWhenUnconfigured)
  .then(testLocationFailureOpensManualInput)
  .then(testManualInputDoesNotTouchCredentials)
  .then(testBlankManualInputStaysUnsaved)
  .then(testDefaultCoordinatesStillRequireConfirmation)
  .then(testOneMatchingDefaultCoordinateStillRequiresConfirmation)
  .then(testUserConfirmedDefaultCoordinatesSave)
  .then(testStaleLocationCallbackDoesNotSave)
  .then(testWeatherSaveBlocksWithoutConfirmedLocation)
  .then(testEditingConfiguredPlaceCanReacquire)
  .then(testReacquiredCoordinatesCanBeEditedBeforeSave)
  .then(testReacquireFailureKeepsCurrentCoordinates)
  .then(testWeatherLocationControlsAndStates)
  .then(() => console.log("weather-location ok"))
