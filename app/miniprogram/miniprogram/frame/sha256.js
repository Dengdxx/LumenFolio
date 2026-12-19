// 只读 ArrayBuffer，按块处理，避免为整份固件再分配一份带填充的副本。
const constants = [
  0x428a2f98, 0x71374491, 0xb5c0fbcf, 0xe9b5dba5, 0x3956c25b, 0x59f111f1, 0x923f82a4, 0xab1c5ed5,
  0xd807aa98, 0x12835b01, 0x243185be, 0x550c7dc3, 0x72be5d74, 0x80deb1fe, 0x9bdc06a7, 0xc19bf174,
  0xe49b69c1, 0xefbe4786, 0x0fc19dc6, 0x240ca1cc, 0x2de92c6f, 0x4a7484aa, 0x5cb0a9dc, 0x76f988da,
  0x983e5152, 0xa831c66d, 0xb00327c8, 0xbf597fc7, 0xc6e00bf3, 0xd5a79147, 0x06ca6351, 0x14292967,
  0x27b70a85, 0x2e1b2138, 0x4d2c6dfc, 0x53380d13, 0x650a7354, 0x766a0abb, 0x81c2c92e, 0x92722c85,
  0xa2bfe8a1, 0xa81a664b, 0xc24b8b70, 0xc76c51a3, 0xd192e819, 0xd6990624, 0xf40e3585, 0x106aa070,
  0x19a4c116, 0x1e376c08, 0x2748774c, 0x34b0bcb5, 0x391c0cb3, 0x4ed8aa4a, 0x5b9cca4f, 0x682e6ff3,
  0x748f82ee, 0x78a5636f, 0x84c87814, 0x8cc70208, 0x90befffa, 0xa4506ceb, 0xbef9a3f7, 0xc67178f2,
]

function rotate(x, n) {
  return (x >>> n) | (x << (32 - n))
}

/** 计算完整固件 SHA-256，区别于镜像描述中的 ELF 构建标识。 */
function sha256(buffer) {
  const state = new Uint32Array([0x6a09e667, 0xbb67ae85, 0x3c6ef372, 0xa54ff53a,
    0x510e527f, 0x9b05688c, 0x1f83d9ab, 0x5be0cd19])
  const words = new Uint32Array(64)
  const input = new DataView(buffer)
  const end = buffer.byteLength - buffer.byteLength % 64
  const tail = new Uint8Array(buffer.byteLength - end < 56 ? 64 : 128)
  tail.set(new Uint8Array(buffer, end))
  tail[buffer.byteLength - end] = 128
  const last = new DataView(tail.buffer)
  last.setUint32(tail.length - 8, Math.floor(buffer.byteLength / 0x20000000))
  last.setUint32(tail.length - 4, buffer.byteLength * 8)
  for (let offset = 0; offset < end + tail.length; offset += 64) {
    for (let i = 0; i < 16; i++) {
      const index = offset + 4 * i
      words[i] = index < end ? input.getUint32(index) : last.getUint32(index - end)
    }
    for (let i = 16; i < 64; i++) {
      const x = words[i - 15], y = words[i - 2]
      const s0 = rotate(x, 7) ^ rotate(x, 18) ^ (x >>> 3)
      const s1 = rotate(y, 17) ^ rotate(y, 19) ^ (y >>> 10)
      words[i] = words[i - 16] + s0 + words[i - 7] + s1
    }
    let [a, b, c, d, e, f, g, h] = state
    for (let i = 0; i < 64; i++) {
      const sigma1 = rotate(e, 6) ^ rotate(e, 11) ^ rotate(e, 25)
      const sigma0 = rotate(a, 2) ^ rotate(a, 13) ^ rotate(a, 22)
      const temp1 = h + sigma1 + ((e & f) ^ (~e & g)) + constants[i] + words[i]
      const temp2 = sigma0 + ((a & b) ^ (a & c) ^ (b & c))
      h = g
      g = f
      f = e
      e = (d + temp1) | 0
      d = c
      c = b
      b = a
      a = (temp1 + temp2) | 0
    }
    const block = [a, b, c, d, e, f, g, h]
    for (let i = 0; i < 8; i++) state[i] += block[i]
  }
  return Array.from(state, word => word.toString(16).padStart(8, "0")).join("")
}

module.exports = { sha256 }
