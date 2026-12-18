#pragma once

#include <stddef.h>

namespace lumenfolio::storage {

inline constexpr size_t kFrameNameMaxBytes = 95;

/** @brief 校验根目录帧名：UTF-8、FAT 安全字符、`.bin` 扩展名及长度边界。 */
bool valid_frame_name(const char *name);
/** @brief 只折叠 ASCII 大小写；非 ASCII 字节按 UTF-8 原值精确比较。 */
bool same_name(const char *left, const char *right);
/** @brief 只折叠 ASCII 大小写的字典序；非 ASCII 字节按无符号值比较。 */
int compare_name(const char *left, const char *right);
/** @brief 天气帧、所有 LF- 组件及变体的名称与内容语义绑定，不允许重命名或删除。 */
bool system_component_name(const char *name);
/** @brief 仅匹配 LumenFolio/ 中的规范系统模板与系统组件名。 */
bool system_template_name(const char *name);

}  // namespace lumenfolio::storage
