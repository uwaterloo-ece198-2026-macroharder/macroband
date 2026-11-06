#include "drivers/display_ui.hpp"

#include <cstring>

#include "config/ui_config.hpp"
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

    label_status_ = createLabel(screen, ui_cfg::kStatusY, 0);
    label_main_ = createLabel(screen, ui_cfg::kMainY, 4);
    label_task_ = createLabel(screen, ui_cfg::kTaskY, 0);
    label_hint_ = createLabel(screen, ui_cfg::kHintY, 0);
    // Created last so it draws over the hint line it replaces while held.
    bar_hold_ = createHoldBar(screen);
    if (label_status_ == nullptr || label_main_ == nullptr || label_task_ == nullptr ||
        label_hint_ == nullptr || bar_hold_ == nullptr) {
        return ESP_ERR_NO_MEM;
    }
    lv_label_set_text(label_main_, "MacroBand");

    BaseType_t ok = xTaskCreate(taskEntry, "lvgl_task", 6144, this, 4, &task_);
    if (ok != pdPASS) {
        return ESP_ERR_NO_MEM;
    }

    ESP_LOGI(TAG, "LVGL display ready (%ux%u, I1)",
             static_cast<unsigned>(display.width()), static_cast<unsigned>(display.height()));
    return ESP_OK;
}

lv_obj_t *DisplayUi::createLabel(lv_obj_t *parent, int16_t y, int16_t line_space)
{
    lv_obj_t *label = lv_label_create(parent);
    if (label == nullptr) {
        return nullptr;
    }
    lv_obj_set_style_text_color(label, lv_color_white(), 0);
    // UNSCII 8 is a native 1-bit monospace font, so it stays crisp on the
    // SSD1306. Montserrat is anti-aliased and thresholds poorly at 1 bpp.
    lv_obj_set_style_text_font(label, &lv_font_unscii_8, 0);
    lv_obj_set_style_text_align(label, LV_TEXT_ALIGN_LEFT, 0);
    lv_obj_set_style_text_line_space(label, line_space, 0);
    lv_obj_set_style_pad_all(label, 0, 0);
    lv_obj_set_width(label, display_->width());
    lv_obj_set_pos(label, 0, y);
    // Clip instead of wrap: the composer keeps every line inside 16 glyphs, and
    // a wrapped line would push the region over the next one.
    lv_label_set_long_mode(label, LV_LABEL_LONG_CLIP);
    lv_label_set_text(label, "");
    return label;
}

lv_obj_t *DisplayUi::createHoldBar(lv_obj_t *parent)
{
    lv_obj_t *bar = lv_bar_create(parent);
    if (bar == nullptr) {
        return nullptr;
    }
    lv_obj_set_pos(bar, 0, ui_cfg::kHintY);
    lv_obj_set_size(bar, display_->width(), 8);
    lv_bar_set_range(bar, 0, 100);
    lv_bar_set_value(bar, 0, LV_ANIM_OFF);
    lv_obj_set_style_radius(bar, 0, 0);
    lv_obj_set_style_radius(bar, 0, LV_PART_INDICATOR);
    lv_obj_set_style_pad_all(bar, 0, 0);
    lv_obj_set_style_border_width(bar, 0, 0);
    // The I1 panel thresholds alpha, so both parts are drawn opaque and the
    // colours are swapped for inverted frames in applyFrame().
    lv_obj_set_style_bg_opa(bar, LV_OPA_COVER, 0);
    lv_obj_set_style_bg_color(bar, lv_color_black(), 0);
    lv_obj_set_style_bg_opa(bar, LV_OPA_COVER, LV_PART_INDICATOR);
    lv_obj_set_style_bg_color(bar, lv_color_white(), LV_PART_INDICATOR);
    lv_obj_add_flag(bar, LV_OBJ_FLAG_HIDDEN);
    return bar;
}

void DisplayUi::setComposer(ComposeFn fn, void *ctx)
{
    // Context first: if the LVGL task observes a non-null composer, the context
    // it will be handed is already valid.
    compose_ctx_ = ctx;
    last_compose_ms_ = 0;
    compose_ = fn;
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

void DisplayUi::applyFrame(const UiFrame &frame)
{
    if (!ready() || lock_ == nullptr) {
        return;
    }

    lock();
    if (!has_frame_ || frame.inverted != last_frame_.inverted) {
        const lv_color_t bg = frame.inverted ? lv_color_white() : lv_color_black();
        const lv_color_t fg = frame.inverted ? lv_color_black() : lv_color_white();
        lv_obj_t *screen = lv_screen_active();
        lv_obj_set_style_bg_color(screen, bg, 0);
        lv_obj_set_style_text_color(label_status_, fg, 0);
        lv_obj_set_style_text_color(label_main_, fg, 0);
        lv_obj_set_style_text_color(label_task_, fg, 0);
        lv_obj_set_style_text_color(label_hint_, fg, 0);
        if (bar_hold_ != nullptr) {
            lv_obj_set_style_bg_color(bar_hold_, bg, 0);
            lv_obj_set_style_bg_color(bar_hold_, fg, LV_PART_INDICATOR);
        }
    }

    // Only touched regions are rewritten, so a static screen leaves LVGL
    // invalidated and no 1 KB frame goes over I2C every compose tick.
    if (!has_frame_ || std::strcmp(frame.status, last_frame_.status) != 0) {
        lv_label_set_text(label_status_, frame.status);
    }
    if (!has_frame_ || std::strcmp(frame.main, last_frame_.main) != 0) {
        lv_label_set_text(label_main_, frame.main);
    }
    if (!has_frame_ || std::strcmp(frame.task, last_frame_.task) != 0) {
        lv_label_set_text(label_task_, frame.task);
    }
    if (!has_frame_ || std::strcmp(frame.hint, last_frame_.hint) != 0) {
        lv_label_set_text(label_hint_, frame.hint);
    }

    // Hold progress replaces the hint line while a button is down. Both the
    // value and the visibility are compared, so a static hold only redraws
    // the bar when the percentage changes.
    if (!has_frame_ || frame.hold_percent != last_frame_.hold_percent) {
        if (frame.hold_percent > 0) {
            lv_bar_set_value(bar_hold_, frame.hold_percent, LV_ANIM_OFF);
            if (lv_obj_has_flag(bar_hold_, LV_OBJ_FLAG_HIDDEN)) {
                lv_obj_remove_flag(bar_hold_, LV_OBJ_FLAG_HIDDEN);
                lv_obj_add_flag(label_hint_, LV_OBJ_FLAG_HIDDEN);
            }
        } else if (!lv_obj_has_flag(bar_hold_, LV_OBJ_FLAG_HIDDEN)) {
            lv_obj_add_flag(bar_hold_, LV_OBJ_FLAG_HIDDEN);
            lv_obj_remove_flag(label_hint_, LV_OBJ_FLAG_HIDDEN);
        }
    }

    last_frame_ = frame;
    has_frame_ = true;
    unlock();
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
    if (compose_ == nullptr || label_main_ == nullptr) {
        return;
    }

    const uint32_t now = tickGetCb();
    if (last_compose_ms_ != 0 && (now - last_compose_ms_) < kComposePeriodMs) {
        return;
    }
    last_compose_ms_ = now;

    UiFrame frame{};
    compose_(compose_ctx_, frame);
    applyFrame(frame);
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
