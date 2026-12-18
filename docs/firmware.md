# 固件构建与部署

## 构建固件

在已加载 ESP-IDF 6.1 环境的终端，从仓库根目录执行。[CMakePresets.json](../CMakePresets.json) 为 Debug 和 Release 分别指定构建目录和 `sdkconfig`。省略 `--preset` 时使用 `debug`。

Debug 用于 USB 烧录和调试，生成 `build/debug/LumenFolio.bin`。

```bash
idf.py --preset debug build
```

Release 用于日常 OTA，应从干净的工作树构建。它在 `sdkconfig.defaults` 的基础上应用 `sdkconfig.release.defaults` 的体积优化设置，生成 `build/release/LumenFolio.bin`。

```bash
idf.py --preset release build
```

## 首次部署与容量更新

OTA 只更新应用槽，不更新 bootloader、Flash 容量配置或分区表。首次部署和从 8 MB 配置扩展到 16 MB 时，都需要通过 USB 更新。当前配置要求实机有 16 MiB Flash 和 8 MiB 八线 PSRAM；先核对芯片容量和 [SDK 默认配置](../sdkconfig.defaults)。硬件只有 8 MiB Flash 时，修改配置不能扩容。

迁移旧设备时先备份完整 Flash，导出旧上传槽中要保留的照片。确认原 NVS 和 PHY 偏移与新表一致后，经 USB 刷入 bootloader、分区表、factory 和初始 otadata。原应用槽为 1.5 或 2 MiB 的设备均需此步骤。

确认设备没有旧数据，或旧布局允许直接有线更新后，接入 USB，从仓库根目录执行：

```bash
idf.py --preset debug flash monitor
```

完整烧录会写入 factory 并重置 otadata；应用和启动选择会更新，NVS 和未列入烧录参数的资产区域保留。只有明确需要清空设备时才使用 `idf.py erase-flash`，该操作会删除 NVS、图片和 OTA 状态，容量更新本身不要求它。

旧固件的 OTA 要求镜像与运行中的固件工程名一致。如果 `GET /ota/status` 的 `project` 为 `FrameFolio` 或其他旧工程名，先按本节核对分区布局，再用上述命令通过 USB 烧录 LumenFolio。设备启动后确认 `project` 为 `LumenFolio`，即可走[日常无线升级](ota.md)。

## 通过 USB 恢复

确认之后才暴露的问题不在自动回滚范围内。本板不启用 bootloader 的按键恢复工厂：`CONFIG_BOOTLOADER_FACTORY_RESET` 依赖的 GPIO3 在这块板上是 KEY1（下一张），正常按键会被当成恢复操作，而且 GPIO3 是启动绑带脚。确认后发现固件有问题，用 USB 重新烧录 factory：

```bash
idf.py --preset debug flash
```

## 分区

16 MB Flash（16,777,216 字节），布局以 [`partitions.csv`](../partitions.csv) 为准：

| 分区 | 偏移 | 大小 |
| --- | --- | --- |
| nvs | 0x9000 | 0x6000 |
| phy_init | 0xF000 | 0x1000 |
| factory | 0x10000 | 0x400000 |
| otadata | 0x410000 | 0x2000 |
| ota_0 | 0x420000 | 0x400000 |
| ota_1 | 0x820000 | 0x400000 |
| resources | 0xC20000 | 0x3E0000 |

三个应用槽各 4 MiB。resources 预留给系统资源。普通照片和用户创建的备忘录、纪念日实例保存在 SD 卡 `image/`；天气、月历、系统空白模板与配置保存在 `LumenFolio/`。旧根目录文件在挂载时迁移到对应目录。

恢复出厂默认画面 [`main/factory_reset_frame.bin`](../main/factory_reset_frame.bin) 通过 `EMBED_FILES` 编入应用镜像，占用应用槽空间但不写入 `resources` 分区。

## 易错点（务必遵守）

- 现象：Wi-Fi 上传大帧时稳定在约 11 秒停顿后继续或超时，下载与 ping 正常。原因：`CONFIG_LWIP_TCP_WND_DEFAULT=65535` 在当前 ESP32-S3 Wi-Fi/LwIP 入站路径上会触发长尾阻塞。解决：保持 TCP 接收窗口为 `32768`，同时保留 `CONFIG_ESP_WIFI_RX_BA_WIN=16` 和 `CONFIG_LWIP_TCP_SND_BUF_DEFAULT=65535`。
- 现象：改了分区表后启动异常、NVS 报错或分区重叠。原因：新旧布局的起点不同，或启动选择仍指向旧槽。解决：先核对旧表；起点相同且仅扩大资产区时可有线更新，起点不同时先迁移数据，不要盲目整片擦除。
- 现象：16 MB Flash 仍按 8 MB 使用。原因：生成的 sdkconfig 覆盖了新的默认配置。解决：确认 `CONFIG_ESPTOOLPY_FLASHSIZE_16MB=y` 和 `CONFIG_ESPTOOLPY_FLASHSIZE="16MB"`，重新构建并有线更新 bootloader 和分区表；8 MiB 上界是 `0x800000`，16 MiB 上界才是 `0x1000000`，都不可越界访问。
- 现象：按 KEY1（GPIO3）时设备意外回到 factory 或改变启动模式。原因：打开了 `CONFIG_BOOTLOADER_FACTORY_RESET` 且绑在 GPIO3 上。解决：不要添加该项，sdkconfig 里不应出现 `CONFIG_BOOTLOADER_FACTORY_RESET`。
- 现象：镜像能编译但烧不进去，或 OTA 槽装不下。原因：应用超过 0x400000。解决：检查构建报告和 `.bin` 的文件大小（不能超过 4,194,304 字节）。超出时缩减镜像体积，保持 factory 与 OTA 槽大小一致。
