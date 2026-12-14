/** 云开发只用于下载固件。未开通时其余页面仍可用。 */
App({
  onLaunch() {
    // 缩略图索引只保存在内存中，冷启动时回收上次进程留下的预览文件。
    const fs = wx.getFileSystemManager()
    const root = wx.env.USER_DATA_PATH
    const started = Date.now()
    fs.readdir({
      dirPath: root,
      success: ({ files }) => {
        for (const file of files) {
          const match = /^frame-thumb-(\d+)-\d+\.bmp$/.exec(file)
          if (match && Number(match[1]) < started) fs.unlink({ filePath: `${root}/${file}`, fail: () => {} })
        }
      },
      fail: () => {},
    })
    if (wx.cloud) wx.cloud.init({ traceUser: false })
  },
})
