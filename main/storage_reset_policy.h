#pragma once

#include <stddef.h>
#include <stdint.h>

namespace lumenfolio::storage {

/** @brief 根目录文件在恢复出厂预检中的处理类别。 */
enum class ResetEntryKind : uint8_t {
    unrelated,      /**< 非帧文件、目录或系统资源，保持原样。 */
    ordinary_photo, /**< 可确认的普通照片，可移入恢复出厂暂存区。 */
    component,      /**< 天气画面、小组件或可确认的组件内容，必须保留。 */
    uncertain,      /**< 无法确认类型的 `.bin`，必须保留并报告。 */
};

/** @brief 主帧之后的附加区类型；未知附加区不允许按普通照片处理。 */
enum class ResetTailKind : uint8_t {
    none,      /**< 文件恰好止于声明的主帧长度。 */
    thumbnail, /**< 完整通过校验的内嵌 LTH2 缩略图。 */
    component, /**< 完整通过结构校验的 LFW1/2/3 组件。 */
    unknown,   /**< 组件损坏、版本未知或其他未识别附加区。 */
};

/** @brief 判断帧尾是否以 LFW1/2/3 组件魔数开头。 */
bool has_component_magic(const uint8_t *tail, size_t size);

/**
 * @brief 不依赖文件名校验组件尾部元数据是否完整合法。
 * @note 用于识别被改名的组件变体；仅确认结构，不判断是否属于当前允许的组件名。
 */
bool widget_payload_valid(const uint8_t *tail, size_t size);

/**
 * @brief 将根目录条目归类，只有普通照片允许在恢复出厂时删除。
 * @param name                 目录项名称。
 * @param regular              是否为普通文件。
 * @param frame_valid          EPD1/EPD2 帧头与声明长度是否有效。
 * @param tail_kind            主帧之后的附加区类型。
 */
ResetEntryKind classify_reset_entry(const char *name, bool regular, bool frame_valid,
                                    ResetTailKind tail_kind);

/**
 * @brief 判断一个 NVS 键是否属于恢复出厂设置应清除的用户设置。
 * @note 清除 Wi-Fi 凭据/待机、NimBLE 配对对象键、显示恢复状态和用户 STA 副本；
 *       天气凭据、BLE local_irk_*、power/chg_drop_mv 校准及其他未知键必须保留。
 */
bool reset_nvs_entry(const char *namespace_name, const char *key, bool preserve_power_screen);

/**
 * @brief 在已有 JSON 上只重置设置字段，保留未知顶层与 weather 扩展字段。
 * @return 新分配的紧凑 JSON；失败返回 nullptr。调用方用 free_playlist_reset_json() 释放。
 * @note 清空 `order` 与 `photos` 中的全部轮播排序和逐张规则,
 *       天气保留凭据但清除经纬度、中文城市字段、点阵引用与位置确认，使地点保持未配置。
 */
char *build_playlist_reset_json(const char *existing, size_t existing_size, size_t &output_size);
void free_playlist_reset_json(char *json);

}  // namespace lumenfolio::storage
