/**
 * 实拍标定得到的六色与两墨网点目标。
 *
 * pair 使用 frame/dither.js 的墨水顺序，share 是 pair[1] 的面积比例。
 * 这里只存实测目标，不存照片或任何设备数据；生成依据见交付报告。
 */
const INK_NAMES = ["black", "white", "yellow", "red", "blue", "green"]
const INKS = [
  [23, 26, 57],
  [200, 208, 206],
  [193, 162, 54],
  [143, 67, 43],
  [65, 95, 154],
  [100, 114, 66],
]

const MIX_TARGETS = [
  { pair: [0, 1], share: 0.25, rgb: [60, 66, 94] },
  { pair: [0, 1], share: 0.5, rgb: [92, 102, 130] },
  { pair: [0, 1], share: 0.75, rgb: [161, 170, 182] },
  { pair: [0, 2], share: 0.25, rgb: [65, 60, 65] },
  { pair: [0, 2], share: 0.5, rgb: [107, 91, 73] },
  { pair: [0, 2], share: 0.75, rgb: [166, 147, 71] },
  { pair: [0, 3], share: 0.25, rgb: [53, 43, 57] },
  { pair: [0, 3], share: 0.5, rgb: [81, 55, 57] },
  { pair: [0, 3], share: 0.75, rgb: [116, 67, 52] },
  { pair: [0, 4], share: 0.25, rgb: [46, 61, 97] },
  { pair: [0, 4], share: 0.5, rgb: [61, 85, 121] },
  { pair: [0, 4], share: 0.75, rgb: [67, 95, 138] },
  { pair: [0, 5], share: 0.25, rgb: [49, 58, 78] },
  { pair: [0, 5], share: 0.5, rgb: [70, 82, 92] },
  { pair: [0, 5], share: 0.75, rgb: [89, 100, 80] },
  { pair: [1, 2], share: 0.25, rgb: [206, 211, 198] },
  { pair: [1, 2], share: 0.5, rgb: [200, 200, 167] },
  { pair: [1, 2], share: 0.75, rgb: [196, 183, 108] },
  { pair: [1, 3], share: 0.25, rgb: [193, 195, 187] },
  { pair: [1, 3], share: 0.5, rgb: [177, 161, 141] },
  { pair: [1, 3], share: 0.75, rgb: [169, 125, 89] },
  { pair: [1, 4], share: 0.25, rgb: [182, 193, 193] },
  { pair: [1, 4], share: 0.5, rgb: [154, 171, 175] },
  { pair: [1, 4], share: 0.75, rgb: [110, 134, 158] },
  { pair: [1, 5], share: 0.25, rgb: [194, 201, 191] },
  { pair: [1, 5], share: 0.5, rgb: [187, 195, 168] },
  { pair: [1, 5], share: 0.75, rgb: [150, 160, 110] },
  { pair: [2, 3], share: 0.25, rgb: [191, 160, 73] },
  { pair: [2, 3], share: 0.5, rgb: [184, 146, 85] },
  { pair: [2, 3], share: 0.75, rgb: [165, 113, 67] },
  { pair: [2, 4], share: 0.25, rgb: [177, 174, 96] },
  { pair: [2, 4], share: 0.5, rgb: [146, 158, 135] },
  { pair: [2, 4], share: 0.75, rgb: [105, 126, 139] },
  { pair: [2, 5], share: 0.25, rgb: [196, 181, 83] },
  { pair: [2, 5], share: 0.5, rgb: [189, 182, 103] },
  { pair: [2, 5], share: 0.75, rgb: [149, 151, 84] },
  { pair: [3, 4], share: 0.25, rgb: [147, 123, 85] },
  { pair: [3, 4], share: 0.5, rgb: [129, 132, 125] },
  { pair: [3, 4], share: 0.75, rgb: [99, 116, 137] },
  { pair: [3, 5], share: 0.25, rgb: [140, 91, 55] },
  { pair: [3, 5], share: 0.5, rgb: [127, 95, 62] },
  { pair: [3, 5], share: 0.75, rgb: [109, 102, 64] },
  { pair: [4, 5], share: 0.25, rgb: [95, 118, 131] },
  { pair: [4, 5], share: 0.5, rgb: [129, 149, 126] },
  { pair: [4, 5], share: 0.75, rgb: [126, 144, 94] },
]

module.exports = { INK_NAMES, INKS, MIX_TARGETS }
