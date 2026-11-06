#pragma once

#include <cstddef>
#include <cstdint>

namespace band::ui_cfg {

// ButtonManager indices, fixed by the pin map. See the interaction spec §2:
// V = SW1 (GPIO7), < = SW2 (GPIO5), O = SW3 (GPIO6).
inline constexpr uint8_t kButtonScroll = 0;  // V
inline constexpr uint8_t kButtonNext = 1;    // <
inline constexpr uint8_t kButtonOk = 2;      // O

inline constexpr uint8_t kHomePageCount = 4;

// Idle time before the frame blanks. M1 only clears the frame; real dim/panel
// off is M4.
inline constexpr uint32_t kSleepTimeoutMs = 30000;

// 128 px / 8 px per UNSCII glyph. Every line, including hint copy, stays inside
// this so LVGL never clips a value away from its label.
inline constexpr size_t kLineChars = 16;

// Region rows from the interaction spec §7.
inline constexpr int16_t kStatusY = 0;
inline constexpr int16_t kMainY = 12;
inline constexpr int16_t kTaskY = 46;
inline constexpr int16_t kHintY = 56;

}  // namespace band::ui_cfg
