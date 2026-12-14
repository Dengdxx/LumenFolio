#pragma once

#include <stddef.h>
#include <stdint.h>

#include "board_power.h"
#include "shtc3.h"

/**
 * @file device_status.h
 * @brief 采样任务与 HTTP 状态接口之间的只读快照。
 *
 * 采样任务把最近一次结果写进来，/ota/status 的附加字段从这里取。写入和读取
 * 都在临界区里完成一次结构体拷贝，HTTP 侧不会读到写了一半的样本。
 * 这里只存缓存，不做任何采样：HTTP 任务里开合分压支路或阻塞等 I2C 都不合适。
 */

/**
 * @brief 读出芯片基 MAC，作为相框的固定身份。
 *
 * @note 启动时调一次。读失败时状态 JSON 不带 id，不阻断其余功能。
 */
void deviceStatusInit();

/** @brief 记录最近一次电池采样。 */
void deviceStatusSetPower(const board_power_sample_t &sample);

/** @brief 记录最近一次温湿度采样。 */
void deviceStatusSetEnv(const shtc3_sample_t &sample);

/** @brief 记录当前电源档位对应的 Wi-Fi 空闲关停毫秒数；0 表示外供不断开。 */
void deviceStatusSetWifiIdleMs(uint32_t ms);

/**
 * @brief 取最近一次电池采样。
 *
 * @param[out] out 结果写入处。
 * @return 采过样返回 true；从未采到有效值返回 false，此时 out 不变。
 *
 * @note 给控制台的 status 命令用：只读缓存，不触发采样。
 */
bool deviceStatusPower(board_power_sample_t *out);

/**
 * @brief 取最近一次温湿度采样。
 *
 * @param[out] out 结果写入处。
 * @return 采过样返回 true；从未采到有效值返回 false，此时 out 不变。
 */
bool deviceStatusEnv(shtc3_sample_t *out);

/**
 * @brief 写出一段运行状态 JSON 片段。
 *
 * @param[out] buf  输出缓冲。
 * @param[in]  size 缓冲总长度。
 * @return 写入的字符数；还没有任何有效样本或缓冲装不下时返回 0。
 *
 * @note 片段不含外层花括号、不含前导逗号，可直接拼进已有 JSON 对象。
 * @note 没采过的部分整段省略，避免把 0 当成真实读数。
 * @note id 是基 MAC，形如 "id":"7c:df:a1:e2:3f:28"。读不到时整段省略。
 */
int deviceStatusJson(char *buf, size_t size);
