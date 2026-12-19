const { loadThumbIndex, coverEntries } = require("./frame/thumb")

App({
  onLaunch() {
    // 保留持久索引引用的预览，仅回收上次退出或淘汰时留下的孤立文件。
    const fs = wx.getFileSystemManager()
    const root = wx.env.USER_DATA_PATH
    const started = Date.now()
    fs.readdir({
      dirPath: root,
      success: ({ files }) => {
        const retained = new Set(loadThumbIndex().values())
        for (const entry of coverEntries()) retained.add(entry.path)
        for (const file of files) {
          const match = /^frame-thumb-(\d+)-\d+\.bmp$/.exec(file)
          const filePath = `${root}/${file}`
          if (match && Number(match[1]) < started && !retained.has(filePath)) {
            fs.unlink({ filePath, fail: () => {} })
          }
        }
      },
      fail: () => {},
    })
  },
})
