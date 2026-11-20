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

// Drives a full short press (down + release) and returns the release action.
UiAction shortPressFor(UiState &state, uint8_t source, uint32_t now_ms)
{
    band::uiHandle(state, down(source, now_ms));
    return band::uiHandle(state, up(source, now_ms + 50));
}

// Drives a full short press (down + release) and drops the returned action.
void shortPress(UiState &state, uint8_t source, uint32_t now_ms)
{
    (void)shortPressFor(state, source, now_ms);
}

// A short `O` and the action it resolves on release.
UiAction activate(UiState &state, uint32_t now_ms)
{
    band::uiHandle(state, down(kOk, now_ms));
    return band::uiHandle(state, up(kOk, now_ms + 50));
}

// A short `V` and the action it resolves on release.
UiAction pressV(UiState &state, uint32_t now_ms)
{
    band::uiHandle(state, down(kV, now_ms));
    return band::uiHandle(state, up(kV, now_ms + 50));
}

uint8_t &indexOf(UiState &state, band::UiScreen screen)
{
    return state.list_index[static_cast<uint8_t>(screen)];
}

uint8_t &topOf(UiState &state, band::UiScreen screen)
{
    return state.list_top[static_cast<uint8_t>(screen)];
}

void openMenu(UiState &state, uint32_t now_ms)
{
    shortPress(state, kOk, now_ms);
}

void moveTo(UiState &state, band::UiScreen screen, uint8_t row, uint32_t now_ms)
{
    for (uint8_t guard = 0; guard < band::kUiMenuRowCount && indexOf(state, screen) != row;
         ++guard) {
        shortPress(state, kV, now_ms);
        now_ms += 100;
    }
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
    expect(band::uiHandle(state, combo(0b111, 2'000)) == UiAction::Placeholder,
           "all-three placeholder");
    expect(!state.locked, "placeholders do not lock");

    // O+V is the urgent request, not a placeholder.
    state = UiState{};
    expect(band::uiHandle(state, combo(0b101, 3'000)) == UiAction::UrgentRequest,
           "O+V sends an urgent request");
    expect(band::uiScreen(state) == band::UiScreen::Call, "the urgent request opens Call");
    expect(state.request_kind == band::UiRequestKind::Urgent, "request is urgent");
    expect(state.request_state == band::UiRequestState::Sent, "urgent request is sent");
}

void testSleepTimeout()
{
    UiState state;
    band::uiHandle(state, down(kV, 1'000));

    expect((band::uiTick(state, 1'000 + kSleepMs - 1, kSleepMs) & band::kUiTickSleep) == 0,
           "still awake just before timeout");
    expect((band::uiTick(state, 1'000 + kSleepMs, kSleepMs) & band::kUiTickSleep) != 0,
           "sleeps exactly at the timeout");
    expect(state.asleep, "state is asleep");

    // Only the transition reports true.
    expect((band::uiTick(state, 1'000 + 2 * kSleepMs, kSleepMs) & band::kUiTickSleep) == 0,
           "no repeated transitions");
    expect((band::uiTick(state, 1'000 + 3 * kSleepMs, kSleepMs) & band::kUiTickSleep) == 0,
           "still no repeated transitions");

    // Input resets the inactivity timer.
    expect(band::uiHandle(state, up(kV, 40'000)) == UiAction::None, "up wakes and is ignored");
    expect(!state.asleep, "input woke the screen");
    expect((band::uiTick(state, 40'000 + kSleepMs - 1, kSleepMs) & band::kUiTickSleep) == 0,
           "timer restarted from the input");
    expect((band::uiTick(state, 40'000 + kSleepMs, kSleepMs) & band::kUiTickSleep) != 0,
           "sleeps again after the new timeout");
}

void testInputResetsTimerWithoutWake()
{
    UiState state;
    band::uiHandle(state, down(kV, 5'000));
    expect((band::uiTick(state, 20'000, kSleepMs) & band::kUiTickSleep) == 0,
           "20 s of a 30 s timeout");
    band::uiHandle(state, up(kV, 20'000));
    expect((band::uiTick(state, 45'000, kSleepMs) & band::kUiTickSleep) == 0,
           "the up reset the inactivity timer");
    expect((band::uiTick(state, 50'000, kSleepMs) & band::kUiTickSleep) != 0,
           "sleeps 30 s after the last input");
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

void testMenuOpensAndCloses()
{
    UiState state;
    expect(band::uiHandle(state, down(kOk, 1'000)) == UiAction::None, "O waits for release");
    expectEq(state.home_page, 0, "O down does not page");
    expect(band::uiHandle(state, up(kOk, 1'050)) == UiAction::None, "O opens silently");
    expect(band::uiScreen(state) == band::UiScreen::Menu, "O on Home opens the Menu");
    expectEq(state.home_page, 0, "opening the menu does not page");

    expect(band::uiHandle(state, down(kNext, 2'000)) == UiAction::None, "< waits for release");
    expect(band::uiHandle(state, up(kNext, 2'050)) == UiAction::None, "< pops the menu");
    expect(band::uiScreen(state) == band::UiScreen::Home, "back returns to Home");
}

void testListScrollWraps()
{
    UiState state;
    openMenu(state, 1'000);
    const auto menu = band::UiScreen::Menu;
    expectEq(indexOf(state, menu), 0, "menu starts on the first row");

    for (uint8_t i = 1; i < band::kUiMenuRowCount; ++i) {
        shortPress(state, kV, 2'000 + i * 100);
        expectEq(indexOf(state, menu), i, "V moves the menu selection down");
    }
    expectEq(topOf(state, menu), band::kUiMenuRowCount - band::kUiListRows,
             "the window follows the selection to the bottom");

    shortPress(state, kV, 3'000);
    expectEq(indexOf(state, menu), 0, "the selection wraps to the first row");
    expectEq(topOf(state, menu), 0, "the window wraps with the selection");
}

void testMenuActivation()
{
    UiState state;
    openMenu(state, 1'000);
    const auto menu = band::UiScreen::Menu;

    // Rate effort opens the RPE screen.
    expect(activate(state, 2'000) == UiAction::None, "rate effort opens silently");
    expect(band::uiScreen(state) == band::UiScreen::Rpe, "rate effort pushes RPE");
    band::uiHandle(state, longPress(kNext, 2'050));
    expect(band::uiScreen(state) == menu, "long < leaves RPE on the menu path");

    // I'm resting toggles the local flag (upload is real when the relay runs).
    moveTo(state, menu, 1, 2'100);
    expect(activate(state, 2'200) == UiAction::ToggleResting, "menu row 2 toggles resting");
    expect(state.resting, "resting on");
    expect(activate(state, 2'300) == UiAction::ToggleResting, "menu row 2 toggles back");
    expect(!state.resting, "resting off");

    // Call instructor asks for confirmation, then O sends.
    moveTo(state, menu, 2, 2'400);
    expect(activate(state, 2'500) == UiAction::None, "menu row 3 opens confirmation");
    expect(band::uiScreen(state) == band::UiScreen::Call, "call confirmation is on screen");
    expect(state.request_state == band::UiRequestState::Confirm, "request waits for confirm");
    expect(activate(state, 2'550) == UiAction::CallInstructor, "O confirms the call");
    expect(state.request_state == band::UiRequestState::Sent, "the call is sent");
    shortPress(state, kNext, 2'600);
    expect(band::uiScreen(state) == menu, "< returns to the menu");
    expectEq(indexOf(state, menu), 2, "the menu cursor is preserved");

    // The sub-screens open on their first row.
    moveTo(state, menu, 3, 2'600);
    expect(activate(state, 2'700) == UiAction::None, "Connection opens silently");
    expect(band::uiScreen(state) == band::UiScreen::Connection, "menu row 4 pushes Connection");
    shortPress(state, kNext, 2'800);
    expect(band::uiScreen(state) == menu, "back pops to the menu");
    expectEq(indexOf(state, menu), 3, "the menu cursor is preserved");

    moveTo(state, menu, 4, 2'900);
    expect(activate(state, 3'000) == UiAction::None, "Settings opens silently");
    expect(band::uiScreen(state) == band::UiScreen::Settings, "menu row 5 pushes Settings");
    shortPress(state, kNext, 3'100);
    expect(band::uiScreen(state) == menu, "back pops Settings");

    moveTo(state, menu, 5, 3'200);
    expect(activate(state, 3'300) == UiAction::None, "About opens silently");
    expect(band::uiScreen(state) == band::UiScreen::About, "menu row 6 pushes About");
    shortPress(state, kNext, 3'400);
    expect(band::uiScreen(state) == menu, "back pops About");

    moveTo(state, menu, 6, 3'500);
    expect(activate(state, 3'600) == UiAction::None, "Diagnostics opens silently");
    expect(band::uiScreen(state) == band::UiScreen::Diagnostics,
           "menu row 7 pushes Diagnostics");
}

void testConnectionRows()
{
    UiState state;
    openMenu(state, 1'000);
    moveTo(state, band::UiScreen::Menu, 3, 1'100);
    activate(state, 1'200);
    const auto connection = band::UiScreen::Connection;

    expect(activate(state, 1'300) == UiAction::None, "the band id row is informational");
    moveTo(state, connection, 1, 1'400);
    expect(activate(state, 1'500) == UiAction::None, "the Bluetooth row is informational");
    moveTo(state, connection, 2, 1'600);
    expect(activate(state, 1'700) == UiAction::None, "the peer row is informational");
    moveTo(state, connection, 3, 1'800);
    expect(activate(state, 1'900) == UiAction::Placeholder,
           "re-pair has no pairing stack yet");
}

void testSettingsBuzzer()
{
    UiState state;
    openMenu(state, 1'000);
    moveTo(state, band::UiScreen::Menu, 4, 1'100);
    activate(state, 1'200);
    const auto settings = band::UiScreen::Settings;
    expect(band::uiScreen(state) == settings, "Settings is open");
    expect(state.buzzer_on, "the buzzer starts on");

    expect(activate(state, 1'300) == UiAction::ToggleBuzzer, "O mutes the buzzer");
    expect(!state.buzzer_on, "buzzer off");
    expect(activate(state, 1'400) == UiAction::ToggleBuzzer, "O unmutes the buzzer");
    expect(state.buzzer_on, "buzzer on");

    moveTo(state, settings, 1, 1'500);
    expect(state.brightness == 1, "brightness starts at medium");
    expect(activate(state, 1'600) == UiAction::CycleBrightness, "O cycles brightness");
    expect(state.brightness == 2, "medium -> high");
    expect(activate(state, 1'700) == UiAction::CycleBrightness, "O cycles again");
    expect(state.brightness == 0, "high wraps to low");

    shortPress(state, kNext, 1'800);
    expect(band::uiScreen(state) == band::UiScreen::Menu, "back pops Settings");
    expectEq(indexOf(state, band::UiScreen::Menu), 4, "the menu cursor is preserved");
}

void testAboutIsFixed()
{
    UiState state;
    openMenu(state, 1'000);
    moveTo(state, band::UiScreen::Menu, 5, 1'100);
    activate(state, 1'200);
    expect(band::uiScreen(state) == band::UiScreen::About, "About is open");

    expect(activate(state, 1'300) == UiAction::None, "O does nothing on About");
    shortPress(state, kV, 1'400);
    expect(band::uiScreen(state) == band::UiScreen::About, "V does nothing on About");

    shortPress(state, kNext, 1'500);
    expect(band::uiScreen(state) == band::UiScreen::Menu, "< leaves About");
}

void testDiagnosticsPager()
{
    UiState state;
    openMenu(state, 1'000);
    moveTo(state, band::UiScreen::Menu, 6, 1'100);
    activate(state, 1'200);
    const auto diag = band::UiScreen::Diagnostics;
    expect(band::uiScreen(state) == diag, "Diagnostics is open");
    expectEq(state.diag_page, 0, "Diagnostics opens on the IMU page");

    // V scrolls the rows of the current page and wraps.
    for (uint8_t i = 1; i < band::kUiDiagRowCounts[0]; ++i) {
        shortPress(state, kV, 1'300 + i * 100);
        expectEq(indexOf(state, diag), i, "V scrolls the IMU rows");
    }
    shortPress(state, kV, 1'900);
    expectEq(indexOf(state, diag), 0, "IMU rows wrap");

    // O changes pages; a new page starts on its first row.
    expect(activate(state, 2'000) == UiAction::None, "O changes page silently");
    expectEq(state.diag_page, 1, "O moves to the oximeter page");
    expectEq(indexOf(state, diag), 0, "a page change resets the cursor");
    activate(state, 2'100);
    expectEq(state.diag_page, 2, "O moves to the LED page");
    expectEq(indexOf(state, diag), 0, "the LED page opens on the applied pattern");

    // The LED page has no confirm step: V selects and applies in one go.
    expect(pressV(state, 2'200) == UiAction::ApplyLedPattern,
           "V applies the next LED pattern");
    expectEq(indexOf(state, diag), 1, "the cursor moved");
    expectEq(state.led_pattern, 1, "the applied pattern follows the cursor");

    // Leaving and returning selects the running pattern, not row 0. The ring is
    // five pages, so the cycle back to LED is System, Activity, IMU, Oximeter.
    activate(state, 2'300);  // System
    activate(state, 2'350);  // Activity
    expectEq(state.diag_page, 4, "O reaches the activity page");
    expectEq(indexOf(state, diag), 0, "the activity page opens on row 0");

    // V scrolls and wraps the activity rows like any other diagnostics list.
    for (uint8_t i = 1; i < band::kUiDiagRowCounts[4]; ++i) {
        shortPress(state, kV, 2'400 + i * 10);
        expectEq(indexOf(state, diag), i, "V scrolls the activity rows");
    }
    shortPress(state, kV, 2'470);
    expectEq(indexOf(state, diag), 0, "activity rows wrap");

    activate(state, 2'500);  // IMU
    activate(state, 2'550);  // Oximeter
    activate(state, 2'600);  // LED
    expectEq(state.diag_page, 2, "pages wrap back to the LED page");
    expectEq(indexOf(state, diag), 1, "the page reopens on the applied pattern");

    // < backs out to the Menu instead of paging.
    shortPress(state, kNext, 2'700);
    expect(band::uiScreen(state) == band::UiScreen::Menu, "< leaves Diagnostics");
    expectEq(state.diag_page, 2, "backing out keeps the page for next time");

    // Reopening Diagnostics starts from the IMU page again.
    activate(state, 2'800);
    expectEq(state.diag_page, 0, "Diagnostics reopens on the IMU page");
}

void testLongCancelPopsEverything()
{
    UiState state;
    openMenu(state, 1'000);
    moveTo(state, band::UiScreen::Menu, 6, 1'100);
    activate(state, 1'200);
    state.home_page = 3;

    expect(band::uiHandle(state, longPress(kNext, 2'000)) == UiAction::Cancel,
           "long < cancels from a sub-screen");
    expect(band::uiScreen(state) == band::UiScreen::Home, "cancel returns Home");
    expectEq(state.home_page, 0, "cancel resets the Home pager");
}

void testLockBlocksMenu()
{
    UiState state;
    expect(band::uiHandle(state, combo(0b011, 1'000)) == UiAction::ToggleLock, "V+< locks");
    expect(activate(state, 2'000) == UiAction::None, "O is ignored while locked");
    expect(band::uiScreen(state) == band::UiScreen::Home, "locked O does not open the menu");
    shortPress(state, kV, 2'100);
    expectEq(state.home_page, 0, "locked V does not page");
}

void testRpeFlow()
{
    UiState state;
    openMenu(state, 1'000);
    expect(activate(state, 1'100) == UiAction::None, "RPE opens from the menu");
    expect(band::uiScreen(state) == band::UiScreen::Rpe, "RPE screen is open");
    expectEq(state.rpe_draft, band::ui_cfg::kRpeDefault, "RPE starts at the default");

    shortPress(state, kV, 1'200);
    shortPress(state, kV, 1'300);
    expectEq(state.rpe_draft, band::ui_cfg::kRpeDefault + 2, "V adds one");
    shortPress(state, kNext, 1'400);
    expectEq(state.rpe_draft, band::ui_cfg::kRpeDefault + 1, "< subtracts one");

    expect(activate(state, 1'500) == UiAction::SaveRpe, "O saves the RPE");
    expectEq(state.rpe_value, band::ui_cfg::kRpeDefault + 1, "the value is stored");
    expect(band::uiScreen(state) == band::UiScreen::Menu, "saving returns to the menu");

    // Reopening starts on the saved value, and long < leaves without saving.
    expect(activate(state, 1'600) == UiAction::None, "RPE reopens");
    expectEq(state.rpe_draft, state.rpe_value, "the draft starts on the saved value");
    shortPress(state, kV, 1'700);
    expect(band::uiHandle(state, longPress(kNext, 1'800)) == UiAction::None,
           "long < leaves RPE without saving");
    expect(band::uiScreen(state) == band::UiScreen::Menu, "RPE popped to the menu");
    expectEq(state.rpe_value, band::ui_cfg::kRpeDefault + 1, "the saved value is unchanged");
}

void testCallStateMachine()
{
    UiState state;
    expect(band::uiHandle(state, longPress(kOk, 1'000)) == UiAction::CallInstructor,
           "long O sends a call");
    expect(band::uiScreen(state) == band::UiScreen::Call, "the call screen is open");
    expect(state.request_state == band::UiRequestState::Sent, "the call is sent");

    // Acknowledgement keeps the confirmation up for a short dwell.
    band::uiRequestAcknowledged(state, 2'000);
    expect(state.request_state == band::UiRequestState::Acknowledged, "ack is recorded");
    expect(!band::uiTick(state, 2'000 + band::ui_cfg::kAckDwellMs - 1, kSleepMs),
           "the confirmation still shows just before the dwell");
    expect((band::uiTick(state, 2'000 + band::ui_cfg::kAckDwellMs, kSleepMs) &
            band::kUiTickRequestDone) != 0,
           "the confirmation expires after the dwell");
    expect(band::uiScreen(state) == band::UiScreen::Home, "Home returns after the ack");

    // No ack: the request fails, O retries, < inside the undo window cancels.
    expect(band::uiHandle(state, longPress(kOk, 10'000)) == UiAction::CallInstructor,
           "long O sends again");
    expect((band::uiTick(state, 10'000 + band::ui_cfg::kRequestTimeoutMs, kSleepMs) &
            band::kUiTickRequestFailed) != 0,
           "an unacknowledged request fails");
    expect(state.request_state == band::UiRequestState::Failed, "request failed");
    expect(activate(state, 21'000) == UiAction::CallInstructor, "O retries the call");
    expect(state.request_state == band::UiRequestState::Sent, "retry is sent");
    expect(activate(state, 21'100) == UiAction::None, "O on a sent call is silent");
    expect(shortPressFor(state, kNext, 21'200) == UiAction::CancelRequest,
           "< inside the undo window retracts the call");
    expect(state.request_state == band::UiRequestState::Idle, "the request is cancelled");
    expect(band::uiScreen(state) == band::UiScreen::Home, "cancel returns Home");
}

void testCallConfirmation()
{
    UiState state;
    openMenu(state, 1'000);
    moveTo(state, band::UiScreen::Menu, 2, 1'100);
    expect(activate(state, 1'200) == UiAction::None, "the call row asks first");
    expect(state.request_state == band::UiRequestState::Confirm, "request is pending confirm");
    expect(shortPressFor(state, kNext, 1'300) == UiAction::CancelRequest,
           "< cancels the confirmation");
    expect(band::uiScreen(state) == band::UiScreen::Menu, "the menu is still open");
    expect(state.request_state == band::UiRequestState::Idle, "nothing was sent");
}

void testUrgentReplacesCall()
{
    UiState state;
    expect(band::uiHandle(state, longPress(kOk, 1'000)) == UiAction::CallInstructor,
           "a normal call is sent");
    expect((band::uiTick(state, 2'000, kSleepMs) & band::kUiTickSleep) == 0,
           "a live request keeps the screen on");

    // A repeated long O must not restart the request timer.
    expect(band::uiHandle(state, longPress(kOk, 2'100)) == UiAction::None,
           "long O on a live request is ignored");
    expect(state.request_state == band::UiRequestState::Sent, "the request is unchanged");

    // The urgent chord always starts a fresh urgent send.
    expect(band::uiHandle(state, combo(0b101, 3'000)) == UiAction::UrgentRequest,
           "O+V sends urgent even while a call waits");
    expect(state.request_kind == band::UiRequestKind::Urgent, "the request is urgent");
    expect(state.request_state == band::UiRequestState::Sent, "the urgent request is sent");
    expect((band::uiTick(state, 3'000 + band::ui_cfg::kRequestTimeoutMs, kSleepMs) &
            band::kUiTickRequestFailed) != 0,
           "the urgent request still times out if unacked");
}

void testCallLeaveAfterUndo()
{
    UiState state;
    expect(band::uiHandle(state, longPress(kOk, 1'000)) == UiAction::CallInstructor,
           "the call is sent");
    // Past the undo window, leaving must still cancel the queued upload.
    expect(shortPressFor(state, kNext, 1'000 + band::ui_cfg::kUndoWindowMs + 1) ==
               UiAction::CancelRequest,
           "< after the undo window cancels the upload");
    expect(state.request_state == band::UiRequestState::Idle, "the request is cancelled");
}

void testAlertHoldsScreen()
{
    UiState state;
    band::uiRaiseAlert(state, band::UiAlert::AboveZone, 1'000);
    expect((band::uiTick(state, 1'000 + kSleepMs, kSleepMs) & band::kUiTickSleep) == 0,
           "an alert keeps the panel awake");
    expect(!state.asleep, "the screen is still on");

    // Dismissing restarts the idle timer from that moment.
    expect(activate(state, 40'000) == UiAction::DismissAlert, "O dismisses the alert");
    expect((band::uiTick(state, 40'050 + kSleepMs - 1, kSleepMs) & band::kUiTickSleep) == 0,
           "the idle timer restarts after dismissal");
    expect((band::uiTick(state, 40'050 + kSleepMs, kSleepMs) & band::kUiTickSleep) != 0,
           "the screen sleeps one timeout later");
}

void testAlertBlocksLongPress()
{
    UiState state;
    band::uiRaiseAlert(state, band::UiAlert::LinkLost, 1'000);
    expect(band::uiHandle(state, longPress(kOk, 2'000)) == UiAction::None,
           "long O is ignored while an alert is up");
    expect(state.request_state == band::UiRequestState::Idle, "no call was started");
    // The urgent chord stays available as a safety action.
    expect(band::uiHandle(state, combo(0b101, 3'000)) == UiAction::UrgentRequest,
           "the urgent chord still works behind an alert");
}

void testAlertWakesPanel()
{
    UiState state;
    expect((band::uiTick(state, 40'000, kSleepMs) & band::kUiTickSleep) != 0,
           "the idle screen sleeps");
    expect(state.asleep, "asleep before the alert");

    band::uiRaiseAlert(state, band::UiAlert::LinkLost, 41'000);
    expect(!state.asleep, "an alert wakes the panel");
    expect(!state.dimmed, "an alert restores full contrast");
    expect((band::uiTick(state, 41'000 + kSleepMs - 1, kSleepMs) & band::kUiTickSleep) == 0,
           "the alert holds the panel awake");
}

void testLockedSafetyActions()
{
    UiState state;
    expect(band::uiHandle(state, combo(0b011, 1'000)) == UiAction::ToggleLock, "V+< locks");
    band::uiRaiseAlert(state, band::UiAlert::LinkLost, 1'100);
    expect(activate(state, 1'200) == UiAction::DismissAlert,
           "a locked band can still dismiss an alert with O");
    expect(state.alert == band::UiAlert::None, "the alert is cleared");

    expect(band::uiHandle(state, combo(0b101, 1'300)) == UiAction::UrgentRequest,
           "a locked band can still send urgent help");
    expect(state.request_kind == band::UiRequestKind::Urgent, "the request is urgent");
    expect(state.request_state == band::UiRequestState::Sent, "the urgent request is sent");
}

void testConfirmCanSleep()
{
    UiState state;
    openMenu(state, 1'000);
    moveTo(state, band::UiScreen::Menu, 2, 1'100);
    expect(activate(state, 1'200) == UiAction::None, "the call row asks first");
    expect(state.request_state == band::UiRequestState::Confirm, "confirmation is open");
    // 1'250 is the release time of the activation press above.
    expect((band::uiTick(state, 1'250 + kSleepMs, kSleepMs) & band::kUiTickSleep) != 0,
           "a forgotten confirmation still sleeps");
}

void testAlertPriority()
{
    UiState state;
    band::uiRaiseAlert(state, band::UiAlert::AboveZone, 1'000);
    expect(state.alert == band::UiAlert::AboveZone, "above-zone alert is raised");
    band::uiRaiseAlert(state, band::UiAlert::Assignment, 1'100);
    expect(state.alert == band::UiAlert::Assignment, "assignment outranks above-zone");
    band::uiRaiseAlert(state, band::UiAlert::HelpHandled, 1'150, band::ui_cfg::kHelpHandledTtlMs);
    expect(state.alert == band::UiAlert::HelpHandled, "help-handled outranks assignment");
    band::uiRaiseAlert(state, band::UiAlert::LinkLost, 1'200);
    expect(state.alert == band::UiAlert::HelpHandled, "a lower alert cannot replace it");

    // O dismisses the alert instead of opening the Menu.
    expect(activate(state, 1'300) == UiAction::DismissAlert, "O dismisses the alert");
    expect(state.alert == band::UiAlert::None, "the alert is cleared");
    expect(band::uiScreen(state) == band::UiScreen::Home, "dismissing does not open the menu");

    // A ttl alert expires on its own.
    band::uiRaiseAlert(state, band::UiAlert::LowBattery, 2'000, 1'000);
    expect(!(band::uiTick(state, 2'999, kSleepMs) & band::kUiTickAlertExpired),
           "the alert is still up just before its ttl");
    expect((band::uiTick(state, 3'000, kSleepMs) & band::kUiTickAlertExpired) != 0,
           "the alert expires at its ttl");
    expect(state.alert == band::UiAlert::None, "the expired alert is gone");

    band::uiRaiseAlert(state, band::UiAlert::SignalWeak, 4'000);
    band::uiClearAlert(state, band::UiAlert::SignalWeak);
    expect(state.alert == band::UiAlert::None, "the app can clear a condition alert");

    // Staff marking a call handled clears any active Call screen/timer and
    // raises the HelpHandled confirmation alert without a later SendFailed.
    band::uiHandle(state, longPress(kOk, 5'000));
    expect(band::uiScreen(state) == band::UiScreen::Call, "call screen is open");
    expect(state.request_state == band::UiRequestState::Sent, "request is sent");
    band::uiRequestHandled(state, 5'500, band::ui_cfg::kHelpHandledTtlMs);
    expect(state.request_state == band::UiRequestState::Idle, "request state cleared on handled");
    expect(band::uiScreen(state) == band::UiScreen::Home, "Call screen popped on handled");
    expect(state.alert == band::UiAlert::HelpHandled, "HelpHandled alert is showing");
    expect(!(band::uiTick(state, 5'500 + band::ui_cfg::kRequestTimeoutMs, kSleepMs) &
             band::kUiTickRequestFailed),
           "no false SendFailed timeout after HelpHandled");
}

void testDimThenSleep()
{
    UiState state;
    band::uiHandle(state, down(kV, 1'000));
    expect(!(band::uiTick(state, 1'000 + band::ui_cfg::kDimTimeoutMs - 1, kSleepMs) &
             band::kUiTickDim),
           "no dim just before the timeout");
    expect((band::uiTick(state, 1'000 + band::ui_cfg::kDimTimeoutMs, kSleepMs) &
            band::kUiTickDim) != 0,
           "the screen dims at the dim timeout");
    expect(state.dimmed, "dimmed state is set");
    expect(!state.asleep, "dim does not sleep");
    expect((band::uiTick(state, 1'000 + kSleepMs, kSleepMs) & band::kUiTickSleep) != 0,
           "the screen sleeps at the sleep timeout");
    expect(state.asleep, "asleep state is set");

    expect(band::uiHandle(state, down(kV, 40'000)) == UiAction::None, "the first press wakes");
    expect(!state.asleep, "input wakes the screen");
    expect(!state.dimmed, "waking also restores full contrast");
}

void testUrgentClearsAlertAndCancelClearsFailedRequest()
{
    UiState state;
    band::uiRaiseAlert(state, band::UiAlert::AboveZone, 1'000);
    expect(state.alert == band::UiAlert::AboveZone, "alert is active before urgent chord");
    expect(band::uiHandle(state, combo(0b101, 2'000)) == UiAction::UrgentRequest,
           "O+V sends urgent request");
    expect(state.alert == band::UiAlert::None, "urgent chord clears alert so Call screen shows");
    expect(band::uiScreen(state) == band::UiScreen::Call, "Call screen is visible");

    // Time out into Failed, then long < must clear request_state completely.
    (void)band::uiTick(state, 2'000 + band::ui_cfg::kRequestTimeoutMs, kSleepMs);
    expect(state.request_state == band::UiRequestState::Failed, "request timed out");
    expect(band::uiHandle(state, longPress(kNext, 20'000)) == UiAction::Cancel,
           "long < cancels from Failed call");
    expect(state.request_state == band::UiRequestState::Idle, "cancel clears Failed request_state");
    expect(!band::uiRequestActive(state), "no active request after cancel");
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
    testMenuOpensAndCloses();
    testListScrollWraps();
    testMenuActivation();
    testConnectionRows();
    testSettingsBuzzer();
    testAboutIsFixed();
    testDiagnosticsPager();
    testLongCancelPopsEverything();
    testLockBlocksMenu();
    testRpeFlow();
    testCallStateMachine();
    testCallConfirmation();
    testUrgentReplacesCall();
    testCallLeaveAfterUndo();
    testAlertHoldsScreen();
    testAlertBlocksLongPress();
    testAlertWakesPanel();
    testLockedSafetyActions();
    testConfirmCanSleep();
    testAlertPriority();
    testDimThenSleep();
    testUrgentClearsAlertAndCancelClearsFailedRequest();

    if (failures != 0) {
        std::printf("%d check(s) failed\n", failures);
        return 1;
    }
    std::printf("ui_model: all checks passed\n");
    return 0;
}
