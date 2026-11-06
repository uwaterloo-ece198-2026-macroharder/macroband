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
            // Home has nothing to scroll, so V and < both advance the page.
            state.home_page = static_cast<uint8_t>((state.home_page + 1) % ui_cfg::kHomePageCount);
            return UiAction::NextPage;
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
                    state.resting = !state.resting;
                    return UiAction::ToggleResting;
                case ui_cfg::kButtonOk:
                    return UiAction::CallInstructor;
                case ui_cfg::kButtonNext:
                    state.home_page = 0;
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
            // Every other chord only has a placeholder effect (M3/M5).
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
