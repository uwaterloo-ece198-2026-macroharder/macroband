#include "drivers/display_ui.hpp"

#include <cstring>

#include "config/ui_config.hpp"
#include "esp_lcd_panel_ops.h"
#include "esp_log.h"

namespace band {
namespace {
constexpr const char *TAG = "LVGL_UI";

// Scrollbar on the right edge of the body: 4 px wide over the four text lines
// of the middle (the three body rows plus the task line, 12..53), with a 1 px
// border and a 2 px thumb inside. A 1 px gutter keeps a selected row's band from
// touching the track.
constexpr int16_t kScrollWidth = 4;
constexpr int16_t kScrollX = kDisplayWidth - kScrollWidth;
constexpr int16_t kScrollY = ui_cfg::kMainY;
constexpr int16_t kScrollHeight = ui_cfg::kTaskY + 8 - ui_cfg::kMainY;
constexpr int16_t kScrollBorder = 1;
constexpr int16_t kScrollInnerWidth = kScrollWidth - 2 * kScrollBorder;
constexpr int16_t kScrollInnerHeight = kScrollHeight - 2 * kScrollBorder;
constexpr int16_t kScrollMinThumb = 4;  // never thinner than 4 px
constexpr int16_t kRowWidth = kScrollX - 1;  // 1 px black gutter before the track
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
    // One hint slot per physical button: V left, O centre, `<` right.
    label_hint_left_ = createHintLabel(screen, ui_cfg::kHintLeftX, ui_cfg::kHintLeftWidth,
                                       LV_TEXT_ALIGN_LEFT);
    label_hint_center_ = createHintLabel(screen, ui_cfg::kHintCenterX,
                                         ui_cfg::kHintCenterWidth, LV_TEXT_ALIGN_CENTER);
    label_hint_right_ = createHintLabel(screen, ui_cfg::kHintRightX, ui_cfg::kHintRightWidth,
                                        LV_TEXT_ALIGN_RIGHT);
    // List rows: one label each so the cursor can be an inverted band. They sit
    // on the same rows as the main label and stop short of the scrollbar column
    // so a selected band cannot hide it.
    for (size_t i = 0; i < kRowCount; ++i) {
        label_rows_[i] = createRowLabel(
            screen, static_cast<int16_t>(ui_cfg::kMainY + static_cast<int16_t>(i) * ui_cfg::kRowPitch));
        if (label_rows_[i] == nullptr) {
            return ESP_ERR_NO_MEM;
        }
    }
    createScrollbar(screen);
    if (bar_track_ == nullptr || bar_thumb_ == nullptr) {
        return ESP_ERR_NO_MEM;
    }
    // Created last so it draws over the hint slots it replaces while held.
    bar_hold_ = createHoldBar(screen);
    if (label_status_ == nullptr || label_main_ == nullptr || label_task_ == nullptr ||
        label_hint_left_ == nullptr || label_hint_center_ == nullptr ||
        label_hint_right_ == nullptr || bar_hold_ == nullptr) {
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

lv_obj_t *DisplayUi::createHintLabel(lv_obj_t *parent, int16_t x, int16_t width,
                                    lv_text_align_t align)
{
    lv_obj_t *label = lv_label_create(parent);
    if (label == nullptr) {
        return nullptr;
    }
    lv_obj_set_style_text_color(label, lv_color_white(), 0);
    lv_obj_set_style_text_font(label, &lv_font_unscii_8, 0);
    lv_obj_set_style_text_align(label, align, 0);
    lv_obj_set_style_pad_all(label, 0, 0);
    lv_obj_set_width(label, width);
    lv_obj_set_pos(label, x, ui_cfg::kHintY);
    lv_label_set_long_mode(label, LV_LABEL_LONG_CLIP);
    lv_label_set_text(label, "");
    return label;
}

lv_obj_t *DisplayUi::createRowLabel(lv_obj_t *parent, int16_t y)
{
    lv_obj_t *label = lv_label_create(parent);
    if (label == nullptr) {
        return nullptr;
    }
    lv_obj_set_style_text_color(label, lv_color_white(), 0);
    // Transparent until the row is selected; a selected row flips to a white
    // band with black text, which is the only cursor the 1-bit panel can draw.
    lv_obj_set_style_bg_opa(label, LV_OPA_TRANSP, 0);
    lv_obj_set_style_text_font(label, &lv_font_unscii_8, 0);
    lv_obj_set_style_text_align(label, LV_TEXT_ALIGN_LEFT, 0);
    lv_obj_set_style_pad_all(label, 0, 0);
    lv_obj_set_width(label, kRowWidth);
    lv_obj_set_height(label, ui_cfg::kRowHeight);
    lv_obj_set_pos(label, 0, y);
    lv_label_set_long_mode(label, LV_LABEL_LONG_CLIP);
    lv_label_set_text(label, "");
    lv_obj_add_flag(label, LV_OBJ_FLAG_HIDDEN);
    return label;
}

void DisplayUi::applyRowStyle(lv_obj_t *label, bool selected, bool inverted)
{
    if (label == nullptr) {
        return;
    }
    if (selected) {
        lv_obj_set_style_bg_opa(label, LV_OPA_COVER, 0);
        lv_obj_set_style_bg_color(label, inverted ? lv_color_black() : lv_color_white(), 0);
        lv_obj_set_style_text_color(label, inverted ? lv_color_white() : lv_color_black(), 0);
    } else {
        lv_obj_set_style_bg_opa(label, LV_OPA_TRANSP, 0);
        lv_obj_set_style_text_color(label, inverted ? lv_color_black() : lv_color_white(), 0);
    }
}

void DisplayUi::showHints(bool show)
{
    lv_obj_t *hints[] = {label_hint_left_, label_hint_center_, label_hint_right_};
    for (lv_obj_t *label : hints) {
        if (label == nullptr) {
            continue;
        }
        if (show) {
            lv_obj_remove_flag(label, LV_OBJ_FLAG_HIDDEN);
        } else {
            lv_obj_add_flag(label, LV_OBJ_FLAG_HIDDEN);
        }
    }
}

void DisplayUi::createScrollbar(lv_obj_t *parent)
{
    bar_track_ = lv_obj_create(parent);
    if (bar_track_ != nullptr) {
        lv_obj_remove_style_all(bar_track_);
        lv_obj_set_pos(bar_track_, kScrollX, kScrollY);
        lv_obj_set_size(bar_track_, kScrollWidth, kScrollHeight);
        lv_obj_set_style_bg_opa(bar_track_, LV_OPA_TRANSP, 0);
        lv_obj_set_style_border_width(bar_track_, kScrollBorder, 0);
        lv_obj_set_style_border_color(bar_track_, lv_color_white(), 0);
        lv_obj_set_style_border_opa(bar_track_, LV_OPA_COVER, 0);
        lv_obj_set_style_radius(bar_track_, 0, 0);
        lv_obj_set_style_pad_all(bar_track_, 0, 0);
        lv_obj_clear_flag(bar_track_, LV_OBJ_FLAG_SCROLLABLE);
        lv_obj_add_flag(bar_track_, LV_OBJ_FLAG_HIDDEN);
    }

    bar_thumb_ = lv_obj_create(parent);
    if (bar_thumb_ != nullptr) {
        lv_obj_remove_style_all(bar_thumb_);
        lv_obj_set_pos(bar_thumb_, kScrollX + kScrollBorder, kScrollY + kScrollBorder);
        lv_obj_set_size(bar_thumb_, kScrollInnerWidth, kScrollMinThumb);
        lv_obj_set_style_bg_opa(bar_thumb_, LV_OPA_COVER, 0);
        lv_obj_set_style_bg_color(bar_thumb_, lv_color_white(), 0);
        lv_obj_set_style_radius(bar_thumb_, 0, 0);
        lv_obj_set_style_pad_all(bar_thumb_, 0, 0);
        lv_obj_clear_flag(bar_thumb_, LV_OBJ_FLAG_SCROLLABLE);
        lv_obj_add_flag(bar_thumb_, LV_OBJ_FLAG_HIDDEN);
    }
}

void DisplayUi::updateScrollbar(const UiFrame &frame)
{
    const bool scrollable = frame.scroll_count > kRowCount;
    const bool was_scrollable = has_frame_ && last_frame_.scroll_count > kRowCount;
    if (!has_frame_ || scrollable != was_scrollable) {
        if (scrollable) {
            lv_obj_remove_flag(bar_track_, LV_OBJ_FLAG_HIDDEN);
            lv_obj_remove_flag(bar_thumb_, LV_OBJ_FLAG_HIDDEN);
        } else {
            lv_obj_add_flag(bar_track_, LV_OBJ_FLAG_HIDDEN);
            lv_obj_add_flag(bar_thumb_, LV_OBJ_FLAG_HIDDEN);
        }
    }
    if (!scrollable) {
        return;
    }
    if (has_frame_ && frame.scroll_top == last_frame_.scroll_top &&
        frame.scroll_count == last_frame_.scroll_count) {
        return;
    }

    // Thumb height tracks the fraction of the content on screen, with a 4 px
    // floor; its offset maps the first visible row onto the remaining travel.
    const int16_t content = static_cast<int16_t>(frame.scroll_count);
    const int16_t pages = static_cast<int16_t>(content - static_cast<int16_t>(kRowCount));
    int16_t thumb_h = static_cast<int16_t>(kScrollInnerHeight * kRowCount / content);
    if (thumb_h < kScrollMinThumb) {
        thumb_h = kScrollMinThumb;
    }
    if (thumb_h > kScrollInnerHeight) {
        thumb_h = kScrollInnerHeight;
    }

    const int16_t travel = static_cast<int16_t>(kScrollInnerHeight - thumb_h);
    const int16_t thumb_y = static_cast<int16_t>(
        kScrollY + kScrollBorder +
        (pages > 0 ? static_cast<int16_t>(frame.scroll_top * travel / pages) : 0));

    lv_obj_set_y(bar_thumb_, thumb_y);
    lv_obj_set_height(bar_thumb_, thumb_h);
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
    const bool invert_changed = !has_frame_ || frame.inverted != last_frame_.inverted;
    if (invert_changed) {
        const lv_color_t bg = frame.inverted ? lv_color_white() : lv_color_black();
        const lv_color_t fg = frame.inverted ? lv_color_black() : lv_color_white();
        lv_obj_t *screen = lv_screen_active();
        lv_obj_set_style_bg_color(screen, bg, 0);
        lv_obj_set_style_text_color(label_status_, fg, 0);
        lv_obj_set_style_text_color(label_main_, fg, 0);
        lv_obj_set_style_text_color(label_task_, fg, 0);
        lv_obj_set_style_text_color(label_hint_left_, fg, 0);
        lv_obj_set_style_text_color(label_hint_center_, fg, 0);
        lv_obj_set_style_text_color(label_hint_right_, fg, 0);
        if (bar_hold_ != nullptr) {
            lv_obj_set_style_bg_color(bar_hold_, bg, 0);
            lv_obj_set_style_bg_color(bar_hold_, fg, LV_PART_INDICATOR);
        }
        if (bar_track_ != nullptr) {
            lv_obj_set_style_border_color(bar_track_, fg, 0);
        }
        if (bar_thumb_ != nullptr) {
            lv_obj_set_style_bg_color(bar_thumb_, fg, 0);
        }
    }

    // A list screen fills `rows` and leaves `main` empty: the three row labels
    // replace the body label so each line can be drawn as its own band.
    const bool use_rows = frame.rows[0][0] != '\0';
    const bool had_rows = has_frame_ && last_frame_.rows[0][0] != '\0';
    if (!has_frame_ || use_rows != had_rows) {
        if (use_rows) {
            lv_obj_add_flag(label_main_, LV_OBJ_FLAG_HIDDEN);
            for (lv_obj_t *row : label_rows_) {
                lv_obj_remove_flag(row, LV_OBJ_FLAG_HIDDEN);
            }
        } else {
            lv_obj_remove_flag(label_main_, LV_OBJ_FLAG_HIDDEN);
            for (lv_obj_t *row : label_rows_) {
                lv_obj_add_flag(row, LV_OBJ_FLAG_HIDDEN);
            }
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
    if (!has_frame_ || std::strcmp(frame.hint_left, last_frame_.hint_left) != 0) {
        lv_label_set_text(label_hint_left_, frame.hint_left);
    }
    if (!has_frame_ || std::strcmp(frame.hint_center, last_frame_.hint_center) != 0) {
        lv_label_set_text(label_hint_center_, frame.hint_center);
    }
    if (!has_frame_ || std::strcmp(frame.hint_right, last_frame_.hint_right) != 0) {
        lv_label_set_text(label_hint_right_, frame.hint_right);
    }

    const bool selection_changed = !has_frame_ || frame.selected_row != last_frame_.selected_row;
    for (size_t i = 0; i < kRowCount; ++i) {
        lv_obj_t *row = label_rows_[i];
        if (row == nullptr) {
            continue;
        }
        const bool text_changed =
            !has_frame_ || std::strcmp(frame.rows[i], last_frame_.rows[i]) != 0;
        if (text_changed) {
            lv_label_set_text(row, frame.rows[i]);
        }
        if (text_changed || selection_changed || invert_changed) {
            applyRowStyle(row, static_cast<int8_t>(i) == frame.selected_row, frame.inverted);
        }
    }

    updateScrollbar(frame);

    // Hold progress replaces the hint bar while a button is down. Both the
    // value and the visibility are compared, so a static hold only redraws
    // the bar when the percentage changes.
    if (!has_frame_ || frame.hold_percent != last_frame_.hold_percent) {
        if (frame.hold_percent > 0) {
            lv_bar_set_value(bar_hold_, frame.hold_percent, LV_ANIM_OFF);
            if (lv_obj_has_flag(bar_hold_, LV_OBJ_FLAG_HIDDEN)) {
                lv_obj_remove_flag(bar_hold_, LV_OBJ_FLAG_HIDDEN);
                showHints(false);
            }
        } else if (!lv_obj_has_flag(bar_hold_, LV_OBJ_FLAG_HIDDEN)) {
            lv_obj_add_flag(bar_hold_, LV_OBJ_FLAG_HIDDEN);
            showHints(true);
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
