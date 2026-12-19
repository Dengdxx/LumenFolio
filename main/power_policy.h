#pragma once

#include <stdint.h>

namespace lumenfolio::power {

/** @brief 关机锁存跨深睡保留，只有确认恢复外部供电才清除。 */
enum class Level : uint8_t { normal, protect, shutdown };

/** @brief 采样任务发布，守护任务和 NimBLE 主机读取同一份电量策略。 */
Level current();

inline constexpr uint32_t kChargeCheckSeconds = 60;
inline constexpr uint32_t kLowConfirmDelayMs = 2000;

/** @brief 调用者串行提交样本。负载期间沿用的百分比不能当作新的低电证据。 */
struct LowBatteryCheck {
    uint8_t strikes = 0;
    int64_t first_us = 0;

    constexpr void observe(uint8_t percent, bool powered, bool valid, int64_t now_us)
    {
        if (powered || (valid && percent > 5)) {
            strikes = 0;
        } else if (valid && strikes == 0) {
            strikes = 1;
            first_us = now_us;
        } else if (valid && now_us - first_us >= 1000LL * kLowConfirmDelayMs) {
            strikes = 2;
        }
    }
};

/** @brief 连续两次独立采样都确认未接外供且电量 <= 5% 才进入关机，抑制插拔瞬变误触发。 */
constexpr bool shutdown_confirmed(uint8_t strikes, bool powered)
{
    return !powered && strikes >= 2;
}

/** @brief 只接收空载复测后的电量。关机后忽略卸载引起的电压回升。 */
constexpr Level classify(uint8_t percent, bool powered, bool latched, bool shutdown_ok = true)
{
    if (powered) return Level::normal;
    if (latched || (shutdown_ok && percent <= 5)) return Level::shutdown;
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
