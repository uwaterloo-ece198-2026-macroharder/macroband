#pragma once

#include <cstdint>

namespace band {

// Pure UI state machine for the Home pager, lock and sleep. No ESP-IDF or
// FreeRTOS headers: `main/core` builds on the host, so the whole navigation
// contract is testable without a board (see test/ui_model_test.cpp).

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
    Placeholder,
};

struct UiState {
    uint8_t home_page = 0;   // 0..kHomePageCount-1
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

// Applies one input and returns the action the app layer has to perform. Lock
// and sleep filtering happen here so callers never re-check them.
UiAction uiHandle(UiState &state, const UiInput &input);

// Puts the UI to sleep after `timeout_ms` without input. Returns true only on
// the transition itself, so the caller can log it once.
bool uiTick(UiState &state, uint32_t now_ms, uint32_t timeout_ms);

}  // namespace band
