# 帧格式与兼容性

两种格式都表示整幅 1200×1600，保留原来的六色码：`0` 黑、`1` 白、`2` 黄、`3` 红、`5` 蓝、`6` 绿。每字节存两个像素，偶数列占高半字节；像素按行排列，每行 600 字节。压缩只作用于文件和传输，不改变画质、显示驱动或现有双缓冲大小。

| 偏移 | 长度 | 内容 |
| --- | --- | --- |
| 0 | 4 | 魔数 `EPD1` 或 `EPD2` |
| 4 | 8 | 小端 `uint16 x,y,w,h`，固定为 `0,0,1200,1600` |
| 12 | 4 | 仅 EPD2：小端 `uint32`，表示后续 zlib 载荷的字节数 |

EPD1 从偏移 12 起直接存 960000 字节像素，总长 960012。EPD2 从偏移 16 起存标准 zlib 流，包含 zlib 头和 Adler32；解压结果恰好是 960000 字节像素，不含 EPD1 帧头。编码器只有在 EPD2 的整个文件比 EPD1 更小时才选压缩，否则原样回退 EPD1。[Go 编解码器](../app/pc/panel/frame.go)和 [Python 产帧工具](../tools/make_frame.py)使用同一布局。微信小程序[上传](../app/miniprogram/README.md#取景与传图)生成 EPD1。文件扩展名为 `.bin`。

固件通过 [`epd_frame`](../components/epd_frame) 解码 SD 卡上的 EPD1 和 EPD2 帧，校验尺寸和解压长度。

新固件可直接读取已有 EPD1；旧固件不能读取 EPD2，必须先升级固件，再上传新帧或烧录压缩开机图。应用 OTA 不改写已有资产，设备上的旧图不会被自动转换。

## 内嵌恢复出厂画面

[`main/factory_reset_frame.bin`](../main/factory_reset_frame.bin) 是恢复出厂收尾后单次显示的 1200×1600 EPD2 画面：以 [`main/boot_frame.bin`](../main/boot_frame.bin) 的中性静物样片为底，在底部叠加白底 LumenFolio 图标与字标。它由 [`main/CMakeLists.txt`](../main/CMakeLists.txt) 通过 `EMBED_FILES` 编入应用镜像，不读取 SD 卡、旧 artifacts 分区或 `weather.bin`；低电关机提示 [`main/shutdown_frame.bin`](../main/shutdown_frame.bin) 不参与合成。

修改品牌素材后从仓库根目录重新生成：

```powershell
D:\miniconda\python.exe tools\make_factory_reset_frame.py
```

生成器使用 Pillow 与 NumPy，并输出不入库的 `.cache/factory_reset_preview.png` 供人工检查。[`tools/test_frame_format.py`](../tools/test_frame_format.py) 校验 EPD2 布局、六色码，以及品牌牌区域之外与样片逐字节一致。

## 易错点（务必遵守）

- 导出的文件在旧固件上打不开 → 旧固件只识别 EPD1 → 先升级固件，再传输或烧录 EPD2。
- HTTP 上传长度错误 → 服务端要的是实际编码帧长度，EPD2 比 EPD1 短 → 发送 `.bin` 原始字节和实际 `Content-Length`，不要再用 HTTP gzip。见[上传接口](控制接口.md#上传并查询送屏进度)。
