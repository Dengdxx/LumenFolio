#include "board_led.h"

#include "board_pins.h"
#include "driver/rmt_tx.h"
#include "esp_check.h"

namespace {

constexpr const char *kTag = "board_led";
constexpr uint32_t kResolutionHz = 10'000'000;  // 1 tick = 0.1 µs
constexpr uint16_t kBit0HighTicks = 3;           // 0.3 µs
constexpr uint16_t kBit0LowTicks = 9;            // 0.9 µs
constexpr uint16_t kBit1HighTicks = 9;           // 0.9 µs
constexpr uint16_t kBit1LowTicks = 3;            // 0.3 µs
constexpr uint16_t kResetHalfTicks = 1500;       // 150 µs，两段共 300 µs

// 3 字节像素拍成 24 个 bit symbol，最后追加一个低电平复位 symbol。
// 直接交给 copy encoder，避免复合编码器在 RMT 缓冲边界上跨调用保留状态。
constexpr size_t kPixelSymbols = 24;
constexpr size_t kSymbolCount = kPixelSymbols + 1;

rmt_channel_handle_t s_channel;
rmt_encoder_handle_t s_copy_encoder;
rmt_symbol_word_t s_symbols[kSymbolCount];

}  // namespace

esp_err_t board_led_init(void)
{
    if (s_channel != nullptr) {
        return ESP_OK;
    }

    rmt_tx_channel_config_t channel = {};
    channel.gpio_num = lumenfolio::board::kLedWs2812;
    channel.clk_src = RMT_CLK_SRC_DEFAULT;
    channel.resolution_hz = kResolutionHz;
    channel.mem_block_symbols = 48;  // 一个硬件块足够容纳 25 个 symbol
    channel.trans_queue_depth = 4;
    channel.intr_priority = 0;
    ESP_RETURN_ON_ERROR(rmt_new_tx_channel(&channel, &s_channel), kTag, "RMT 通道");

    rmt_copy_encoder_config_t copy = {};
    ESP_RETURN_ON_ERROR(rmt_new_copy_encoder(&copy, &s_copy_encoder), kTag, "WS2812 编码器");

    return board_led_set(0, 0, 0);
}

esp_err_t board_led_set(uint8_t red, uint8_t green, uint8_t blue)
{
    if (s_channel == nullptr || s_copy_encoder == nullptr) {
        return ESP_ERR_INVALID_STATE;
    }

    // WS2812 线上的字节序是 G、R、B，每字节高位先发。
    const uint8_t pixel[3] = {green, red, blue};
    for (size_t bit = 0; bit < kPixelSymbols; ++bit) {
        const bool one = ((pixel[bit / 8] >> (7 - bit % 8)) & 1U) != 0;
        auto &symbol = s_symbols[bit];
        symbol.duration0 = one ? kBit1HighTicks : kBit0HighTicks;
        symbol.level0 = 1;
        symbol.duration1 = one ? kBit1LowTicks : kBit0LowTicks;
        symbol.level1 = 0;
    }

    auto &reset = s_symbols[kSymbolCount - 1];
    reset.duration0 = kResetHalfTicks;
    reset.level0 = 0;
    reset.duration1 = kResetHalfTicks;
    reset.level1 = 0;

    rmt_transmit_config_t transmit = {};
    transmit.loop_count = 0;
    transmit.flags.eot_level = 0;
    // RMT 使能期间持有 APB 频率锁，空闲时释放，允许自动浅睡。
    ESP_RETURN_ON_ERROR(rmt_enable(s_channel), kTag, "RMT 使能");
    esp_err_t result = rmt_transmit(s_channel, s_copy_encoder, s_symbols, sizeof(s_symbols), &transmit);
    if (result == ESP_OK) result = rmt_tx_wait_all_done(s_channel, 1000);
    const esp_err_t disabled = rmt_disable(s_channel);
    return result == ESP_OK ? disabled : result;
}
