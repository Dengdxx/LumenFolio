const MAX_QUERY_BYTES = 96
const PLACE_LIMIT = 8
const MAX_LOOKUP_DISTANCE_KM = 300
const EARTH_RADIUS_KM = 6371
const ADMIN_SUFFIX = /(?:特别行政区|自治区|自治州|自治县|新区|地区|市|区|县|旗|盟)$/
const ALL_ADMIN_SUFFIXES = /(?:特别行政区|自治区|自治州|自治县|新区|地区|市|区|县|旗|盟)/g
const MUNICIPALITIES = new Set(["北京", "上海", "天津", "重庆"])

let cachedCities = null

function utf8Length(value) {
  let bytes = 0
  for (const char of Array.from(String(value))) {
    const code = char.codePointAt(0)
    bytes += code <= 0x7f ? 1 : code <= 0x7ff ? 2 : code <= 0xffff ? 3 : 4
  }
  return bytes
}

function roundCoordinate(value) {
  return Number(Number(value).toFixed(2))
}

function validCoordinate(latitude, longitude) {
  return Number.isFinite(latitude) && Number.isFinite(longitude) &&
    Math.abs(latitude) <= 90 && Math.abs(longitude) <= 180
}

function compactText(value) {
  return String(value || "").trim().toLowerCase().replace(/[\s'’·,，.。\-]/g, "")
}

function stripAdminSuffix(value) {
  let current = value
  let previous = ""
  while (current !== previous && current.length > 1) {
    previous = current
    current = current.replace(ADMIN_SUFFIX, "")
  }
  return current || value
}

function flattenAdminSuffixes(value) {
  return value.replace(ALL_ADMIN_SUFFIXES, "")
}

function distanceKm(latitudeA, longitudeA, latitudeB, longitudeB) {
  const toRadians = (value) => value * Math.PI / 180
  const latA = toRadians(latitudeA)
  const latB = toRadians(latitudeB)
  const deltaLat = toRadians(latitudeB - latitudeA)
  const deltaLon = toRadians(longitudeB - longitudeA)
  const haversine = Math.sin(deltaLat / 2) ** 2 +
    Math.cos(latA) * Math.cos(latB) * Math.sin(deltaLon / 2) ** 2
  return 2 * EARTH_RADIUS_KM * Math.asin(Math.min(1, Math.sqrt(haversine)))
}

function exactMatchPriority(item) {
  const municipality = item.provinceCore === item.cityCore && MUNICIPALITIES.has(item.cityCore)
  if (municipality) return item.nameCore === item.cityCore ? 0 : 1
  return item.cityCore === item.nameCore ? 2 : 3
}

function loadCityIndex() {
  if (cachedCities) return cachedCities
  const packed = require("./china-cities")
  cachedCities = String(packed || "").split("\n").filter(Boolean).map((line, order) => {
    const parts = line.split("|")
    if (parts.length < 6) return null
    const [province, city, name, rawLatitude, rawLongitude, english] = parts
    const latitude = Number(rawLatitude)
    const longitude = Number(rawLongitude)
    if (!province || !city || !name || !validCoordinate(latitude, longitude)) return null
    const provinceKey = compactText(province)
    const cityKey = compactText(city)
    const nameKey = compactText(name)
    const provinceCore = stripAdminSuffix(provinceKey)
    const cityCore = stripAdminSuffix(cityKey)
    const nameCore = stripAdminSuffix(nameKey)
    return {
      province, city, name, latitude, longitude, order,
      provinceCore, cityCore, nameKey, nameCore,
      english: compactText(english),
      combined: `${provinceCore}${cityCore}${nameCore}`,
    }
  }).filter(Boolean)
  return cachedCities
}

function queryText(value) {
  const query = String(value || "").trim()
  if (!query) throw new Error("请输入城市名称。")
  if (/[\u0000-\u001f\u007f]/.test(query)) throw new Error("城市名称包含无效字符，请重新输入。")
  if (utf8Length(query) > MAX_QUERY_BYTES) throw new Error("城市名称过长，请缩短后重试。")
  return query
}

async function searchCity(value) {
  const query = queryText(value)
  const queryRaw = compactText(query)
  const queryCore = stripAdminSuffix(queryRaw)
  const queryFlat = flattenAdminSuffixes(queryRaw)
  const cities = loadCityIndex()
  const ranked = []
  for (const item of cities) {
    let rank = -1
    if (item.nameKey === queryRaw || item.nameCore === queryCore ||
        (item.english && item.english === queryRaw)) {
      rank = 0
    } else if (item.nameKey.startsWith(queryRaw) ||
        (queryCore.length >= 2 && item.nameCore.startsWith(queryCore)) ||
        (item.english && queryRaw.length >= 2 && item.english.startsWith(queryRaw))) {
      rank = 1
    } else if (queryFlat.length >= 2 && item.combined.includes(queryFlat)) {
      rank = 2
    } else if (queryCore.length >= 2 && item.combined.includes(queryCore)) {
      rank = 3
    } else if (queryCore.length >= 2 &&
        (item.nameCore.includes(queryCore) || (item.english && item.english.includes(queryRaw)))) {
      rank = 4
    } else if (queryCore.length >= 2 &&
        (item.provinceCore === queryCore || item.cityCore === queryCore)) {
      rank = 5
    }
    if (rank >= 0) {
      ranked.push({
        item,
        rank,
        priority: rank === 0 ? exactMatchPriority(item) : 4,
      })
    }
  }
  ranked.sort((left, right) =>
    left.rank - right.rank ||
    left.priority - right.priority ||
    left.item.order - right.item.order)
  const results = []
  const seen = new Set()
  for (const { item } of ranked) {
    const key = `${item.province}|${item.city}|${item.name}|${item.latitude}|${item.longitude}`
    if (seen.has(key)) continue
    seen.add(key)
    results.push({
      province: item.province,
      city: item.city,
      name: item.name,
      latitude: item.latitude,
      longitude: item.longitude,
    })
    if (results.length >= PLACE_LIMIT) break
  }
  return results
}

async function lookupPlace(latitude, longitude) {
  const requested = {
    latitude: roundCoordinate(Number(latitude)),
    longitude: roundCoordinate(Number(longitude)),
  }
  if (!validCoordinate(requested.latitude, requested.longitude)) {
    throw new Error("定位结果无效，请重新获取位置。")
  }
  const { isInsideChina } = require("./china-boundary")
  if (!isInsideChina(requested.latitude, requested.longitude)) {
    throw new Error("当前位置不在中国境内，请手动输入中国城市名称。")
  }
  const cities = loadCityIndex()
  let nearest = null
  let nearestDistance = Infinity
  for (const item of cities) {
    const distance = distanceKm(
      requested.latitude, requested.longitude,
      item.latitude, item.longitude,
    )
    if (distance < nearestDistance) {
      nearest = item
      nearestDistance = distance
    }
  }
  if (!nearest || nearestDistance > MAX_LOOKUP_DISTANCE_KM) {
    throw new Error("当前位置附近没有可用的中国城市记录，请手动输入城市名称。")
  }
  return {
    province: nearest.province,
    city: nearest.city,
    name: nearest.name,
    latitude: requested.latitude,
    longitude: requested.longitude,
  }
}

module.exports = {
  MAX_LOOKUP_DISTANCE_KM,
  MAX_QUERY_BYTES,
  lookupPlace,
  searchCity,
}
