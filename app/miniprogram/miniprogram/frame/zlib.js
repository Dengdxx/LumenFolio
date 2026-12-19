/**
 * 轻量纯 JS RFC 1950 (zlib) 压缩实现，供小程序将 960 KiB EPD1 帧压缩为固件原生支持的 EPD2。
 * 采用 32 KiB 滑窗哈希链 LZ77 + 动态霍夫曼分块编码，零外部依赖。
 */

const LENGTH_BASE = [
  3, 4, 5, 6, 7, 8, 9, 10, 11, 13, 15, 17, 19, 23, 27, 31,
  35, 43, 51, 59, 67, 83, 99, 115, 131, 163, 195, 227, 258,
]
const LENGTH_EXTRA = [
  0, 0, 0, 0, 0, 0, 0, 0, 1, 1, 1, 1, 2, 2, 2, 2,
  3, 3, 3, 3, 4, 4, 4, 4, 5, 5, 5, 5, 0,
]
const DIST_BASE = [
  1, 2, 3, 4, 5, 7, 9, 13, 17, 25, 33, 49, 65, 97, 129, 193,
  257, 385, 513, 769, 1025, 1537, 2049, 3073, 4097, 6145, 8193, 12289, 16385, 24577,
]
const DIST_EXTRA = [
  0, 0, 0, 0, 1, 1, 2, 2, 3, 3, 4, 4, 5, 5, 6, 6,
  7, 7, 8, 8, 9, 9, 10, 10, 11, 11, 12, 12, 13, 13,
]
const CL_ORDER = [16, 17, 18, 0, 8, 7, 9, 6, 10, 5, 11, 4, 12, 3, 13, 2, 14, 1, 15]

const LENGTH_CODE = new Uint8Array(259)
for (let code = 0; code < LENGTH_BASE.length; code += 1) {
  const start = LENGTH_BASE[code]
  const end = code === 28 ? 258 : LENGTH_BASE[code + 1] - 1
  for (let len = start; len <= end; len += 1) LENGTH_CODE[len] = code
}
const DIST_CODE = new Uint8Array(32769)
for (let code = 0; code < DIST_BASE.length; code += 1) {
  const start = DIST_BASE[code]
  const end = code === 29 ? 32768 : DIST_BASE[code + 1] - 1
  for (let dist = start; dist <= end; dist += 1) DIST_CODE[dist] = code
}

function reverseBits(value, length) {
  let out = 0
  for (let i = 0; i < length; i += 1) {
    out = (out << 1) | (value & 1)
    value >>>= 1
  }
  return out
}

/** 按符号频次构建长度受限（<= maxBits）的规范霍夫曼表。 */
function buildHuffman(freqs, maxBits) {
  const count = freqs.length
  const lengths = new Uint8Array(count)
  const items = []
  for (let s = 0; s < count; s += 1) {
    if (freqs[s] > 0) items.push({ s, f: freqs[s], d: 0 })
  }
  if (items.length === 0) {
    lengths[0] = 1
  } else if (items.length === 1) {
    lengths[items[0].s] = 1
  } else {
    // Package-Merge（简化回退）：先建标准霍夫曼树，若超 maxBits 则按比例抬高最小频次重算，确保严格 <= maxBits 且符合 Kraft 不等式。
    for (let bump = 0; bump < 16; bump += 1) {
      const floor = bump === 0 ? 1 : (1 << bump)
      const nodes = items.map((item) => ({ sym: item.s, freq: Math.max(item.f, floor), left: null, right: null }))
      while (nodes.length > 1) {
        nodes.sort((a, b) => a.freq - b.freq)
        const left = nodes.shift()
        const right = nodes.shift()
        nodes.push({ sym: -1, freq: left.freq + right.freq, left, right })
      }
      lengths.fill(0)
      let overflow = false
      const walk = (node, depth) => {
        if (node.sym >= 0) {
          if (depth > maxBits) overflow = true
          lengths[node.sym] = depth
          return
        }
        walk(node.left, depth + 1)
        walk(node.right, depth + 1)
      }
      walk(nodes[0], 0)
      if (!overflow) break
    }
  }

  const blCount = new Uint16Array(maxBits + 1)
  for (let s = 0; s < count; s += 1) {
    if (lengths[s]) blCount[lengths[s]] += 1
  }
  const nextCode = new Uint16Array(maxBits + 1)
  let code = 0
  for (let bits = 1; bits <= maxBits; bits += 1) {
    code = (code + blCount[bits - 1]) << 1
    nextCode[bits] = code
  }
  const codes = new Uint16Array(count)
  for (let s = 0; s < count; s += 1) {
    const len = lengths[s]
    if (len > 0) {
      codes[s] = reverseBits(nextCode[len], len)
      nextCode[len] += 1
    }
  }
  return { lengths, codes }
}

class BitWriter {
  constructor(capacity) {
    this.buf = new Uint8Array(capacity)
    this.pos = 0
    this.acc = 0
    this.bits = 0
  }

  ensure(extra) {
    if (this.pos + extra <= this.buf.length) return
    const next = new Uint8Array(Math.max(this.buf.length * 2, this.pos + extra + 4096))
    next.set(this.buf.subarray(0, this.pos))
    this.buf = next
  }

  write(value, length) {
    this.acc |= value << this.bits
    this.bits += length
    if (this.bits >= 8) this.ensure(4)
    while (this.bits >= 8) {
      this.buf[this.pos++] = this.acc & 0xff
      this.acc >>>= 8
      this.bits -= 8
    }
  }

  flushByte() {
    if (this.bits > 0) {
      this.ensure(1)
      this.buf[this.pos++] = this.acc & 0xff
      this.acc = 0
      this.bits = 0
    }
  }
}

function encodeRleTree(lengths, maxLen) {
  const out = []
  let i = 0
  while (i < maxLen) {
    const cur = lengths[i]
    let run = 1
    while (i + run < maxLen && lengths[i + run] === cur) run += 1
    const nextI = i + run
    if (cur === 0) {
      while (run > 0) {
        if (run >= 11) {
          const take = Math.min(run, 138)
          out.push([18, take - 11, 7])
          run -= take
        } else if (run >= 3) {
          const take = Math.min(run, 10)
          out.push([17, take - 3, 3])
          run -= take
        } else {
          out.push([0, 0, 0])
          run -= 1
        }
      }
    } else {
      out.push([cur, 0, 0])
      run -= 1
      while (run > 0) {
        if (run >= 3) {
          const take = Math.min(run, 6)
          out.push([16, take - 3, 2])
          run -= take
        } else {
          out.push([cur, 0, 0])
          run -= 1
        }
      }
    }
    i = nextI
  }
  return out
}

function adler32(data) {
  let s1 = 1
  let s2 = 0
  const n = data.length
  for (let i = 0; i < n; ) {
    const end = i + 5552 < n ? i + 5552 : n
    while (i + 3 < end) {
      s1 += data[i]; s2 += s1
      s1 += data[i + 1]; s2 += s1
      s1 += data[i + 2]; s2 += s1
      s1 += data[i + 3]; s2 += s1
      i += 4
    }
    while (i < end) {
      s1 += data[i++]
      s2 += s1
    }
    s1 %= 65521
    s2 %= 65521
  }
  return ((s2 << 16) | s1) >>> 0
}

/**
 * 将输入字节流压缩为 RFC 1950 zlib 流。
 * @param {Uint8Array} src
 * @returns {Uint8Array}
 */
function deflateZlib(src) {
  const len = src.length
  const bw = new BitWriter(Math.max(64, (len >> 1) + 1024))
  bw.buf[0] = 0x78
  bw.buf[1] = 0x9c
  bw.pos = 2

  if (len === 0) {
    bw.write(1, 1)
    bw.write(1, 2)
    bw.write(0, 7)
    bw.flushByte()
  } else {
    const HASH_BITS = 15
    const HASH_SIZE = 1 << HASH_BITS
    const HASH_MASK = HASH_SIZE - 1
    const head = new Int32Array(HASH_SIZE).fill(-1)
    const prev = new Int32Array(32768)
    const BLOCK_LIMIT = 65536
    const syms = new Uint16Array(BLOCK_LIMIT + 4)
    const dists = new Uint16Array(BLOCK_LIMIT + 4)
    const litFreq = new Uint32Array(286)
    const distFreq = new Uint32Array(30)

    const flushBlock = (count, isFinal) => {
      litFreq[256] = 1
      const litTree = buildHuffman(litFreq, 15)
      if (!distFreq.some((v) => v > 0)) distFreq[0] = 1
      const distTree = buildHuffman(distFreq, 15)

      let hlit = 286
      while (hlit > 257 && litTree.lengths[hlit - 1] === 0) hlit -= 1
      let hdist = 30
      while (hdist > 1 && distTree.lengths[hdist - 1] === 0) hdist -= 1

      const combined = new Uint8Array(hlit + hdist)
      combined.set(litTree.lengths.subarray(0, hlit), 0)
      combined.set(distTree.lengths.subarray(0, hdist), hlit)
      const rle = encodeRleTree(combined, combined.length)
      const clFreq = new Uint32Array(19)
      for (const [c] of rle) clFreq[c] += 1
      const clTree = buildHuffman(clFreq, 7)
      let hclen = 19
      while (hclen > 4 && clTree.lengths[CL_ORDER[hclen - 1]] === 0) hclen -= 1

      bw.write(isFinal ? 1 : 0, 1)
      bw.write(2, 2) // BTYPE=10 (Dynamic Huffman)
      bw.write(hlit - 257, 5)
      bw.write(hdist - 1, 5)
      bw.write(hclen - 4, 4)
      for (let i = 0; i < hclen; i += 1) bw.write(clTree.lengths[CL_ORDER[i]], 3)
      for (const [c, extraVal, extraBits] of rle) {
        bw.write(clTree.codes[c], clTree.lengths[c])
        if (extraBits) bw.write(extraVal, extraBits)
      }

      // 手机端 BitWriter.write 的逐符号调用开销很高。每个块先确保够用，
      // 再把位桶留在局部变量里批量写符号，块末一次写回。
      bw.ensure(count * 2 + 1024)
      const buf = bw.buf
      let outPos = bw.pos
      let acc = bw.acc
      let bits = bw.bits
      for (let i = 0; i < count; i += 1) {
        const s = syms[i]
        if (s < 256) {
          acc |= litTree.codes[s] << bits
          bits += litTree.lengths[s]
          while (bits >= 8) {
            buf[outPos++] = acc & 0xff
            acc >>>= 8
            bits -= 8
          }
        } else {
          const lCode = LENGTH_CODE[s - 256]
          const lSym = 257 + lCode
          acc |= litTree.codes[lSym] << bits
          bits += litTree.lengths[lSym]
          while (bits >= 8) {
            buf[outPos++] = acc & 0xff
            acc >>>= 8
            bits -= 8
          }
          const lExtra = LENGTH_EXTRA[lCode]
          if (lExtra) {
            acc |= ((s - 256) - LENGTH_BASE[lCode]) << bits
            bits += lExtra
            while (bits >= 8) {
              buf[outPos++] = acc & 0xff
              acc >>>= 8
              bits -= 8
            }
          }
          const dCode = DIST_CODE[dists[i]]
          acc |= distTree.codes[dCode] << bits
          bits += distTree.lengths[dCode]
          while (bits >= 8) {
            buf[outPos++] = acc & 0xff
            acc >>>= 8
            bits -= 8
          }
          const dExtra = DIST_EXTRA[dCode]
          if (dExtra) {
            acc |= (dists[i] - DIST_BASE[dCode]) << bits
            bits += dExtra
            while (bits >= 8) {
              buf[outPos++] = acc & 0xff
              acc >>>= 8
              bits -= 8
            }
          }
        }
      }
      acc |= litTree.codes[256] << bits
      bits += litTree.lengths[256]
      while (bits >= 8) {
        buf[outPos++] = acc & 0xff
        acc >>>= 8
        bits -= 8
      }
      bw.pos = outPos
      bw.acc = acc
      bw.bits = bits
      litFreq.fill(0)
      distFreq.fill(0)
    }

    let pos = 0
    let tokCount = 0
    // 手机端无 JIT 时，深哈希链搜索的成本高于多出来的几十 KiB 传输。
    // 两条候选能在约 6% 体积增量内保住绝大部分压缩率。
    const MAX_CHAIN = 2
    while (pos < len) {
      let bestLen = 0
      let bestDist = 0
      if (pos + 2 < len) {
        const h = ((src[pos] << 10) ^ (src[pos + 1] << 5) ^ src[pos + 2]) & HASH_MASK
        let match = head[h]
        head[h] = pos
        prev[pos & 32767] = match
        const minPos = pos > 32768 ? pos - 32768 : 0
        for (let chain = 0; match >= minPos && chain < MAX_CHAIN; chain += 1) {
          if (src[match + bestLen] === src[pos + bestLen] &&
              src[match] === src[pos] && src[match + 1] === src[pos + 1] && src[match + 2] === src[pos + 2]) {
            let mLen = 3
            const maxLen = Math.min(258, len - pos)
            while (mLen < maxLen && src[match + mLen] === src[pos + mLen]) mLen += 1
            if (mLen > bestLen) {
              bestLen = mLen
              bestDist = pos - match
              if (bestLen === 258) break
            }
          }
          match = prev[match & 32767]
        }
      }
      if (bestLen >= 3) {
        syms[tokCount] = 256 + bestLen
        dists[tokCount] = bestDist
        litFreq[257 + LENGTH_CODE[bestLen]] += 1
        distFreq[DIST_CODE[bestDist]] += 1
        tokCount += 1
        const end = Math.min(pos + bestLen, len - 2)
        for (let k = pos + 1; k < end; k += 1) {
          const hk = ((src[k] << 10) ^ (src[k + 1] << 5) ^ src[k + 2]) & HASH_MASK
          prev[k & 32767] = head[hk]
          head[hk] = k
        }
        pos += bestLen
      } else {
        const b = src[pos]
        syms[tokCount] = b
        litFreq[b] += 1
        tokCount += 1
        pos += 1
      }
      if (tokCount >= BLOCK_LIMIT) {
        flushBlock(tokCount, pos >= len)
        tokCount = 0
      }
    }
    if (tokCount > 0) flushBlock(tokCount, true)
    bw.flushByte()
  }

  const check = adler32(src)
  bw.ensure(4)
  bw.buf[bw.pos++] = (check >>> 24) & 0xff
  bw.buf[bw.pos++] = (check >>> 16) & 0xff
  bw.buf[bw.pos++] = (check >>> 8) & 0xff
  bw.buf[bw.pos++] = check & 0xff
  return bw.buf.subarray(0, bw.pos)
}

const CL_TABLE_BUF = new Int32Array(128)
const LIT_TABLE_BUF = new Int32Array(32768)
const DIST_TABLE_BUF = new Int32Array(32768)

function buildDecodeTable(lengths, count, targetBuf = null) {
  let maxBits = 0
  const blCount = new Uint16Array(16)
  for (let i = 0; i < count; i += 1) {
    const len = lengths[i]
    if (len > 15) throw new Error("Huffman 码长无效")
    if (len > 0) {
      blCount[len] += 1
      if (len > maxBits) maxBits = len
    }
  }
  if (maxBits === 0) return { maxBits: 0, mask: 0, table: new Int32Array(0) }
  const nextCode = new Uint16Array(maxBits + 1)
  let code = 0
  for (let bits = 1; bits <= maxBits; bits += 1) {
    code = (code + blCount[bits - 1]) << 1
    nextCode[bits] = code
  }
  const size = 1 << maxBits
  const table = targetBuf || new Int32Array(size)
  for (let sym = 0; sym < count; sym += 1) {
    const len = lengths[sym]
    if (len === 0) continue
    const rev = reverseBits(nextCode[len]++, len)
    const val = (sym << 5) | len
    const step = 1 << len
    for (let idx = rev; idx < size; idx += step) table[idx] = val
  }
  return { maxBits, mask: size - 1, table }
}

const FIXED_LIT_LENGTHS = new Uint8Array(288)
FIXED_LIT_LENGTHS.fill(8, 0, 144)
FIXED_LIT_LENGTHS.fill(9, 144, 256)
FIXED_LIT_LENGTHS.fill(7, 256, 280)
FIXED_LIT_LENGTHS.fill(8, 280, 288)
const FIXED_DIST_LENGTHS = new Uint8Array(32).fill(5)
const FIXED_LIT_TABLE = buildDecodeTable(FIXED_LIT_LENGTHS, 288)
const FIXED_DIST_TABLE = buildDecodeTable(FIXED_DIST_LENGTHS, 32)

/**
 * 将 RFC 1950 zlib 流解压为原始字节流，并校验 Adler-32。
 * 热循环内联零闭包，降低移动端无 JIT 运行时的开销。
 * @param {Uint8Array} data
 * @param {number} [expectedSize=0] 已知解压大小时用于预分配，减少扩容拷贝
 * @returns {Uint8Array}
 */
function inflateZlib(data, expectedSize = 0) {
  const src = data instanceof Uint8Array ? data : new Uint8Array(data)
  const srcLen = src.length
  if (srcLen < 6) throw new Error("zlib 数据过短")
  const cmf = src[0]
  const flg = src[1]
  if ((cmf & 0x0f) !== 8 || (cmf >> 4) > 7 || ((cmf << 8) | flg) % 31 !== 0 || (flg & 0x20) !== 0) {
    throw new Error("zlib 头部无效")
  }

  let pos = 2
  let bitBuf = 0
  let bitLen = 0
  let out = new Uint8Array(expectedSize > 0 ? expectedSize : Math.max(256, srcLen * 4))
  let outLen = out.length
  let outPos = 0

  let isFinal = 0
  while (!isFinal) {
    while (bitLen < 3 && pos < srcLen) {
      bitBuf |= src[pos++] << bitLen
      bitLen += 8
    }
    if (bitLen < 3) throw new Error("zlib 流意外结束")
    isFinal = bitBuf & 1
    const btype = (bitBuf >>> 1) & 3
    bitBuf >>>= 3
    bitLen -= 3
    if (btype === 3) throw new Error("zlib 块类型无效")

    if (btype === 0) {
      const drop = bitLen & 7
      if (drop) {
        bitBuf >>>= drop
        bitLen -= drop
      }
      pos -= bitLen >> 3
      bitBuf = 0
      bitLen = 0
      if (pos + 4 > srcLen) throw new Error("zlib 非压缩块截断")
      const len = src[pos] | (src[pos + 1] << 8)
      const nlen = src[pos + 2] | (src[pos + 3] << 8)
      pos += 4
      if ((len ^ 0xffff) !== nlen || pos + len > srcLen) throw new Error("zlib 非压缩块校验失败")
      if (outPos + len > outLen) {
        const next = new Uint8Array(Math.max(outLen * 2, outPos + len + 4096))
        next.set(out.subarray(0, outPos))
        out = next
        outLen = out.length
      }
      out.set(src.subarray(pos, pos + len), outPos)
      outPos += len
      pos += len
      continue
    }

    let litTable = FIXED_LIT_TABLE
    let distTable = FIXED_DIST_TABLE
    if (btype === 2) {
      while (bitLen < 14 && pos < srcLen) {
        bitBuf |= src[pos++] << bitLen
        bitLen += 8
      }
      if (bitLen < 14) throw new Error("zlib 流意外结束")
      const hlit = (bitBuf & 31) + 257
      const hdist = ((bitBuf >>> 5) & 31) + 1
      const hclen = ((bitBuf >>> 10) & 15) + 4
      bitBuf >>>= 14
      bitLen -= 14
      if (hlit > 286 || hdist > 30) throw new Error("zlib 树大小越界")
      const clLengths = new Uint8Array(19)
      for (let i = 0; i < hclen; i += 1) {
        while (bitLen < 3 && pos < srcLen) {
          bitBuf |= src[pos++] << bitLen
          bitLen += 8
        }
        if (bitLen < 3) throw new Error("zlib 流意外结束")
        clLengths[CL_ORDER[i]] = bitBuf & 7
        bitBuf >>>= 3
        bitLen -= 3
      }
      const clTable = buildDecodeTable(clLengths, 19, CL_TABLE_BUF)
      const clTbl = clTable.table
      const clMask = clTable.mask
      const clMaxBits = clTable.maxBits
      if (clMaxBits === 0) throw new Error("zlib 霍夫曼表为空")
      const total = hlit + hdist
      const lengths = new Uint8Array(total)
      let i = 0
      while (i < total) {
        while (bitLen < clMaxBits && pos < srcLen) {
          bitBuf |= src[pos++] << bitLen
          bitLen += 8
        }
        const entry = clTbl[bitBuf & clMask]
        const cLen = entry & 31
        if (cLen === 0 || cLen > bitLen) throw new Error("zlib 码字无效或流截断")
        bitBuf >>>= cLen
        bitLen -= cLen
        const sym = entry >>> 5
        if (sym < 16) {
          lengths[i++] = sym
        } else {
          let repeat = 0
          let val = 0
          let extraNeed = 0
          let base = 0
          if (sym === 16) {
            if (i === 0) throw new Error("zlib 码长重复位置无效")
            val = lengths[i - 1]
            extraNeed = 2
            base = 3
          } else if (sym === 17) {
            extraNeed = 3
            base = 3
          } else {
            extraNeed = 7
            base = 11
          }
          while (bitLen < extraNeed && pos < srcLen) {
            bitBuf |= src[pos++] << bitLen
            bitLen += 8
          }
          if (bitLen < extraNeed) throw new Error("zlib 流意外结束")
          repeat = base + (bitBuf & ((1 << extraNeed) - 1))
          bitBuf >>>= extraNeed
          bitLen -= extraNeed
          if (i + repeat > total) throw new Error("zlib 码长表越界")
          lengths.fill(val, i, i + repeat)
          i += repeat
        }
      }
      litTable = buildDecodeTable(lengths.subarray(0, hlit), hlit, LIT_TABLE_BUF)
      distTable = buildDecodeTable(lengths.subarray(hlit, total), hdist, DIST_TABLE_BUF)
    }

    const litTbl = litTable.table
    const litMask = litTable.mask
    const litMaxBits = litTable.maxBits
    if (litMaxBits === 0) throw new Error("zlib 霍夫曼表为空")
    const distTbl = distTable.table
    const distMask = distTable.mask
    const distMaxBits = distTable.maxBits

    for (;;) {
      while (bitLen < litMaxBits && pos < srcLen) {
        bitBuf |= src[pos++] << bitLen
        bitLen += 8
      }
      const entry = litTbl[bitBuf & litMask]
      const len = entry & 31
      if (len === 0 || len > bitLen) throw new Error("zlib 码字无效或流截断")
      bitBuf >>>= len
      bitLen -= len
      const sym = entry >>> 5
      if (sym < 256) {
        if (outPos >= outLen) {
          const next = new Uint8Array(Math.max(outLen * 2, outPos + 4096))
          next.set(out.subarray(0, outPos))
          out = next
          outLen = out.length
        }
        out[outPos++] = sym
      } else if (sym === 256) {
        break
      } else {
        const lIdx = sym - 257
        if (lIdx >= 29) throw new Error("zlib 长度码无效")
        const lExtra = LENGTH_EXTRA[lIdx]
        let extraBits = 0
        if (lExtra) {
          while (bitLen < lExtra && pos < srcLen) {
            bitBuf |= src[pos++] << bitLen
            bitLen += 8
          }
          if (bitLen < lExtra) throw new Error("zlib 流意外结束")
          extraBits = bitBuf & ((1 << lExtra) - 1)
          bitBuf >>>= lExtra
          bitLen -= lExtra
        }
        const matchLen = LENGTH_BASE[lIdx] + extraBits
        if (distMaxBits === 0) throw new Error("zlib 霍夫曼表为空")
        while (bitLen < distMaxBits && pos < srcLen) {
          bitBuf |= src[pos++] << bitLen
          bitLen += 8
        }
        const dEntry = distTbl[bitBuf & distMask]
        const dLen = dEntry & 31
        if (dLen === 0 || dLen > bitLen) throw new Error("zlib 码字无效或流截断")
        bitBuf >>>= dLen
        bitLen -= dLen
        const dIdx = dEntry >>> 5
        if (dIdx >= 30) throw new Error("zlib 距离码无效")
        const dExtra = DIST_EXTRA[dIdx]
        let dExtraVal = 0
        if (dExtra) {
          while (bitLen < dExtra && pos < srcLen) {
            bitBuf |= src[pos++] << bitLen
            bitLen += 8
          }
          if (bitLen < dExtra) throw new Error("zlib 流意外结束")
          dExtraVal = bitBuf & ((1 << dExtra) - 1)
          bitBuf >>>= dExtra
          bitLen -= dExtra
        }
        const dist = DIST_BASE[dIdx] + dExtraVal
        if (dist > outPos) throw new Error("zlib 回溯距离越界")
        if (outPos + matchLen > outLen) {
          const next = new Uint8Array(Math.max(outLen * 2, outPos + matchLen + 4096))
          next.set(out.subarray(0, outPos))
          out = next
          outLen = out.length
        }
        if (dist === 1) {
          out.fill(out[outPos - 1], outPos, outPos + matchLen)
          outPos += matchLen
        } else if (dist >= matchLen) {
          out.copyWithin(outPos, outPos - dist, outPos - dist + matchLen)
          outPos += matchLen
        } else {
          for (let k = 0; k < matchLen; k += 1) {
            out[outPos] = out[outPos - dist]
            outPos += 1
          }
        }
      }
    }
  }

  const drop = bitLen & 7
  if (drop) {
    bitBuf >>>= drop
    bitLen -= drop
  }
  pos -= bitLen >> 3
  if (pos + 4 !== srcLen) throw new Error("zlib 校验尾不匹配")
  const result = out.subarray(0, outPos)
  const expectedAdler = ((src[pos] << 24) | (src[pos + 1] << 16) | (src[pos + 2] << 8) | src[pos + 3]) >>> 0
  if (adler32(result) !== expectedAdler) throw new Error("zlib Adler-32 校验失败")
  return result
}

module.exports = { deflateZlib, inflateZlib }
