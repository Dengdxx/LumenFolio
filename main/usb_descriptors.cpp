#include <cstdio>
#include <cstring>

#include "esp_mac.h"
#include "tusb.h"

namespace {

constexpr uint16_t kUsbVid = 0x303A;
constexpr uint16_t kUsbPid = 0x4003;  // Espressif TinyUSB CDC + MSC

const tusb_desc_device_t kDeviceDescriptor = {
    .bLength = sizeof(tusb_desc_device_t),
    .bDescriptorType = TUSB_DESC_DEVICE,
    .bcdUSB = 0x0200,
    .bDeviceClass = TUSB_CLASS_MISC,
    .bDeviceSubClass = MISC_SUBCLASS_COMMON,
    .bDeviceProtocol = MISC_PROTOCOL_IAD,
    .bMaxPacketSize0 = CFG_TUD_ENDPOINT0_SIZE,
    .idVendor = kUsbVid,
    .idProduct = kUsbPid,
    .bcdDevice = 0x0100,
    .iManufacturer = 0x01,
    .iProduct = 0x02,
    .iSerialNumber = 0x03,
    .bNumConfigurations = 0x01,
};

enum {
    ITF_NUM_CDC = 0,
    ITF_NUM_CDC_DATA,
    ITF_NUM_MSC,
    ITF_NUM_TOTAL,
};

constexpr uint8_t kEpCdcNotify = 0x81;
constexpr uint8_t kEpCdcOut = 0x02;
constexpr uint8_t kEpCdcIn = 0x82;
constexpr uint8_t kEpMscOut = 0x03;
constexpr uint8_t kEpMscIn = 0x83;

constexpr uint16_t kConfigTotalLen =
    TUD_CONFIG_DESC_LEN + TUD_CDC_DESC_LEN + TUD_MSC_DESC_LEN;

const uint8_t kConfigDescriptor[] = {
    TUD_CONFIG_DESCRIPTOR(1, ITF_NUM_TOTAL, 0, kConfigTotalLen, 0x00, 100),
    TUD_CDC_DESCRIPTOR(ITF_NUM_CDC, 4, kEpCdcNotify, 16, kEpCdcOut, kEpCdcIn, 64),
    TUD_MSC_DESCRIPTOR(ITF_NUM_MSC, 5, kEpMscOut, kEpMscIn, 64),
};

char kSerial[13] = "000000000000";
uint16_t kStringBuffer[32 + 1];

void init_serial()
{
    uint8_t mac[6] = {};
    if (esp_read_mac(mac, ESP_MAC_BASE) != ESP_OK) return;
    snprintf(kSerial, sizeof(kSerial), "%02X%02X%02X%02X%02X%02X",
             mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);
}

}  // namespace

extern "C" void usb_descriptors_init()
{
    init_serial();
}

/** @brief 返回 CDC+MSC 复合设备描述符；序列号由芯片基 MAC 生成。 */
extern "C" uint8_t const *tud_descriptor_device_cb(void)
{
    return reinterpret_cast<uint8_t const *>(&kDeviceDescriptor);
}

/** @brief 返回唯一的 CDC 控制台 + MSC 磁盘配置描述符。 */
extern "C" uint8_t const *tud_descriptor_configuration_cb(uint8_t index)
{
    (void)index;
    return kConfigDescriptor;
}

/** @brief 返回 USB 字符串描述符，缓冲区由 TinyUSB 在控制传输期间同步读取。 */
extern "C" uint16_t const *tud_descriptor_string_cb(uint8_t index, uint16_t langid)
{
    (void)langid;
    static const char *const strings[] = {
        nullptr,
        "LumenFolio",
        "LumenFolio Disk",
        kSerial,
        "LumenFolio Console",
        "LumenFolio SD Card",
    };

    size_t count = 0;
    if (index == 0) {
        kStringBuffer[1] = 0x0409;
        count = 1;
    } else {
        if (index >= sizeof(strings) / sizeof(strings[0]) || strings[index] == nullptr) {
            return nullptr;
        }
        const char *text = strings[index];
        count = strlen(text);
        if (count > 32) count = 32;
        for (size_t i = 0; i < count; ++i) {
            kStringBuffer[1 + i] = static_cast<uint16_t>(static_cast<unsigned char>(text[i]));
        }
    }
    kStringBuffer[0] = static_cast<uint16_t>((TUSB_DESC_STRING << 8) | (2 * count + 2));
    return kStringBuffer;
}
