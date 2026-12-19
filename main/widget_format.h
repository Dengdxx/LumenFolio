#pragma once

#include <cstddef>
#include <cstdint>

/** @brief 组件尾部的固定布局：LFW1/2/3、十枚数字及各自附带的模板素材。 */
inline constexpr size_t kWidgetPrefix = 4 + 10 * 64 * 96 / 8;
inline constexpr size_t kAnnivHeaderW = 1104;
inline constexpr size_t kAnnivHeaderH = 128;
inline constexpr size_t kAnnivHeaderBytes = kAnnivHeaderW * kAnnivHeaderH / 8;
inline constexpr size_t kAnnivHeaderCount = 2;
inline constexpr size_t kAnnivPrefixBytes = kWidgetPrefix + kAnnivHeaderCount * kAnnivHeaderBytes;
inline constexpr size_t kCalSpriteW = 104;
inline constexpr size_t kCalSpriteH = 28;
inline constexpr size_t kCalSpriteBytes = kCalSpriteW * kCalSpriteH / 8;
inline constexpr size_t kCalAtlasCount = 112;
inline constexpr size_t kCalAtlasBytes = kCalAtlasCount * kCalSpriteBytes;
inline constexpr size_t kCalQuoteW = 720;
inline constexpr size_t kCalQuoteH = 36;
inline constexpr size_t kCalQuoteBytes = kCalQuoteW * kCalQuoteH / 8;
inline constexpr size_t kCalQuoteCount = 12;
inline constexpr size_t kCalQuotesBytes = kCalQuoteCount * kCalQuoteBytes;
inline constexpr size_t kCalMaxDays = 1461;
inline constexpr size_t kCalDayBytes = 6;
inline constexpr size_t kCalHeaderBytes =
    kWidgetPrefix + kCalAtlasBytes + kCalQuotesBytes + 4;
inline constexpr size_t kWidgetPayloadMaxBytes = 4096;
inline constexpr size_t kWidgetLimit =
    kCalHeaderBytes + kCalMaxDays * kCalDayBytes + kWidgetPayloadMaxBytes;

/** @brief 支持的组件文件名类型；未知名称返回 none。 */
enum class WidgetKind : uint8_t {
    none,
    calendar,
    memo,
    countdown,
};

/** @brief 严格根据文件名判定组件类型，包含 13 位时间戳实例。 */
WidgetKind widget_filename_kind(const char *name);

/** @brief 返回与元数据 kind 字段一致的英文名称。 */
const char *widget_kind_name(WidgetKind kind);

/** @brief 校验后的组件尾部元数据，供恢复、迁移和编辑接口共用。 */
struct WidgetPayloadInfo {
    WidgetKind kind = WidgetKind::none;
    uint8_t version = 0;
    size_t json_offset = 0;
    bool user_data = false;
};

/**
 * @brief 校验 LFW1/2/3 的固定区、日序索引和完整 UTF-8 JSON 元数据。
 * @param info 可选输出；校验失败时清零。
 * @return 结构和元数据均完整合法时返回 true。
 */
bool widget_payload_inspect(const uint8_t *data, size_t size, WidgetPayloadInfo *info = nullptr);

/** @brief 返回 JSON 起点；不合法时返回 0，供 HTTP 与存储层共用。 */
size_t widget_json_offset(const uint8_t *data, size_t size);

/** @brief 判断元数据是否包含用户输入；恢复生成的空白模板为 false。 */
bool widget_payload_has_user_data(const uint8_t *data, size_t size);
