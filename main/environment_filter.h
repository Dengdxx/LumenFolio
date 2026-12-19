#pragma once

#include <algorithm>
#include <cmath>
#include <cstdint>

namespace lumenfolio::environment {

// 待装壳实测的初值。静态偏差为冷机读数减参考值，温升为满频稳态新增的偏差。
constexpr float kColdBiasC = 0.0f;
constexpr float kWarmRiseC = 0.0f;
constexpr float kThermalSeconds = 180.0f;
constexpr float kFilterSeconds = 12.0f;

/** @brief 按实际时间积分满频占比，深睡期间按散热计算。只在状态切换及已有采样时更新。 */
struct ThermalState {
    uint64_t last_us;
    float heat;
    bool active;

    void advance(uint64_t now_us, bool next_active)
    {
        if (last_us && now_us > last_us) {
            const float seconds = (now_us - last_us) * 1e-6f;
            const float target = active ? 1.0f : 0.0f;
            heat += (target - heat) * (1.0f - std::exp(-seconds / kThermalSeconds));
        } else if (now_us < last_us) {
            heat = 0;
        }
        last_us = now_us;
        active = next_active;
    }
};

/** @brief 用饱和水汽压之比还原环境相对湿度，假设传感器附近水汽分压与室内一致。 */
inline float ambient_humidity(float raw_c, float ambient_c, float humidity)
{
    const auto exponent = [](float c) { return 17.62f * c / (243.12f + c); };
    return std::clamp(humidity * std::exp(exponent(raw_c) - exponent(ambient_c)), 0.0f, 100.0f);
}

/** @brief 校正后按时间平滑。冷启动直接采用首个样本，天气补采不重复放大相邻样本权重。 */
struct Filter {
    uint64_t last_us = 0;
    float temperature = 0;
    float humidity = 0;

    bool sample(uint64_t now_us, float raw_c, float raw_rh, float heat, float warm_rise_c = kWarmRiseC)
    {
        if (!std::isfinite(raw_c) || !std::isfinite(raw_rh) ||
            raw_c < -45 || raw_c > 130 || raw_rh < 0 || raw_rh > 100) return false;
        const float ambient = raw_c - kColdBiasC - warm_rise_c * heat;
        const float rh = ambient == raw_c ? raw_rh : ambient_humidity(raw_c, ambient, raw_rh);
        const float alpha = last_us && now_us >= last_us
            ? 1.0f - std::exp(-(float(now_us - last_us) * 1e-6f) / kFilterSeconds)
            : 1.0f;
        temperature += alpha * (ambient - temperature);
        humidity += alpha * (rh - humidity);
        last_us = now_us;
        return true;
    }
};

}  // namespace lumenfolio::environment
