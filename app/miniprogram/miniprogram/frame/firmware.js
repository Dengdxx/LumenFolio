const release = require("./firmware-manifest")
const { inspectFirmware } = require("./protocol")
const { inflateZlib } = require("./zlib")
const { sha256 } = require("./sha256")

/** 只向已知硬件推送正式版。早期 Board1 没有 hardware 和 build 字段。 */
function updateInfo(status, target = release) {
  const current = status?.version
  const targetLabel = target.name || target.version
  if (!current) return { label: "等待读取相框版本" }
  if (status.pending_verify) return { label: "正在验证新固件" }
  if (status.project !== target.project || (status.hardware && status.hardware !== target.hardware)) {
    return { label: "此固件不适用于当前相框" }
  }
  const parsed = /^(\d+)\.(\d+)\.(\d+)(?:-([\w.-]+))?$/.exec(current)
  if (!parsed) return { label: "无法识别当前版本" }
  const parts = target.version.split(".").map(Number)
  const difference = parts.map((part, index) => part - Number(parsed[index + 1])).find(value => value !== 0)
  if (difference < 0) return { label: "相框版本高于内置版本" }
  if (status.image_id === target.imageId || (!difference && !parsed[4])) return { label: "已是最新版本" }
  if (!status.hardware && (target.hardware !== "Board1" || !/^0\.[0-3]\./.test(current))) {
    return { label: "无法确认硬件型号" }
  }
  if (status.build != null && (!Number.isSafeInteger(status.build) || status.build >= target.build)) {
    return { label: "当前构建无需升级" }
  }
  if (status.capacity && status.capacity < target.size) return { label: "相框升级分区空间不足" }
  return { available: true, label: "发现新版本 " + targetLabel }
}

/** 分包只在确认安装后加载；构建标识与完整镜像摘要均须匹配发布清单。 */
function unpack(first, second) {
  const compressed = wx.base64ToArrayBuffer(first + second)
  const bytes = inflateZlib(compressed, release.size)
  if (bytes.length !== release.size || bytes.buffer.byteLength !== release.size ||
      sha256(bytes.buffer) !== release.sha256) throw new Error("固件完整性校验失败，请重新打开小程序")
  const image = inspectFirmware(bytes.buffer)
  if (image.version !== release.version || image.imageId !== release.imageId) {
    throw new Error("固件与发布清单不一致")
  }
  return bytes.buffer
}

async function loadFirmware() {
  let parts
  try {
    parts = await Promise.all([require.async("../ota-a/image.js"), require.async("../ota-b/image.js")])
  } catch (error) {
    throw new Error("无法加载固件分包，请检查手机网络并更新微信后重试")
  }
  return unpack(...parts)
}

module.exports = { release, updateInfo, unpack, loadFirmware }
