#pragma once

#include <cstdint>

namespace band {

// Pure UI state machine: screen stack, pager/list navigation, requests, alerts,
// lock, dim and sleep. No ESP-IDF or FreeRTOS headers: `main/core` builds on the
// host, so the whole interaction contract is testable without a board (see
// test/ui_model_test.cpp).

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
    UrgentRequest,
    CancelRequest,
    SaveRpe,
    DismissAlert,
    Cancel,
    ToggleBuzzer,
    CycleBrightness,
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
    Rpe,
    Call,
};
inline constexpr uint8_t kUiScreenCount = 8;
inline constexpr uint8_t kUiStackDepth = 4;  // Home -> Menu -> sub-screen -> overlay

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
inline constexpr uint8_t kUiBrightnessLevels = 3;  // Low, Med, High

// Diagnostics pages cycle with `O`; `V` scrolls the rows of the current page.
enum class UiDiagPage : uint8_t {
    Imu = 0,
    Oximeter,
    LedTest,
    System,
    Activity,
};
inline constexpr uint8_t kUiDiagPageCount = 5;
// Activity: Worn, Int, Active, Reps, Time, Qual, Gate (app/screen.cpp).
inline constexpr uint8_t kUiDiagRowCounts[kUiDiagPageCount] = {5, 4, 4, 7, 7};

// LED test patterns, in list order. `O` applies the selected row.
enum class UiLedPattern : uint8_t {
    Alt = 0,
    Strobe,
    Solid,
    Off,
};
inline constexpr uint8_t kUiLedPatternCount = 4;

// Rows visible at once in the main region. The composer draws an inverted band
// on the selected row and `list_top` is kept in range so it stays visible.
inline constexpr uint8_t kUiListRows = 3;

// Full-screen alerts are ordered by priority: a lower value wins. An assignment
// is more important than a zone reminder, and the rest follow the interaction
// spec's order.
enum class UiAlert : uint8_t {
    None = 0,
    HelpHandled,
    Assignment,
    AboveZone,
    LinkLost,
    LowBattery,
    SignalWeak,
};

enum class UiRequestKind : uint8_t {
    Call = 0,
    Urgent,
};

// A request is confirmed before it leaves on the menu path, and long O / the
// urgent chord send immediately. Sent can be undone for kUndoWindowMs; an ack
// keeps the confirmation on screen for kAckDwellMs.
enum class UiRequestState : uint8_t {
    Idle = 0,
    Confirm,
    Sent,
    Acknowledged,
    Failed,
};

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
    uint8_t brightness = 1;   // Settings: 0 low, 1 medium, 2 high

    // RPE draft while the rate-effort screen is open, and the last value the
    // participant confirmed. 0 means "no value yet".
    uint8_t rpe_draft = 5;
    uint8_t rpe_value = 0;

    // Call / urgent state machine. `request_ms` is the send time, or the ack
    // time once acknowledged.
    UiRequestKind request_kind = UiRequestKind::Call;
    UiRequestState request_state = UiRequestState::Idle;
    uint32_t request_ms = 0;

    // Full-screen alert. A zero ttl never expires on its own; the app clears it
    // when the condition goes away.
    UiAlert alert = UiAlert::None;
    uint32_t alert_ms = 0;
    uint32_t alert_ttl_ms = 0;

    bool asleep = false;
    bool dimmed = false;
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

// `uiTick` reports every transition that happened in one pass. Callers act on
// the bits they care about; a quiet tick returns 0.
inline constexpr uint8_t kUiTickDim = 1u << 0;
inline constexpr uint8_t kUiTickSleep = 1u << 1;
inline constexpr uint8_t kUiTickRequestFailed = 1u << 2;
inline constexpr uint8_t kUiTickRequestDone = 1u << 3;
inline constexpr uint8_t kUiTickAlertExpired = 1u << 4;

// The screen currently on top of the stack. `depth` is never 0.
inline UiScreen uiScreen(const UiState &state)
{
    return state.stack[state.depth - 1];
}

// Applies one input and returns the action the app layer has to perform. Lock
// and sleep filtering happen here so callers never re-check them.
UiAction uiHandle(UiState &state, const UiInput &input);

// Advances timers: dim, sleep, request timeout/ack dwell and alert expiry.
uint8_t uiTick(UiState &state, uint32_t now_ms, uint32_t sleep_timeout_ms);

// External results, called by the app when the transport reports them.
void uiRequestAcknowledged(UiState &state, uint32_t now_ms);
void uiRequestHandled(UiState &state, uint32_t now_ms, uint32_t ttl_ms);
void uiRequestFailed(UiState &state, uint32_t now_ms);

// Alert producers. Raising the same alert refreshes its hold time; a lower
// priority alert never replaces a higher one.
void uiRaiseAlert(UiState &state, UiAlert alert, uint32_t now_ms, uint32_t ttl_ms = 0);
void uiClearAlert(UiState &state, UiAlert alert);

// True while a request still owns the screen or is waiting for its result.
bool uiRequestActive(const UiState &state);

}  // namespace band
