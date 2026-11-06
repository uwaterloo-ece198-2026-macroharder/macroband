#include "core/ui_model.hpp"

#include "config/ui_config.hpp"

namespace band {
namespace {

constexpr uint8_t bitFor(uint8_t index)
{
    return static_cast<uint8_t>(1u << index);
}

// V + < toggles the lock. Kept here (not in band_config) because it is a UI
// gesture, not a driver concern.
constexpr uint8_t kLockMask = static_cast<uint8_t>(bitFor(ui_cfg::kButtonScroll) |
                                                   bitFor(ui_cfg::kButtonNext));

// The composer draws the same number of rows and the keyboard cannot scroll
// more of them than the model keeps in view.
static_assert(kUiListRows == ui_cfg::kListRows,
              "UI model and composer must agree on the visible row count");

constexpr uint8_t screenSlot(UiScreen screen)
{
    return static_cast<uint8_t>(screen);
}

// Rows on the current list screen. Screens that are not lists return 0.
uint8_t listCount(const UiState &state)
{
    switch (uiScreen(state)) {
        case UiScreen::Menu:
            return kUiMenuRowCount;
        case UiScreen::Connection:
            return kUiConnectionRowCount;
        case UiScreen::Settings:
            return kUiSettingsRowCount;
        case UiScreen::Diagnostics:
            return kUiDiagRowCounts[state.diag_page % kUiDiagPageCount];
        case UiScreen::Home:
        case UiScreen::About:
            return 0;
    }
    return 0;
}

void resetList(UiState &state, UiScreen screen)
{
    state.list_index[screenSlot(screen)] = 0;
    state.list_top[screenSlot(screen)] = 0;
}

void push(UiState &state, UiScreen screen)
{
    if (state.depth >= kUiStackDepth) {
        return;
    }
    state.stack[state.depth] = screen;
    ++state.depth;
    // A screen opens on its first row; the cursor of the screen below is kept.
    resetList(state, screen);
}

void pop(UiState &state)
{
    if (state.depth > 1) {
        --state.depth;
    }
}

// Puts the selection on `index` and scrolls the window to keep it visible.
// Used by `V` and when a page opens with an already-active row.
void selectRow(UiState &state, uint8_t count, uint8_t index)
{
    if (count == 0) {
        return;
    }

    const uint8_t slot = screenSlot(uiScreen(state));
    uint8_t &selected = state.list_index[slot];
    uint8_t &top = state.list_top[slot];

    selected = index < count ? index : static_cast<uint8_t>(count - 1);

    uint8_t window_top = 0;
    if (selected >= kUiListRows) {
        window_top = static_cast<uint8_t>(selected - (kUiListRows - 1));
    }
    const uint8_t max_top =
        count > kUiListRows ? static_cast<uint8_t>(count - kUiListRows) : 0;
    top = window_top > max_top ? max_top : window_top;
}

// Moves the selection down one row, wrapping. The window follows so the
// selected row is always visible.
void moveDown(UiState &state, uint8_t count)
{
    if (count == 0) {
        return;
    }

    const uint8_t slot = screenSlot(uiScreen(state));
    selectRow(state, count, static_cast<uint8_t>((state.list_index[slot] + 1) % count));
}

UiAction toggleResting(UiState &state)
{
    state.resting = !state.resting;
    return UiAction::ToggleResting;
}

UiAction activateMenuRow(UiState &state)
{
    switch (static_cast<UiMenuRow>(state.list_index[screenSlot(UiScreen::Menu)])) {
        case UiMenuRow::RateEffort:
            return UiAction::Placeholder;  // RPE state machine lands in M3
        case UiMenuRow::Resting:
            return toggleResting(state);
        case UiMenuRow::CallInstructor:
            return UiAction::CallInstructor;
        case UiMenuRow::Connection:
            push(state, UiScreen::Connection);
            return UiAction::None;
        case UiMenuRow::Settings:
            push(state, UiScreen::Settings);
            return UiAction::None;
        case UiMenuRow::About:
            push(state, UiScreen::About);
            return UiAction::None;
        case UiMenuRow::Diagnostics:
            state.diag_page = 0;  // always reopen on the first page
            push(state, UiScreen::Diagnostics);
            return UiAction::None;
    }
    return UiAction::None;
}

// A short press resolves on release. Which key means what depends on the
// screen: `<` is back (or the next page on Home), `O` activates the selected
// row, except on Diagnostics where `O` advances the page.
UiAction shortPress(UiState &state, uint8_t source)
{
    switch (uiScreen(state)) {
        case UiScreen::Home:
            if (source == ui_cfg::kButtonOk) {
                push(state, UiScreen::Menu);
                return UiAction::None;
            }
            // Home has nothing to scroll, so V and < both advance the pager.
            state.home_page =
                static_cast<uint8_t>((state.home_page + 1) % ui_cfg::kHomePageCount);
            return UiAction::NextPage;

        case UiScreen::Menu:
            if (source == ui_cfg::kButtonOk) {
                return activateMenuRow(state);
            }
            if (source == ui_cfg::kButtonScroll) {
                moveDown(state, listCount(state));
            } else if (source == ui_cfg::kButtonNext) {
                pop(state);
            }
            return UiAction::None;

        case UiScreen::Connection:
            if (source == ui_cfg::kButtonOk) {
                // Informational rows do nothing; re-pair has no stack yet.
                if (static_cast<UiConnectionRow>(
                        state.list_index[screenSlot(UiScreen::Connection)]) ==
                    UiConnectionRow::Repair) {
                    return UiAction::Placeholder;
                }
            } else if (source == ui_cfg::kButtonScroll) {
                moveDown(state, listCount(state));
            } else if (source == ui_cfg::kButtonNext) {
                pop(state);
            }
            return UiAction::None;

        case UiScreen::Settings:
            if (source == ui_cfg::kButtonOk) {
                if (static_cast<UiSettingsRow>(
                        state.list_index[screenSlot(UiScreen::Settings)]) ==
                    UiSettingsRow::Buzzer) {
                    state.buzzer_on = !state.buzzer_on;
                    return UiAction::ToggleBuzzer;
                }
                return UiAction::Placeholder;  // brightness has no backlight control
            }
            if (source == ui_cfg::kButtonScroll) {
                moveDown(state, listCount(state));
            } else if (source == ui_cfg::kButtonNext) {
                pop(state);
            }
            return UiAction::None;

        case UiScreen::About:
            if (source == ui_cfg::kButtonNext) {
                pop(state);
            }
            return UiAction::None;

        case UiScreen::Diagnostics:
            if (source == ui_cfg::kButtonScroll) {
                moveDown(state, listCount(state));
                // The LED page has no confirm step: the cursor is the live
                // pattern, so moving it applies the pattern immediately.
                if (state.diag_page == static_cast<uint8_t>(UiDiagPage::LedTest)) {
                    state.led_pattern = state.list_index[screenSlot(UiScreen::Diagnostics)];
                    return UiAction::ApplyLedPattern;
                }
            } else if (source == ui_cfg::kButtonOk) {
                state.diag_page =
                    static_cast<uint8_t>((state.diag_page + 1) % kUiDiagPageCount);
                resetList(state, UiScreen::Diagnostics);
                if (state.diag_page == static_cast<uint8_t>(UiDiagPage::LedTest)) {
                    // Open the LED page on the pattern that is already running.
                    selectRow(state, kUiDiagRowCounts[state.diag_page], state.led_pattern);
                }
            } else if (source == ui_cfg::kButtonNext) {
                pop(state);
            }
            return UiAction::None;
    }

    return UiAction::None;
}

}  // namespace

UiAction uiHandle(UiState &state, const UiInput &input)
{
    state.last_input_ms = input.now_ms;

    // Any input wakes the screen. The waking Down is consumed (it sets no
    // pending short press); a Long or Combo from the same hold still acts.
    const bool was_asleep = state.asleep;
    state.asleep = false;

    switch (input.kind) {
        case UiInputKind::Down: {
            if (was_asleep) {
                state.wake_guard = true;
                state.wake_ms = input.now_ms;
                state.wake_source = input.source;
                state.pending_mask = 0;
                return UiAction::None;
            }
            if (state.wake_guard) {
                if ((input.now_ms - state.wake_ms) <= kUiChordWindowMs) {
                    // The second button of the waking hold: no page turn here.
                    return UiAction::None;
                }
                state.wake_guard = false;
            }
            if (state.locked) {
                return UiAction::None;
            }
            // Resolve on release: acting here would page before a V+< chord can
            // form, because the chord only exists after both buttons are down.
            state.pending_mask = static_cast<uint8_t>(state.pending_mask | bitFor(input.source));
            return UiAction::None;
        }

        case UiInputKind::Up: {
            const uint8_t bit = bitFor(input.source);
            state.wake_guard = false;
            if ((state.pending_mask & bit) == 0) {
                return UiAction::None;
            }
            state.pending_mask = static_cast<uint8_t>(state.pending_mask & ~bit);
            if (state.locked) {
                return UiAction::None;
            }
            return shortPress(state, input.source);
        }

        case UiInputKind::Long:
            state.wake_guard = false;
            state.pending_mask =
                static_cast<uint8_t>(state.pending_mask & ~bitFor(input.source));
            if (state.locked) {
                return UiAction::None;
            }
            switch (input.source) {
                case ui_cfg::kButtonScroll:
                    return toggleResting(state);
                case ui_cfg::kButtonOk:
                    return UiAction::CallInstructor;
                case ui_cfg::kButtonNext:
                    state.home_page = 0;
                    state.depth = 1;
                    return UiAction::Cancel;
                default:
                    return UiAction::None;
            }

        case UiInputKind::Combo:
            state.wake_guard = false;
            state.pending_mask = static_cast<uint8_t>(state.pending_mask & ~input.source);
            if (input.source == kLockMask) {
                state.locked = !state.locked;
                return UiAction::ToggleLock;
            }
            // Every other chord only has a placeholder effect (M3/M4).
            if (state.locked) {
                return UiAction::None;
            }
            return UiAction::Placeholder;
    }

    return UiAction::None;
}

bool uiTick(UiState &state, uint32_t now_ms, uint32_t timeout_ms)
{
    if (state.asleep) {
        return false;
    }
    if ((now_ms - state.last_input_ms) < timeout_ms) {
        return false;
    }
    state.asleep = true;
    state.wake_guard = false;
    state.pending_mask = 0;
    return true;
}

}  // namespace band
