#include "embedded_frame.h"

#include "epd_fb.h"

esp_err_t epd_decode_and_draw_frame(epd_frame_read_fn read, void *context, size_t source_bytes,
                                    uint8_t *drawable, uint8_t *workspace)
{
    if (drawable == nullptr || workspace == nullptr || drawable == workspace) {
        return ESP_ERR_INVALID_ARG;
    }
    const esp_err_t err = epd_frame_decode(read, context, source_bytes, drawable, workspace);
    if (err == ESP_OK) epd_fb_draw_rows(drawable);
    return err;
}
