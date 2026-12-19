module.exports = {
  "name": "0.4.0-Release",
  "version": "0.4.0",
  "build": 4001,
  "hardware": "Board1",
  "notes": [
    "支持设备独立改名，并同步蓝牙名称、状态接口与 TF 卡卷标",
    "小程序与 Windows 蓝牙桥改为按服务 UUID 和唯一设备 ID 发现、重连",
    "恢复出厂同步重置设备名称与绑定卡状态，并清理旧目录重复文件",
    "完善组件空模板、系统配置校验、旧卡迁移与中文文件名链路",
    "恢复出厂后清理空的恢复出厂事务目录，避免 SD 卡残留空文件夹"
  ],
  "project": "LumenFolio",
  "imageId": "ce29aec5231ded9e7d3cad6aa410c63e601cee915ac6bcbae8b068ee2c6826cc",
  "size": 2258944,
  "sha256": "d6f41e570a8e0984c9232696d0c7e8d92680e6c08d164fa69d6ed68a4cceda66"
}
