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

// O + V is the urgent request; the same gesture table also reserves O + < and
// all three for later (force-disconnect / factory reset), which stay logged
// placeholders for now.
constexpr uint8_t kUrgentMask = static_cast<uint8_t>(bitFor(ui_cfg::kButtonOk) |
                                                     bitFor(ui_cfg::kButtonScroll));

// The composer draws the same number of rows and the keyboard cannot scroll
// more of them than the model keeps in view.
static_assert(kUiListRows == ui_cfg::kListRows,
              "UI model and composer must agree on the visible row count");

constexpr uint8_t screenSlot(UiScreen screen)
{
    return static_cast<uint8_t>(screen);
}

uint8_t alertPriority(UiAlert alert)
{
    return static_cast<uint8_t>(alert);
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
        case UiScreen::Rpe:
        case UiScreen::Call:
            return 0;
    }
    return 0;
}

void resetList(UiState &state, UiScreen screen)
{
    state.list_index[screenSlot(screen)] = 0;
    state.list_top[screenSlot(screen)] = 0;
}

bool push(UiState &state, UiScreen screen)
{
    if (state.depth >= kUiStackDepth) {
        return false;
    }
    state.stack[state.depth] = screen;
    ++state.depth;
    // A screen opens on its first row; the cursor of the screen below is kept.
    resetList(state, screen);
    return true;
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

// Opens the call screen. The menu path starts in Confirm; a long press or the
// urgent chord sends immediately.
void openRequest(UiState &state, UiRequestKind kind, UiRequestState request_state,
                 uint32_t now_ms)
{
    state.request_kind = kind;
    state.request_state = request_state;
    state.request_ms = now_ms;
    if (uiScreen(state) != UiScreen::Call) {
        push(state, UiScreen::Call);
    }
}

UiAction sendRequest(UiState &state, uint32_t now_ms)
{
    state.request_state = UiRequestState::Sent;
    state.request_ms = now_ms;
    return state.request_kind == UiRequestKind::Urgent ? UiAction::UrgentRequest
                                                       : UiAction::CallInstructor;
}

UiAction activateMenuRow(UiState &state, uint32_t now_ms)
{
    switch (static_cast<UiMenuRow>(state.list_index[screenSlot(UiScreen::Menu)])) {
        case UiMenuRow::RateEffort:
            state.rpe_draft = state.rpe_value != 0 ? state.rpe_value : ui_cfg::kRpeDefault;
            push(state, UiScreen::Rpe);
            return UiAction::None;
        case UiMenuRow::Resting:
            return toggleResting(state);
        case UiMenuRow::CallInstructor:
            // The menu path confirms first; O on the confirmation sends it.
            openRequest(state, UiRequestKind::Call, UiRequestState::Confirm, now_ms);
            return UiAction::None;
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
UiAction shortPress(UiState &state, uint8_t source, uint32_t now_ms)
{
    // A full-screen alert owns O; other navigation waits until it is cleared.
    if (state.alert != UiAlert::None) {
        if (source == ui_cfg::kButtonOk) {
            state.alert = UiAlert::None;
            state.alert_ttl_ms = 0;
            return UiAction::DismissAlert;
        }
        return UiAction::None;
    }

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
                return activateMenuRow(state, now_ms);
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
                state.brightness =
                    static_cast<uint8_t>((state.brightness + 1) % kUiBrightnessLevels);
                return UiAction::CycleBrightness;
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

        case UiScreen::Rpe:
            // RPE is the one screen where < is not back: V adds, < subtracts,
            // O confirms and long < leaves without saving.
            if (source == ui_cfg::kButtonScroll) {
                if (state.rpe_draft < ui_cfg::kRpeMax) {
                    ++state.rpe_draft;
                }
            } else if (source == ui_cfg::kButtonNext) {
                if (state.rpe_draft > ui_cfg::kRpeMin) {
                    --state.rpe_draft;
                }
            } else if (source == ui_cfg::kButtonOk) {
                state.rpe_value = state.rpe_draft;
                pop(state);
                return UiAction::SaveRpe;
            }
            return UiAction::None;

        case UiScreen::Call:
            if (source == ui_cfg::kButtonOk) {
                switch (state.request_state) {
                    case UiRequestState::Confirm:
                    case UiRequestState::Failed:
                        return sendRequest(state, now_ms);
                    case UiRequestState::Acknowledged:
                        state.request_state = UiRequestState::Idle;
                        pop(state);
                        return UiAction::None;
                    case UiRequestState::Sent:
                    case UiRequestState::Idle:
                        return UiAction::None;
                }
            } else if (source == ui_cfg::kButtonNext) {
                if (state.request_state == UiRequestState::Confirm) {
                    state.request_state = UiRequestState::Idle;
                    pop(state);
                    return UiAction::CancelRequest;
                }
                if (state.request_state == UiRequestState::Sent &&
                    (now_ms - state.request_ms) < ui_cfg::kUndoWindowMs) {
                    // Still inside the undo window: retract the request.
                    state.request_state = UiRequestState::Idle;
                    pop(state);
                    return UiAction::CancelRequest;
                }
                if (state.request_state == UiRequestState::Sent) {
                    // Leaving the waiting screen also cancels the queued upload,
                    // so a stale request cannot ride a much later frame.
                    state.request_state = UiRequestState::Idle;
                    pop(state);
                    return UiAction::CancelRequest;
                }
                state.request_state = UiRequestState::Idle;
                pop(state);
            }
            return UiAction::None;
    }

    return UiAction::None;
}

UiAction longPress(UiState &state, uint8_t source, uint32_t now_ms)
{
    // An alert owns the buttons until O dismisses it; the urgent chord is the
    // one exception and is handled in the Combo branch.
    if (state.alert != UiAlert::None) {
        return UiAction::None;
    }

    switch (source) {
        case ui_cfg::kButtonScroll:
            return toggleResting(state);

        case ui_cfg::kButtonOk:
            // Long O is the deliberate call gesture: send without the menu's
            // confirmation step. Repeating it while a request is live must not
            // restart the undo/ack timer.
            if (state.request_state == UiRequestState::Sent ||
                state.request_state == UiRequestState::Acknowledged) {
                return UiAction::None;
            }
            openRequest(state, UiRequestKind::Call, UiRequestState::Confirm, now_ms);
            return sendRequest(state, now_ms);

        case ui_cfg::kButtonNext:
            // Long < cancels any pending request and returns Home. The RPE
            // screen uses it as "leave without saving" and stays in the stack
            // below.
            if (uiScreen(state) == UiScreen::Rpe) {
                pop(state);
                return UiAction::None;
            }
            state.request_state = UiRequestState::Idle;
            state.home_page = 0;
            state.depth = 1;
            return UiAction::Cancel;

        default:
            return UiAction::None;
    }
}

}  // namespace

UiAction uiHandle(UiState &state, const UiInput &input)
{
    state.last_input_ms = input.now_ms;

    // Any input wakes the screen and clears the dim step. The waking Down is
    // consumed (it sets no pending short press); a Long or Combo from the same
    // hold still acts.
    const bool was_asleep = state.asleep;
    state.asleep = false;
    state.dimmed = false;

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
                // A locked band still has to be able to clear a safety alert; the
                // press resolves on release like every other short press.
                if (state.alert != UiAlert::None && input.source == ui_cfg::kButtonOk) {
                    state.pending_mask =
                        static_cast<uint8_t>(state.pending_mask | bitFor(input.source));
                }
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
                // A locked band still has to be able to clear a safety alert.
                if (state.alert != UiAlert::None && input.source == ui_cfg::kButtonOk) {
                    state.alert = UiAlert::None;
                    state.alert_ttl_ms = 0;
                    return UiAction::DismissAlert;
                }
                return UiAction::None;
            }
            return shortPress(state, input.source, input.now_ms);
        }

        case UiInputKind::Long:
            state.wake_guard = false;
            state.pending_mask =
                static_cast<uint8_t>(state.pending_mask & ~bitFor(input.source));
            if (state.locked) {
                return UiAction::None;
            }
            return longPress(state, input.source, input.now_ms);

        case UiInputKind::Combo:
            state.wake_guard = false;
            state.pending_mask = static_cast<uint8_t>(state.pending_mask & ~input.source);
            if (input.source == kLockMask) {
                state.locked = !state.locked;
                return UiAction::ToggleLock;
            }
            if (input.source == kUrgentMask) {
                // O + V: urgent help, same states as a call with louder copy.
                // It always starts a fresh send, even when a normal call is
                // already waiting, an alert is showing, or the screen is
                // locked, because the urgent request is a safety action.
                state.alert = UiAlert::None;
                state.alert_ttl_ms = 0;
                openRequest(state, UiRequestKind::Urgent, UiRequestState::Confirm,
                            input.now_ms);
                return sendRequest(state, input.now_ms);
            }
            if (state.locked) {
                return UiAction::None;
            }
            // O + < (force disconnect) and all three (factory reset) are still
            // logged placeholders.
            return UiAction::Placeholder;
    }

    return UiAction::None;
}

uint8_t uiTick(UiState &state, uint32_t now_ms, uint32_t sleep_timeout_ms)
{
    uint8_t flags = 0;

    // An alert or an unresolved request is a reason to keep the panel on: the
    // participant must see it. Treat every blocked tick as fresh activity so
    // the idle timer restarts after the condition clears instead of firing at
    // once.
    const bool hold_awake = state.alert != UiAlert::None ||
                            state.request_state == UiRequestState::Sent ||
                            state.request_state == UiRequestState::Acknowledged;
    if (hold_awake) {
        state.last_input_ms = now_ms;
    }

    const uint32_t idle_ms = now_ms - state.last_input_ms;
    if (!state.asleep) {
        if (!state.dimmed && idle_ms >= ui_cfg::kDimTimeoutMs) {
            state.dimmed = true;
            flags |= kUiTickDim;
        }
        if (idle_ms >= sleep_timeout_ms) {
            state.asleep = true;
            state.dimmed = true;
            state.wake_guard = false;
            state.pending_mask = 0;
            flags |= kUiTickSleep;
        }
    }

    if (state.request_state == UiRequestState::Sent &&
        (now_ms - state.request_ms) >= ui_cfg::kRequestTimeoutMs) {
        state.request_state = UiRequestState::Failed;
        state.request_ms = now_ms;
        flags |= kUiTickRequestFailed;
    }

    if (state.request_state == UiRequestState::Acknowledged &&
        (now_ms - state.request_ms) >= ui_cfg::kAckDwellMs) {
        state.request_state = UiRequestState::Idle;
        if (uiScreen(state) == UiScreen::Call) {
            pop(state);
        }
        flags |= kUiTickRequestDone;
    }

    if (state.alert != UiAlert::None && state.alert_ttl_ms != 0 &&
        (now_ms - state.alert_ms) >= state.alert_ttl_ms) {
        state.alert = UiAlert::None;
        state.alert_ttl_ms = 0;
        flags |= kUiTickAlertExpired;
    }

    return flags;
}

void uiRequestAcknowledged(UiState &state, uint32_t now_ms)
{
    if (state.request_state == UiRequestState::Sent ||
        state.request_state == UiRequestState::Failed) {
        state.request_state = UiRequestState::Acknowledged;
        state.request_ms = now_ms;
    }
}

void uiRequestHandled(UiState &state, uint32_t now_ms, uint32_t ttl_ms)
{
    state.request_state = UiRequestState::Idle;
    if (uiScreen(state) == UiScreen::Call) {
        pop(state);
    }
    uiRaiseAlert(state, UiAlert::HelpHandled, now_ms, ttl_ms);
}

void uiRequestFailed(UiState &state, uint32_t now_ms)
{
    if (state.request_state == UiRequestState::Sent) {
        state.request_state = UiRequestState::Failed;
        state.request_ms = now_ms;
    }
}

void uiRaiseAlert(UiState &state, UiAlert alert, uint32_t now_ms, uint32_t ttl_ms)
{
    if (alert == UiAlert::None) {
        return;
    }

    // Keep a higher-priority alert on screen. A repeated alert of the same kind
    // refreshes its hold time instead of restarting the queue.
    if (state.alert != UiAlert::None && state.alert != alert &&
        alertPriority(state.alert) < alertPriority(alert)) {
        return;
    }

    state.alert = alert;
    state.alert_ms = now_ms;
    state.alert_ttl_ms = ttl_ms;

    // An alert must be visible even when it arrives after the idle timeout. It
    // also restarts the idle timer so it is not blanked again immediately.
    state.asleep = false;
    state.dimmed = false;
    state.last_input_ms = now_ms;
}

void uiClearAlert(UiState &state, UiAlert alert)
{
    if (state.alert == alert) {
        state.alert = UiAlert::None;
        state.alert_ttl_ms = 0;
    }
}

bool uiRequestActive(const UiState &state)
{
    return state.request_state != UiRequestState::Idle;
}

}  // namespace band
