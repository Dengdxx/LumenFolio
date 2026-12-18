#pragma once

#include <stdint.h>

#include "board_sd.h"
#include "esp_err.h"

namespace lumenfolio::storage {

/** @brief 与 power/frame_v1 持久化 blob 完全一致的最后成功画面引用。 */
struct FrameReference {
    uint32_t card;
    int32_t day;
    uint32_t index;
    char name[BOARD_SD_FRAME_NAME_BYTES];
};

/**
 * @brief 在同一张 SD 卡的显示恢复引用中改名，未匹配或属于他卡时保持不变。
 * @note 启动重命名恢复早于内存引用加载也可调用；只有 NVS 提交成功后才报告 changed。
 */
esp_err_t rename_power_frame_reference(const char *old_name, const char *new_name, bool &changed);

/**
 * @brief 删除指向指定文件的显示恢复引用，未匹配或属于他卡时保持不变。
 * @note 只有 NVS 提交成功后才报告 changed。
 */
esp_err_t clear_power_frame_reference(const char *name, bool &changed);

}  // namespace lumenfolio::storage
