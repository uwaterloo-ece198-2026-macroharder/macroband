#include "drivers/display_ui.hpp"

#include <cstdio>
#include <cstring>

#include "esp_lcd_panel_ops.h"
#include "esp_log.h"

namespace band {
namespace {
constexpr const char *TAG = "LVGL_UI";
}

esp_err_t DisplayUi::init(Ssd1306 &display)
{
    if (!display.ready()) {
        return ESP_ERR_INVALID_STATE;
    }

    display_ = &display;
    lock_ = xSemaphoreCreateMutex();
    if (lock_ == nullptr) {
        return ESP_ERR_NO_MEM;
    }

    lv_init();
    lv_tick_set_cb(&DisplayUi::tickGetCb);

    lv_display_ = lv_display_create(display.width(), display.height());
    if (lv_display_ == nullptr) {
        return ESP_ERR_NO_MEM;
    }

    lv_display_set_color_format(lv_display_, LV_COLOR_FORMAT_I1);
    lv_display_set_user_data(lv_display_, this);
    lv_display_set_flush_cb(lv_display_, &DisplayUi::flushCb);
    lv_display_set_buffers(lv_display_, draw_buffer_, nullptr, sizeof(draw_buffer_),
                           LV_DISPLAY_RENDER_MODE_FULL);

    lv_obj_t *screen = lv_screen_active();
    lv_obj_set_style_bg_color(screen, lv_color_black(), 0);
    lv_obj_set_style_bg_opa(screen, LV_OPA_COVER, 0);
    lv_obj_set_style_text_color(screen, lv_color_white(), 0);

    label_ = lv_label_create(screen);
    lv_obj_set_style_text_color(label_, lv_color_white(), 0);
    // UNSCII 8 is a native 1-bit monospace font, so it stays crisp on the
    // SSD1306. Montserrat is anti-aliased and thresholds poorly at 1 bpp.
    lv_obj_set_style_text_font(label_, &lv_font_unscii_8, 0);
    lv_obj_set_style_text_align(label_, LV_TEXT_ALIGN_LEFT, 0);
    lv_obj_set_style_text_line_space(label_, 4, 0);
    lv_obj_set_style_pad_all(label_, 0, 0);
    lv_obj_set_width(label_, display.width());
    lv_obj_set_pos(label_, 0, 6);
    lv_label_set_long_mode(label_, LV_LABEL_LONG_WRAP);
    lv_label_set_text(label_, "MacroBand\nbooting...");

    BaseType_t ok = xTaskCreate(taskEntry, "lvgl_task", 6144, this, 4, &task_);
    if (ok != pdPASS) {
        return ESP_ERR_NO_MEM;
    }

    ESP_LOGI(TAG, "LVGL display ready (%ux%u, I1)",
             static_cast<unsigned>(display.width()), static_cast<unsigned>(display.height()));
    return ESP_OK;
}

void DisplayUi::setComposer(ComposeFn fn, void *ctx)
{
    // Context first: if the LVGL task observes a non-null composer, the context
    // it will be handed is already valid.
    compose_ctx_ = ctx;
    last_compose_ms_ = 0;
    compose_ = fn;
}

void DisplayUi::setText(const char *text)
{
    if (!ready() || lock_ == nullptr) {
        return;
    }
    lock();
    lv_label_set_text(label_, text != nullptr ? text : "");
    unlock();
}

void DisplayUi::setLines(const char *line1, const char *line2,
                         const char *line3, const char *line4)
{
    char buffer[256]{};
    std::snprintf(buffer, sizeof(buffer), "%s\n%s\n%s\n%s",
                  line1 != nullptr ? line1 : "",
                  line2 != nullptr ? line2 : "",
                  line3 != nullptr ? line3 : "",
                  line4 != nullptr ? line4 : "");
    setText(buffer);
}

void DisplayUi::lock()
{
    if (lock_ != nullptr) {
        xSemaphoreTake(lock_, portMAX_DELAY);
    }
}

void DisplayUi::unlock()
{
    if (lock_ != nullptr) {
        xSemaphoreGive(lock_);
    }
}

void DisplayUi::flushCb(lv_display_t *disp, const lv_area_t *area, uint8_t *px_map)
{
    auto *self = static_cast<DisplayUi *>(lv_display_get_user_data(disp));
    if (self == nullptr || self->display_ == nullptr || area == nullptr || px_map == nullptr) {
        return;
    }

    px_map += kPaletteSize;

    const uint16_t hor_res = lv_display_get_physical_horizontal_resolution(disp);
    const int x1 = area->x1;
    const int x2 = area->x2;
    const int y1 = area->y1;
    const int y2 = area->y2;

    for (int y = y1; y <= y2; ++y) {
        for (int x = x1; x <= x2; ++x) {
            const bool on = (px_map[(hor_res >> 3) * y + (x >> 3)] & (1u << (7 - x % 8))) != 0;
            uint8_t *buf = self->oled_buffer_ + hor_res * (y >> 3) + x;
            // SSD1306: bit = 1 lights the pixel. The Adafruit demo uses the
            // same convention (white text, black background).
            if (on) {
                *buf |= static_cast<uint8_t>(1u << (y % 8));
            } else {
                *buf &= static_cast<uint8_t>(~(1u << (y % 8)));
            }
        }
    }

    self->display_->busLock();
    esp_lcd_panel_draw_bitmap(self->display_->panelHandle(), x1, y1, x2 + 1, y2 + 1,
                              self->oled_buffer_);
    self->display_->busUnlock();

    lv_display_flush_ready(disp);
}

uint32_t DisplayUi::tickGetCb()
{
    return static_cast<uint32_t>(esp_timer_get_time() / 1000);
}

void DisplayUi::taskEntry(void *arg)
{
    static_cast<DisplayUi *>(arg)->run();
}

void DisplayUi::composeIfDue()
{
    if (compose_ == nullptr || label_ == nullptr) {
        return;
    }

    const uint32_t now = tickGetCb();
    if (last_compose_ms_ != 0 && (now - last_compose_ms_) < kComposePeriodMs) {
        return;
    }
    last_compose_ms_ = now;

    char buffer[256]{};
    compose_(compose_ctx_, buffer, sizeof(buffer));
    setText(buffer);
}

void DisplayUi::run()
{
    for (;;) {
        composeIfDue();

        lock();
        uint32_t delay_ms = lv_timer_handler();
        unlock();

        if (delay_ms < 10) {
            delay_ms = 10;  // at least one 100 Hz tick
        } else if (delay_ms > 20) {
            delay_ms = 20;
        }
        vTaskDelay(pdMS_TO_TICKS(delay_ms));
    }
}

}  // namespace band
