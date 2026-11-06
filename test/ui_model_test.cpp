// Host test for main/core/ui_model.cpp. No ESP-IDF, no hardware.
//
//   clang++ -std=c++17 -Wall -Wextra -Werror -I main \
//       test/ui_model_test.cpp main/core/ui_model.cpp -o build/host/ui_model_test \
//       && build/host/ui_model_test
//
// Standalone like clock_test.cpp: it must run without a board or a flash cycle.

#include <cstdint>
#include <cstdio>

#include "config/ui_config.hpp"
#include "core/ui_model.hpp"

namespace {

using band::UiAction;
using band::UiInput;
using band::UiInputKind;
using band::UiState;

int failures = 0;

void expect(bool condition, const char *what)
{
    if (!condition) {
        std::printf("FAIL: %s\n", what);
        ++failures;
    }
}

void expectEq(uint64_t actual, uint64_t expected, const char *what)
{
    if (actual != expected) {
        std::printf("FAIL: %s (expected %llu, got %llu)\n", what,
                    static_cast<unsigned long long>(expected),
                    static_cast<unsigned long long>(actual));
        ++failures;
    }
}

// ButtonManager indices, fixed by the pin map.
constexpr uint8_t kV = 0;
constexpr uint8_t kNext = 1;
constexpr uint8_t kOk = 2;

constexpr uint32_t kSleepMs = 30'000;

UiInput down(uint8_t source, uint32_t now_ms)
{
    return UiInput{UiInputKind::Down, source, now_ms};
}

UiInput up(uint8_t source, uint32_t now_ms)
{
    return UiInput{UiInputKind::Up, source, now_ms};
}

UiInput longPress(uint8_t source, uint32_t now_ms)
{
    return UiInput{UiInputKind::Long, source, now_ms};
}

UiInput combo(uint8_t mask, uint32_t now_ms)
{
    return UiInput{UiInputKind::Combo, mask, now_ms};
}

void testPageWrap()
{
    UiState state;
    for (uint8_t i = 0; i < band::ui_cfg::kHomePageCount; ++i) {
        expectEq(static_cast<uint64_t>(state.home_page), i, "page starts where it should");
        // Navigation resolves on release so a chord cannot page on the way in.
        expect(band::uiHandle(state, down(kV, 1'000 + i * 100)) == UiAction::None,
               "a short press waits for the release");
        expectEq(state.home_page, i, "down alone does not page");
        expect(band::uiHandle(state, up(kV, 1'050 + i * 100)) == UiAction::NextPage,
               "release advances the page");
        expectEq(state.home_page, (i + 1) % band::ui_cfg::kHomePageCount, "page increments");
    }
    expectEq(state.home_page, 0, "paging wraps back to Home 1");

    // < pages on Home too; Home has nothing to scroll.
    expect(band::uiHandle(state, down(kNext, 5'000)) == UiAction::None, "< press waits");
    expect(band::uiHandle(state, up(kNext, 5'050)) == UiAction::NextPage,
           "< advances the page on Home");
    expectEq(state.home_page, 1, "< moved one page");
}

void testShortPressResolvesOnRelease()
{
    UiState state;
    expect(band::uiHandle(state, down(kV, 1'000)) == UiAction::None, "down is silent");
    expectEq(state.home_page, 0, "down did not change the page");
    expect(band::uiHandle(state, up(kV, 1'100)) == UiAction::NextPage, "up pages");
    expectEq(state.home_page, 1, "up moved the page");
}

void testChordDoesNotPage()
{
    UiState state;
    expect(band::uiHandle(state, down(kV, 1'000)) == UiAction::None, "V down is silent");
    expect(band::uiHandle(state, down(kNext, 1'100)) == UiAction::None, "< down is silent");
    expectEq(state.home_page, 0, "the chord did not page on the way in");
    expect(band::uiHandle(state, combo(0b011, 2'600)) == UiAction::ToggleLock, "V+< locks");
    expect(band::uiHandle(state, up(kV, 3'000)) == UiAction::None, "combo consumed the press");
    expect(band::uiHandle(state, up(kNext, 3'010)) == UiAction::None, "partner release is ignored");
    expectEq(state.home_page, 0, "releases after a chord do not page");
}

void testWakeOnlyFirstPress()
{
    UiState state;
    expect(band::uiTick(state, 40'000, kSleepMs), "idle input sleeps");
    expect(state.asleep, "state is asleep");

    // The first press only wakes; it does not navigate.
    expect(band::uiHandle(state, down(kV, 41'000)) == UiAction::None, "waking press is consumed");
    expect(!state.asleep, "waking press clears sleep");
    expectEq(state.home_page, 0, "waking press did not page");

    // The same hold still becomes a long press.
    expect(band::uiHandle(state, longPress(kV, 42'500)) == UiAction::ToggleResting,
           "long from the waking press acts");
    expect(state.resting, "resting toggled by the waking hold");
}

void testWakingChordDoesNotPage()
{
    UiState state;
    uiTick(state, 40'000, kSleepMs);
    expect(band::uiHandle(state, down(kV, 41'000)) == UiAction::None, "wake with V");

    // Second button of a waking chord: no page turn, but the combo still acts.
    expect(band::uiHandle(state, down(kNext, 41'100)) == UiAction::None,
           "chord partner of the waking hold does not page");
    expectEq(state.home_page, 0, "waking chord left the page alone");
    expect(band::uiHandle(state, combo(0b011, 42'500)) == UiAction::ToggleLock,
           "chord formed from the waking hold acts");
    expect(state.locked, "waking chord locked the screen");

    // A late second press is a normal navigation press.
    UiState late;
    uiTick(late, 40'000, kSleepMs);
    expect(band::uiHandle(late, down(kV, 41'000)) == UiAction::None, "wake with V");
    expect(band::uiHandle(late, down(kNext, 41'500)) == UiAction::None,
           "late press waits for release");
    expect(band::uiHandle(late, up(kNext, 41'600)) == UiAction::NextPage,
           "press after the chord window pages");
}

void testLock()
{
    UiState state;
    expect(band::uiHandle(state, combo(0b011, 1'000)) == UiAction::ToggleLock, "V+< locks");
    expect(state.locked, "state is locked");

    for (uint8_t i = 0; i < band::ui_cfg::kHomePageCount + 1; ++i) {
        expect(band::uiHandle(state, down(kV, 1'100 + i * 100)) == UiAction::None,
               "down ignored while locked");
    }
    expectEq(state.home_page, 0, "locked navigation changed nothing");
    expect(band::uiHandle(state, longPress(kOk, 2'000)) == UiAction::None,
           "long ignored while locked");
    expect(band::uiHandle(state, longPress(kNext, 2'100)) == UiAction::None,
           "cancel ignored while locked");
    expect(band::uiHandle(state, combo(0b110, 2'200)) == UiAction::None,
           "other chords ignored while locked");

    expect(band::uiHandle(state, combo(0b011, 3'000)) == UiAction::ToggleLock, "V+< unlocks");
    expect(!state.locked, "state is unlocked");
    expect(band::uiHandle(state, down(kV, 3'100)) == UiAction::None, "navigation resumes on press");
    expect(band::uiHandle(state, up(kV, 3'200)) == UiAction::NextPage, "navigation resumes");
}

void testLongMappings()
{
    UiState state;
    state.home_page = 2;

    expect(band::uiHandle(state, longPress(kV, 1'000)) == UiAction::ToggleResting,
           "long V toggles resting");
    expect(state.resting, "resting on");
    expect(band::uiHandle(state, longPress(kV, 3'000)) == UiAction::ToggleResting,
           "long V toggles resting again");
    expect(!state.resting, "resting off");

    expect(band::uiHandle(state, longPress(kOk, 4'000)) == UiAction::CallInstructor,
           "long O calls the instructor");
    expectEq(static_cast<uint64_t>(state.home_page), 2, "call does not move the page");

    expect(band::uiHandle(state, longPress(kNext, 5'000)) == UiAction::Cancel,
           "long < cancels");
    expectEq(static_cast<uint64_t>(state.home_page), 0, "cancel returns to Home 1");
}

void testPlaceholderCombos()
{
    UiState state;
    expect(band::uiHandle(state, combo(0b110, 1'000)) == UiAction::Placeholder, "O+< placeholder");
    expect(band::uiHandle(state, combo(0b101, 1'500)) == UiAction::Placeholder, "O+V placeholder");
    expect(band::uiHandle(state, combo(0b111, 2'000)) == UiAction::Placeholder,
           "all-three placeholder");
    expect(!state.locked, "placeholders do not lock");
}

void testSleepTimeout()
{
    UiState state;
    band::uiHandle(state, down(kV, 1'000));

    expect(!band::uiTick(state, 1'000 + kSleepMs - 1, kSleepMs), "still awake just before timeout");
    expect(band::uiTick(state, 1'000 + kSleepMs, kSleepMs), "sleeps exactly at the timeout");
    expect(state.asleep, "state is asleep");

    // Only the transition reports true.
    expect(!band::uiTick(state, 1'000 + 2 * kSleepMs, kSleepMs), "no repeated transitions");
    expect(!band::uiTick(state, 1'000 + 3 * kSleepMs, kSleepMs), "still no repeated transitions");

    // Input resets the inactivity timer.
    expect(band::uiHandle(state, up(kV, 40'000)) == UiAction::None, "up wakes and is ignored");
    expect(!state.asleep, "input woke the screen");
    expect(!band::uiTick(state, 40'000 + kSleepMs - 1, kSleepMs), "timer restarted from the input");
    expect(band::uiTick(state, 40'000 + kSleepMs, kSleepMs), "sleeps again after the new timeout");
}

void testInputResetsTimerWithoutWake()
{
    UiState state;
    band::uiHandle(state, down(kV, 5'000));
    expect(!band::uiTick(state, 20'000, kSleepMs), "20 s of a 30 s timeout");
    band::uiHandle(state, up(kV, 20'000));
    expect(!band::uiTick(state, 45'000, kSleepMs), "the up reset the inactivity timer");
    expect(band::uiTick(state, 50'000, kSleepMs), "sleeps 30 s after the last input");
}

void testRestingSurvivesLock()
{
    UiState state;
    band::uiHandle(state, longPress(kV, 1'000));
    expect(state.resting, "resting on");
    band::uiHandle(state, combo(0b011, 2'000));
    expect(state.locked, "locked");
    expect(band::uiHandle(state, longPress(kV, 3'000)) == UiAction::None,
           "resting cannot be toggled while locked");
    expect(state.resting, "resting unchanged by a locked press");
}

}  // namespace

int main()
{
    testPageWrap();
    testShortPressResolvesOnRelease();
    testChordDoesNotPage();
    testWakeOnlyFirstPress();
    testWakingChordDoesNotPage();
    testLock();
    testLongMappings();
    testPlaceholderCombos();
    testSleepTimeout();
    testInputResetsTimerWithoutWake();
    testRestingSurvivesLock();

    if (failures != 0) {
        std::printf("%d check(s) failed\n", failures);
        return 1;
    }
    std::printf("ui_model: all checks passed\n");
    return 0;
}
