#pragma once

#include <cstdint>

namespace band {

// Pure UI state machine: screen stack, pager/list navigation, lock and sleep.
// No ESP-IDF or FreeRTOS headers: `main/core` builds on the host, so the whole
// navigation contract is testable without a board (see test/ui_model_test.cpp).

enum class UiInputKind : uint8_t {
    Down = 0,
    Up,
    Long,
    Combo,
};

// `source` is the ButtonManager index for Down/Up/Long and a button bitmask
// (bit0 = V, bit1 = <, bit2 = O) for Combo, matching AppEvent.
struct UiInput {
    UiInputKind kind = UiInputKind::Down;
    uint8_t source = 0;
    uint32_t now_ms = 0;
};

enum class UiAction : uint8_t {
    None = 0,
    NextPage,
    ToggleLock,
    ToggleResting,
    CallInstructor,
    Cancel,
    ToggleBuzzer,
    ApplyLedPattern,
    Placeholder,
};

// Screens live on a small fixed stack: Home is the root, `O` on Home pushes the
// Menu, and a sub-screen is pushed from a Menu row (or Home for the menu).
// `<` pops one level; long `<` clears the stack and returns Home.
enum class UiScreen : uint8_t {
    Home = 0,
    Menu,
    Connection,
    Settings,
    About,
    Diagnostics,
};
inline constexpr uint8_t kUiScreenCount = 6;
inline constexpr uint8_t kUiStackDepth = 4;  // Home -> Menu -> sub-screen

// Menu rows, in display order.
enum class UiMenuRow : uint8_t {
    RateEffort = 0,
    Resting,
    CallInstructor,
    Connection,
    Settings,
    About,
    Diagnostics,
};
inline constexpr uint8_t kUiMenuRowCount = 7;

enum class UiConnectionRow : uint8_t {
    BandId = 0,
    Bluetooth,
    Peer,
    Repair,
};
inline constexpr uint8_t kUiConnectionRowCount = 4;

enum class UiSettingsRow : uint8_t {
    Buzzer = 0,
    Brightness,
};
inline constexpr uint8_t kUiSettingsRowCount = 2;

// Diagnostics pages cycle with `O`; `V` scrolls the rows of the current page.
enum class UiDiagPage : uint8_t {
    Imu = 0,
    Oximeter,
    LedTest,
    System,
};
inline constexpr uint8_t kUiDiagPageCount = 4;
inline constexpr uint8_t kUiDiagRowCounts[kUiDiagPageCount] = {5, 4, 4, 5};

// LED test patterns, in list order. `O` applies the selected row.
enum class UiLedPattern : uint8_t {
    Alt = 0,
    Strobe,
    Solid,
    Off,
};
inline constexpr uint8_t kUiLedPatternCount = 4;

// Rows visible at once in the main region. The composer draws a `>` on the
// selected row and `list_top` is kept in range so it stays visible.
inline constexpr uint8_t kUiListRows = 3;

struct UiState {
    UiScreen stack[kUiStackDepth] = {UiScreen::Home};
    uint8_t depth = 1;

    uint8_t home_page = 0;  // 0..kHomePageCount-1

    // One cursor per list screen, so backing out of a sub-screen restores the
    // row the user was on.
    uint8_t list_index[kUiScreenCount]{};
    uint8_t list_top[kUiScreenCount]{};  // first visible row

    uint8_t diag_page = 0;    // 0..kUiDiagPageCount-1
    uint8_t led_pattern = 0;  // applied UiLedPattern
    bool buzzer_on = true;    // Settings; safety cues ignore it (M4)

    bool asleep = false;
    bool locked = false;
    bool resting = false;
    uint32_t last_input_ms = 0;

    // Short presses resolve on release, so a chord does not page on the way in.
    uint8_t pending_mask = 0;  // bit i = button i is down and still owes a short press

    // A press that wakes the screen is consumed instead of navigating. While
    // that hold is still young, a second Down belongs to the same gesture, so
    // it must not navigate either (it may still become a chord).
    uint32_t wake_ms = 0;
    uint8_t wake_source = 0;
    bool wake_guard = false;
};

// A second button pressed inside this window of the waking press is treated as
// part of the hold. Mirrors kButtonChordWindowMs; band_app.cpp asserts that.
inline constexpr uint32_t kUiChordWindowMs = 250;

// The screen currently on top of the stack. `depth` is never 0.
inline UiScreen uiScreen(const UiState &state)
{
    return state.stack[state.depth - 1];
}

// Applies one input and returns the action the app layer has to perform. Lock
// and sleep filtering happen here so callers never re-check them.
UiAction uiHandle(UiState &state, const UiInput &input);

// Puts the UI to sleep after `timeout_ms` without input. Returns true only on
// the transition itself, so the caller can log it once.
bool uiTick(UiState &state, uint32_t now_ms, uint32_t timeout_ms);

}  // namespace band
