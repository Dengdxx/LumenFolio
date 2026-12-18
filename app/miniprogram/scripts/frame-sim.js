#!/usr/bin/env node
/**
 * LumenFolio 本地相框仿真服务（默认 http://127.0.0.1:8080）。
 * 供微信开发者工具在 Windows 桌面端模拟 BLE/Wi-Fi 全链路，也支持 --proxy 直连局域网真机。
 */

const http = require("node:http")
const { URL } = require("node:url")
const zlib = require("node:zlib")

function parseArgs(argv) {
  const options = { port: 8080, host: "127.0.0.1", proxy: "", wakeMs: 1200, mv: 3990, charge: "idle" }
  for (let i = 0; i < argv.length; i += 1) {
    const arg = argv[i]
    if (arg === "--port" && argv[i + 1]) options.port = Number(argv[++i]) || 8080
    else if (arg === "--host" && argv[i + 1]) options.host = argv[++i]
    else if (arg === "--proxy" && argv[i + 1]) options.proxy = argv[++i].replace(/\/+$/, "")
    else if (arg === "--wake-ms" && argv[i + 1]) options.wakeMs = Math.max(0, Number(argv[++i]) || 0)
    else if (arg === "--mv" && argv[i + 1]) options.mv = Number(argv[++i]) || 3990
    else if (arg === "--charge" && argv[i + 1]) options.charge = argv[++i]
  }
  return options
}

function mvToPercent(mv) {
  const curve = [
    [4200, 100], [4000, 85], [3900, 75], [3800, 60],
    [3700, 40], [3600, 20], [3500, 10], [3400, 5], [3300, 0],
  ]
  if (mv >= curve[0][0]) return 100
  if (mv <= curve[curve.length - 1][0]) return 0
  for (let i = 1; i < curve.length; i += 1) {
    if (mv >= curve[i][0]) {
      const [hiMv, hiPc] = curve[i - 1]
      const [loMv, loPc] = curve[i]
      return Math.floor(loPc + (mv - loMv) * (hiPc - loPc) / (hiMv - loMv))
    }
  }
  return 0
}

function makeThumbRgb565(width, height, seed = 1) {
  const buf = Buffer.allocUnsafe(width * height * 2)
  const palette = [0x0000, 0xffff, 0xffe0, 0xf800, 0x001f, 0x07e0]
  for (let y = 0; y < height; y += 1) {
    const band = Math.floor((y / height) * 6 + seed) % palette.length
    const color = palette[band]
    const lo = color & 0xff
    const hi = (color >> 8) & 0xff
    for (let x = 0; x < width; x += 1) {
      const idx = (y * width + x) * 2
      const stripe = ((Math.floor(x / 48) + Math.floor(y / 48)) % 7 === 0) ? 0xffff : color
      buf[idx] = stripe & 0xff
      buf[idx + 1] = (stripe >> 8) & 0xff
      void lo
      void hi
    }
  }
  return buf
}

function makeThumbLth2(width, height, seed = 1) {
  const palette = [0x0000, 0xffff, 0xffe0, 0xf800, 0x001f, 0x07e0]
  const indices = Buffer.allocUnsafe(width * height)
  for (let y = 0; y < height; y += 1) {
    const band = Math.floor((y / height) * 6 + seed) % palette.length
    for (let x = 0; x < width; x += 1) {
      indices[y * width + x] = ((Math.floor(x / 48) + Math.floor(y / 48)) % 7 === 0) ? 1 : band
    }
  }
  const compressed = zlib.deflateSync(indices)
  const out = Buffer.alloc(260 + compressed.length)
  out.write("LTH2", 0, "ascii")
  out.writeUInt16LE(width, 4)
  out.writeUInt16LE(height, 6)
  for (let i = 0; i < palette.length; i += 1) out.writeUInt16LE(palette[i], 8 + i * 2)
  compressed.copy(out, 260)
  return out
}

function createSimulator(options = {}) {
  const cfg = { port: 8080, host: "127.0.0.1", proxy: "", wakeMs: 1200, mv: 3990, charge: "idle", ...options }
  const state = {
    id: "38:44:be:cf:25:88",
    mv: cfg.mv,
    charge: cfg.charge,
    temperature: 25.6,
    humidity: 42.0,
    ssid: "LumenLab-2.4G",
    standbyMode: 1,
    wifiActive: false,
    wifiConnected: false,
    wifiWakeTimer: null,
    wifiIdleTimer: null,
    transferSeq: 1,
    transfers: new Map(),
    playlist: {
      enabled: true,
      minutes: 15,
      order: ["weather.bin", "Film 1.bin", "Film 2.bin"],
      photos: {
        "weather.bin": { enabled: true, minutes: 0 },
        "Film 1.bin": { enabled: true, minutes: 0 },
        "Film 2.bin": { enabled: true, minutes: 30 },
      },
      weather: {
        configured: true,
        enabled: true,
        minutes: 0,
        hours: 6,
        latitude: 31.23,
        longitude: 121.47,
        last_result: "ok",
        last_update: Math.floor(Date.now() / 1000) - 180,
      },
    },
    frames: [
      { id: "weather.bin", bytes: 960012, modified: Math.floor(Date.now() / 1000) - 600 },
      { id: "Film 1.bin", bytes: 286882, modified: Math.floor(Date.now() / 1000) - 400 },
      { id: "Film 2.bin", bytes: 294120, modified: Math.floor(Date.now() / 1000) - 200 },
    ],
  }

  function currentPercent() {
    return mvToPercent(state.mv)
  }

  function currentLevel() {
    if (state.charge === "charging" || state.charge === "full") return "normal"
    const p = currentPercent()
    if (p <= 5) return "shutdown"
    if (p <= 20) return "protect"
    return "normal"
  }

  function effectiveIp() {
    const addr = server.address()
    const actualPort = (addr && typeof addr === "object" && addr.port) || cfg.port
    return actualPort === 8080 ? cfg.host : `${cfg.host}:${actualPort}`
  }

  function touchWifiIdle() {
    clearTimeout(state.wifiIdleTimer)
    if (!state.wifiActive || state.charge !== "idle") return
    const ms = state.wifiConnected ? (currentLevel() === "protect" ? 3000 : 10000) : 30000
    state.wifiIdleTimer = setTimeout(() => {
      state.wifiActive = false
      state.wifiConnected = false
    }, ms)
    if (state.wifiIdleTimer.unref) state.wifiIdleTimer.unref()
  }

  function wakeWifi() {
    state.wifiActive = true
    if (!state.wifiConnected && !state.wifiWakeTimer) {
      if (cfg.wakeMs === 0) {
        state.wifiConnected = true
        touchWifiIdle()
      } else {
        state.wifiWakeTimer = setTimeout(() => {
          state.wifiWakeTimer = null
          if (state.wifiActive) {
            state.wifiConnected = true
            touchWifiIdle()
          }
        }, cfg.wakeMs)
        if (state.wifiWakeTimer.unref) state.wifiWakeTimer.unref()
      }
    }
    touchWifiIdle()
  }

  function wifiJson() {
    return {
      configured: Boolean(state.ssid),
      connected: state.wifiConnected,
      active: state.wifiActive,
      ssid: state.ssid,
      ip: state.wifiConnected ? effectiveIp() : "",
      reason: 0,
      standby: state.standbyMode !== 0,
      standby_mode: state.standbyMode,
    }
  }

  function statusJson() {
    return {
      phase: "idle",
      ready: true,
      pending_verify: false,
      project: "LumenFolio",
      version: "app-sim-0.4.0",
      image_id: "0".repeat(64),
      running_partition: "factory",
      boot_partition: "factory",
      update_partition: "ota_0",
      capacity: 4194304,
      received: 0,
      total: 0,
      last_error: "",
      id: state.id,
      battery_mv: state.mv,
      battery_percent: currentPercent(),
      charge: state.charge,
      temperature_c: state.temperature,
      humidity_pct: state.humidity,
    }
  }

  function sendJson(res, status, data) {
    const body = Buffer.from(JSON.stringify(data), "utf8")
    res.writeHead(status, {
      "Content-Type": "application/json; charset=utf-8",
      "Content-Length": body.length,
      "Cache-Control": "no-store",
    })
    res.end(body)
  }

  function readBody(req) {
    return new Promise((resolve, reject) => {
      const chunks = []
      req.on("data", (chunk) => chunks.push(chunk))
      req.on("end", () => resolve(Buffer.concat(chunks)))
      req.on("error", reject)
    })
  }

  function proxyRequest(req, res, targetBase) {
    const target = new URL(req.url, targetBase)
    const upstream = http.request(target, { method: req.method, headers: req.headers }, (upRes) => {
      res.writeHead(upRes.statusCode || 502, upRes.headers)
      upRes.pipe(res)
    })
    upstream.on("error", (err) => {
      res.writeHead(502, { "Content-Type": "text/plain; charset=utf-8" })
      res.end(`proxy failed: ${err.message}`)
    })
    req.pipe(upstream)
  }

  const server = http.createServer(async (req, res) => {
    if (cfg.proxy) {
      proxyRequest(req, res, cfg.proxy)
      return
    }
    const url = new URL(req.url, `http://${cfg.host}:${cfg.port}`)
    const path = url.pathname

    if (req.method === "GET" && path === "/ota/status") {
      return sendJson(res, 200, statusJson())
    }
    if (req.method === "GET" && path === "/wifi") {
      if (state.wifiConnected) touchWifiIdle()
      return sendJson(res, 200, wifiJson())
    }
    if (req.method === "POST" && path === "/wifi") {
      const raw = (await readBody(req)).toString("utf8")
      if (raw === "action=wake") {
        wakeWifi()
        return sendJson(res, 200, wifiJson())
      }
      if (/^standby=[012]$/.test(raw)) {
        state.standbyMode = Number(raw.slice(8))
        return sendJson(res, 200, wifiJson())
      }
      const params = new URLSearchParams(raw)
      if (params.has("ssid")) {
        state.ssid = params.get("ssid") || state.ssid
        wakeWifi()
        return sendJson(res, 200, { ok: true, ssid: state.ssid })
      }
      res.writeHead(400)
      return res.end("bad wifi body")
    }
    if (req.method === "POST" && path === "/clock") {
      await readBody(req)
      res.writeHead(200, { "Content-Type": "text/plain" })
      return res.end("ok")
    }
    if (req.method === "GET" && path === "/frames/storage") {
      const used = state.frames.reduce((sum, item) => sum + item.bytes, 0)
      return sendJson(res, 200, { sd: { used_bytes: used, total_bytes: 32000000000 } })
    }
    if (req.method === "GET" && path === "/widgets") {
      const widgets = state.frames
        .filter((item) => item.id === "weather.bin" ||
          /^LF-(calendar|memo|countdown)(?:-\d{13})?\.bin$/i.test(item.id))
        .map((item) => {
          const weather = item.id.toLowerCase() === "weather.bin"
          const rule = weather ? state.playlist.weather : state.playlist.photos[item.id]
          const template = /^LF-(calendar|memo|countdown)\.bin$/i.test(item.id)
          const kind = weather ? "weather"
            : /memo/i.test(item.id) ? "memo"
              : /countdown/i.test(item.id) ? "countdown" : "calendar"
          const hasUserContent = weather
            ? Boolean(state.playlist.weather && (state.playlist.weather.configured || state.playlist.weather.location_configured))
            : !template
          return {
            id: item.id,
            name: item.id,
            kind,
            exists: true,
            has_user_content: hasUserContent,
            registered: Boolean(rule),
            enabled: Boolean(rule && rule.enabled),
            carousel: Boolean(rule && rule.enabled && state.playlist.enabled && hasUserContent),
            minutes: rule && Number.isFinite(rule.minutes) ? rule.minutes : 0,
            revision: "",
          }
        })
      return sendJson(res, 200, { available: true, widgets })
    }
    if (req.method === "GET" && path === "/widget") {
      const id = url.searchParams.get("id") || ""
      if (!/^LF-(calendar|memo|countdown)(?:-\d{13})?\.bin$/i.test(id)) {
        res.writeHead(404)
        return res.end("widget not found")
      }
      const kind = /memo/i.test(id) ? "memo" : /countdown/i.test(id) ? "countdown" : "calendar"
      return sendJson(res, 200, { kind, title: "", body: "", target: 0 })
    }
    if (req.method === "POST" && path === "/widget/register") {
      const id = url.searchParams.get("id") || ""
      if (!/^LF-(calendar|memo|countdown)(?:-\d{13})?\.bin$/i.test(id)) {
        res.writeHead(404)
        return res.end("widget not found")
      }
      if (!state.playlist.photos[id]) state.playlist.photos[id] = { enabled: true, minutes: 0 }
      return sendJson(res, 200, { registered: true })
    }
    if (req.method === "DELETE" && path === "/widget") {
      const id = url.searchParams.get("id") || ""
      if (/^LF-(calendar|memo|countdown)\.bin$/i.test(id) || id.toLowerCase() === "weather.bin") {
        res.writeHead(409)
        return res.end("system widget")
      }
      state.frames = state.frames.filter((item) => item.id !== id)
      delete state.playlist.photos[id]
      state.playlist.order = state.playlist.order.filter((name) => name !== id)
      res.writeHead(204)
      return res.end()
    }
    if (req.method === "GET" && path === "/frames") {
      return sendJson(res, 200, { available: true, frames: state.frames, next: "" })
    }
    if (req.method === "GET" && path === "/frame/thumb") {
      const scale = Math.max(1, Number(url.searchParams.get("scale") || 2))
      const id = url.searchParams.get("id") || ""
      const format = url.searchParams.get("format") || ""
      const width = Math.floor(1200 / scale)
      const height = Math.floor(1600 / scale)
      const seed = Math.max(1, state.frames.findIndex((item) => item.id === id) + 1)
      const buf = format === "lth2" && scale === 2
        ? makeThumbLth2(width, height, seed)
        : makeThumbRgb565(width, height, seed)
      res.writeHead(200, { "Content-Type": "application/octet-stream", "Content-Length": buf.length })
      return res.end(buf)
    }
    if (req.method === "POST" && path === "/frame/display") {
      res.writeHead(202, { "Content-Type": "text/plain" })
      return res.end("accepted")
    }
    if (req.method === "DELETE" && path === "/frame") {
      const id = url.searchParams.get("id")
      state.frames = state.frames.filter((item) => item.id !== id)
      res.writeHead(204)
      return res.end()
    }
    if (req.method === "POST" && (path === "/frame/transfer" || path === "/widget")) {
      const body = await readBody(req)
      const id = url.searchParams.get("id") || `Film ${state.frames.length + 1}.bin`
      const now = Math.floor(Date.now() / 1000)
      const existing = state.frames.find((item) => item.id === id)
      if (existing) {
        existing.bytes = body.length
        existing.modified = now
      } else {
        state.frames.push({ id, bytes: body.length, modified: now })
      }
      const tid = state.transferSeq++
      state.transfers.set(String(tid), { stage: "done", message: "已写到仿真屏幕" })
      if (path === "/widget") {
        if (!state.playlist.photos[id]) state.playlist.photos[id] = { enabled: true, minutes: 0 }
        return sendJson(res, 202, {
          id: tid, queued: true, registered: true,
          enabled: state.playlist.photos[id].enabled, minutes: state.playlist.photos[id].minutes,
          carousel: Boolean(state.playlist.enabled && state.playlist.photos[id].enabled),
        })
      }
      return sendJson(res, 202, { id: tid })
    }
    if (req.method === "GET" && path === "/frame/transfer") {
      const tid = url.searchParams.get("id") || ""
      const item = state.transfers.get(tid) || { stage: "done", message: "已写到仿真屏幕" }
      return sendJson(res, 200, item)
    }
    if (req.method === "GET" && path === "/playlist") {
      return sendJson(res, 200, state.playlist)
    }
    if (req.method === "POST" && path === "/playlist") {
      const body = JSON.parse((await readBody(req)).toString("utf8") || "{}")
      if (Array.isArray(body.order)) state.playlist.order = body.order
      if (!body.id && typeof body.enabled === "boolean") state.playlist.enabled = body.enabled
      if (!body.id && typeof body.minutes === "number") state.playlist.minutes = body.minutes
      if (body.id === "@weather") Object.assign(state.playlist.weather, body)
      else if (body.id) state.playlist.photos[body.id] = { enabled: Boolean(body.enabled), minutes: Number(body.minutes || 0) }
      return sendJson(res, 200, state.playlist)
    }
    if (req.method === "POST" && path === "/weather") {
      res.writeHead(202)
      return res.end()
    }
    if (req.method === "GET" && path === "/console") {
      const cmd = (url.searchParams.get("cmd") || "status").trim()
      if (cmd.startsWith("sim ")) {
        for (const pair of cmd.slice(4).split(/\s+/)) {
          const [k, v] = pair.split("=")
          if (k === "mv" && Number.isFinite(Number(v))) state.mv = Number(v)
          if (k === "charge" && v) state.charge = v
          if (k === "wifi" && v === "sleep") {
            state.wifiActive = false
            state.wifiConnected = false
          }
        }
      }
      const text = [
        `wake=sim rst=1 display=idle frames=${state.frames.length} plugged=${state.charge === "idle" ? 0 : 1} usb=0`,
        `battery=${state.mv}mV ${currentPercent()}% ${state.charge} level=${currentLevel()} standby=${state.standbyMode}`,
        `env=${state.temperature.toFixed(1)}C ${state.humidity.toFixed(1)}%RH`,
      ].join("\n") + "\n"
      res.writeHead(200, { "Content-Type": "text/plain; charset=utf-8" })
      return res.end(text)
    }

    res.writeHead(404, { "Content-Type": "text/plain; charset=utf-8" })
    res.end("not found")
  })

  return { server, state, wakeWifi, statusJson, wifiJson }
}

if (require.main === module) {
  const opts = parseArgs(process.argv.slice(2))
  const sim = createSimulator(opts)
  sim.server.listen(opts.port, opts.host, () => {
    console.log(`[frame-sim] listening on http://${opts.host}:${opts.port}${opts.proxy ? ` -> proxy ${opts.proxy}` : ""}`)
    console.log("[frame-sim] 微信开发者工具在「连接设备 -> 配对其他相框」中即可发现虚拟蓝牙并全链路仿真")
    if (process.stdin.isTTY && !opts.proxy) {
      console.log("[frame-sim] 终端命令：mv=3450 | charge=charging | charge=idle | wifi=sleep | status")
      process.stdin.setEncoding("utf8")
      process.stdin.on("data", (line) => {
        for (const token of line.trim().split(/\s+/)) {
          const [k, v] = token.split("=")
          if (k === "mv" && Number.isFinite(Number(v))) sim.state.mv = Number(v)
          else if (k === "charge" && v) sim.state.charge = v
          else if (k === "wifi" && v === "sleep") {
            sim.state.wifiActive = false
            sim.state.wifiConnected = false
          }
        }
        console.log("[frame-sim] state:", sim.statusJson().battery_mv + "mV", sim.statusJson().battery_percent + "%", sim.statusJson().charge, "wifi=" + sim.state.wifiConnected)
      })
    }
  })
}

module.exports = { createSimulator }
