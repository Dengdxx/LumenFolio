const assert = require('node:assert/strict')
const workspace = require('../miniprogram/frame/workspace')
const session = {
  link: { kind: 'bluetooth' },
  async factoryReset() { throw new Error('device busy') },
}
workspace.current = () => session
global.Page = async page => {
  page.setData = updates => Object.assign(page.data, updates)
  page.data.wifiError = 'wifi'
  await page.factoryReset(session)
  assert.equal(page.data.resetError, '相框正在处理其他任务，请稍后重试。')
  assert.equal(page.data.wifiError, 'wifi')
  assert.equal(page.data.resetBusy, false)
  page.onHide()
  assert.equal(page.data.resetError, '')
  console.log('factory error displayed locally')
}
require('../miniprogram/pages/firmware/index')
