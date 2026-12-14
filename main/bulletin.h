#pragma once

#include <stdint.h>

/** @brief 三种天气响应的绘制快照。温度为摄氏度，湿度与降水概率统一为百分数。 */
struct ForecastPoint {
    int hour, temperature, code, rain;
};
struct Bulletin {
    char stamp[48];
    int temperature, feels, humidity, code, wind;
    int todayLow, todayHigh, tomorrowLow, tomorrowHigh, tomorrowCode;
    int hours;
    ForecastPoint forecast[24];
    bool indoor;
    float roomTemperature, roomHumidity;
    int battery;
    double latitude, longitude;
};

/** @brief 关机恢复时没有可读画面，复用内置字库绘制 SD 卡提示。 */
void draw_storage_notice(uint8_t *pixels, bool mounted);

/** @brief 在调用方独占的 960000 字节像素区绘制六色天气，行优先、偶数像素占高半字节。 */
void draw_bulletin(uint8_t *pixels, const Bulletin &report, const uint8_t *font);
