#pragma once

#include <cstddef>

/** @brief USB 专用命令，安排一次隔离测试并软重启。 */
void ble_power_test_request();
/** @brief 在正常业务初始化前消费一次性请求，测试完成后软重启恢复业务。 */
void ble_power_test_boot();
/** @brief 输出最近一次测试的 RTC 统计，断电后失效。 */
void ble_power_test_report(char *buf, size_t size);
/** @brief 测试镜像下读取本次正常业务启动以来的累计浅睡时长与次数。 */
void ble_power_live_report(char *buf, size_t size);
