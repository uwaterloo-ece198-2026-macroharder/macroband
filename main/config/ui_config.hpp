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

// Idle time before the panel dims, then blanks. Dim keeps the composed screen
// readable at low contrast; sleep turns the panel off until the next press.
inline constexpr uint32_t kDimTimeoutMs = 20000;
inline constexpr uint32_t kSleepTimeoutMs = 30000;

// Temporary-screen timings. A request is held for kUndoWindowMs so `<` can
// genuinely retract it before the frame task uploads it, a delivered request
// keeps its confirmation on screen for a short dwell, and an unacknowledged
// request fails after kRequestTimeoutMs (5 s undo + 10 s delivery window).
inline constexpr uint32_t kUndoWindowMs = 5000;
inline constexpr uint32_t kAckDwellMs = 3000;
inline constexpr uint32_t kRequestTimeoutMs = 15000;
inline constexpr uint32_t kHelpHandledTtlMs = 6000;

// Alerts. Above-zone and link-lost conditions have to hold for a moment before
// the full-screen alert replaces the current screen, so a single noisy sample
// does not flash the whole panel.
inline constexpr uint32_t kAboveZoneHoldMs = 2000;
inline constexpr uint32_t kLinkLostHoldMs = 10000;
inline constexpr uint32_t kSignalWeakHoldMs = 15000;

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
inline constexpr HintSet kHintLocked{"", "LOCKED", "V+<"};
inline constexpr HintSet kHintList{"V:DN", "O:OK", "<:BK"};
inline constexpr HintSet kHintAbout{"", "", "<:BK"};
inline constexpr HintSet kHintDiag{"V:DN", "O:PG", "<:BK"};
inline constexpr HintSet kHintRpe{"V:+", "O:OK", "<:-"};
inline constexpr HintSet kHintAlert{"", "O:OK", ""};
// Call copy is state-specific: confirmation and retry share the centre slot.
inline constexpr HintSet kHintCallConfirm{"", "O:SEND", "<:BK"};
inline constexpr HintSet kHintCallUndo{"", "", "<UNDO"};
inline constexpr HintSet kHintCallSent{"", "", "<CNCL"};
inline constexpr HintSet kHintCallDone{"", "O:OK", ""};
inline constexpr HintSet kHintCallFailed{"", "O:SEND", "<:BK"};

// Placeholder tokens for values without a producer. The interaction spec asks
// for a rendered placeholder, never a blank field.
inline constexpr const char *kUnknownNumber = "--";
inline constexpr const char *kUnknownClock = "--:--";
inline constexpr const char *kUnknownId = "----";
inline constexpr const char *kNotAvailable = "N/A";

// Settings brightness: SSD1306 contrast per level (kUiBrightnessLevels = 3)
// and the row label. The dim level (24) stays below the lowest so dimming is
// always visible.
inline constexpr uint8_t kBrightnessContrast[3] = {64, 128, 255};
inline constexpr const char *kBrightnessNames[3] = {"Low", "Med", "High"};

// Region rows from the interaction spec §7.
inline constexpr int16_t kStatusY = 0;
inline constexpr int16_t kMainY = 12;
inline constexpr int16_t kTaskY = 46;
inline constexpr int16_t kHintY = 56;

// Status-bar slots, left to right: clock, BT badge, Wi badge, battery. With the
// 8 px UNSCII font the 128 px row is 16 glyphs. Each badge is 20 px wide: a
// 1 px border, a 1 px gap, two 8 px glyphs, then the same on the right, so the
// edge never merges into the letters when the badge is filled. The right-hand
// group is laid out from the panel edge: with a battery it ends at
// kStatusBatteryX, without one the badges slide to the edge so no slot is
// reserved for a missing gauge.
inline constexpr int16_t kStatusClockX = 0;
inline constexpr int16_t kStatusClockWidth = 40;
inline constexpr int16_t kStatusBtX = 48;
inline constexpr int16_t kStatusBtWidth = 20;
inline constexpr int16_t kStatusWifiX = 72;
inline constexpr int16_t kStatusWifiWidth = 20;
// "100%" is the widest battery string; right-align it against the panel edge.
inline constexpr int16_t kStatusBatteryX = 96;
inline constexpr int16_t kStatusBatteryWidth = 32;
inline constexpr int16_t kStatusSlotGap = 4;
inline constexpr int16_t kHintBarHeight = 8;

// RPE scale adopted for the band (spec §6.3): one to ten with a short word.
inline constexpr uint8_t kRpeMin = 1;
inline constexpr uint8_t kRpeMax = 10;
inline constexpr uint8_t kRpeDefault = 5;

// The held-button bar stays hidden for the first fifth of the long-press
// threshold (1.5 s), i.e. 300 ms, so a quick tap never flashes it.
inline constexpr uint8_t kHoldBarMinPercent = 20;

// Status-bar loading blink: a transport or clock that is working towards a
// link alternates its underline on/off with this half-period. The
// composer resolves the phase, so the driver only renders a static decor value.
// All badges share one phase, so badges loading together blink in step.
inline constexpr uint32_t kBadgeBlinkMs = 500;

// Hint slots, left to right under V, O and `<`. The widths keep the three from
// colliding: left and right hold 5 glyphs, the centre 6 ("O:Menu").
inline constexpr int16_t kHintLeftX = 0;
inline constexpr int16_t kHintLeftWidth = 40;
inline constexpr int16_t kHintCenterX = 40;
inline constexpr int16_t kHintCenterWidth = 48;
inline constexpr int16_t kHintRightX = 88;
inline constexpr int16_t kHintRightWidth = 40;

}  // namespace band::ui_cfg
