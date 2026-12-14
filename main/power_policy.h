#pragma once

#include <stdint.h>

namespace lumenfolio::power {

/** @brief 关机锁存跨深睡保留，只有确认恢复外部供电才清除。 */
enum class Level : uint8_t { normal, protect, shutdown };

/** @brief 采样任务发布，守护任务和 NimBLE 主机读取同一份电量策略。 */
Level current();

inline constexpr uint32_t kChargeCheckSeconds = 60;

/** @brief 只接收空载复测后的电量。关机后忽略卸载引起的电压回升。 */
constexpr Level classify(uint8_t percent, bool powered, bool latched)
{
    if (powered) return Level::normal;
    if (latched || percent <= 5) return Level::shutdown;
    return percent <= 20 ? Level::protect : Level::normal;
}

/** @brief 保护档限制持续广播，保留用户主动关闭随时蓝牙的选择。 */
constexpr uint8_t effective_mode(uint8_t configured, Level level)
{
    if (level == Level::shutdown) return 0;
    if (level == Level::protect && configured == 2) return 1;
    return configured;
}

/** @brief 配对窗口与外部供电保持快速可发现，电池后台白名单广播按电量调整。单位为 0.625 ms。 */
constexpr uint16_t interval(uint8_t configured, Level level, bool pairing, bool powered = false)
{
    if (pairing || powered || effective_mode(configured, level) == 2) return 160;
    return level == Level::protect ? 8000 : 1600;
}

}  // namespace lumenfolio::power
