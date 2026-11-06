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

// Rows a list screen shows at once. Each row is its own label so the selected
// row can be drawn as an inverted band; row text caps at kLineChars.
inline constexpr uint8_t kListRows = 3;
// Row geometry inside the main region: font height + the main label's line
// space, with a 2 px gap between highlight bands.
inline constexpr int16_t kRowPitch = 12;
inline constexpr int16_t kRowHeight = 10;

// Hint copy. The bottom bar has one slot per physical button — V on the left,
// O in the centre, `<` on the right — so the text lines up with the keys
// instead of listing them in an arbitrary order. Slots are sized in ui_config.
struct HintSet {
    const char *left;
    const char *center;
    const char *right;
};

inline constexpr HintSet kHintHome{"V:PG", "O:MENU", "<:PG"};
inline constexpr HintSet kHintList{"V:DN", "O:OK", "<:BK"};
inline constexpr HintSet kHintAbout{"", "", "<:Bk"};
inline constexpr HintSet kHintDiag{"V:DN", "O:PG", "<:BK"};

// Placeholder tokens for values without a producer. The interaction spec asks
// for a rendered placeholder, never a blank field.
inline constexpr const char *kUnknownNumber = "--";
inline constexpr const char *kUnknownId = "----";
inline constexpr const char *kNotAvailable = "N/A";

// Region rows from the interaction spec §7.
inline constexpr int16_t kStatusY = 0;
inline constexpr int16_t kMainY = 12;
inline constexpr int16_t kTaskY = 46;
inline constexpr int16_t kHintY = 56;

// Hint slots, left to right under V, O and `<`. The widths keep the three from
// colliding: left and right hold 5 glyphs, the centre 6 ("O:Menu").
inline constexpr int16_t kHintLeftX = 0;
inline constexpr int16_t kHintLeftWidth = 40;
inline constexpr int16_t kHintCenterX = 40;
inline constexpr int16_t kHintCenterWidth = 48;
inline constexpr int16_t kHintRightX = 88;
inline constexpr int16_t kHintRightWidth = 40;

}  // namespace band::ui_cfg
