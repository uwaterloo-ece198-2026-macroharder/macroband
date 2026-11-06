#pragma once

#include <cstdint>

namespace band {

// Link and identity state for the status bar, About and Connection screens.
// Written by ble_service and net_task (links) and by the future pairing path
// (identity); read by the LVGL composer.
//
// Identity has no producer yet: band_number == 0 and an empty participant mean
// "unknown" and the composer renders the placeholders the interaction spec
// asks for (`Band ----`, `P ----`).
struct UiStatus {
    bool bt_up = false;
    bool wifi_up = false;
    uint16_t band_number = 0;   // 0 = not assigned
    char participant[8]{};      // "" = not assigned

    bool hasBandNumber() const { return band_number != 0; }
    bool hasParticipant() const { return participant[0] != '\0'; }
};

void uiStatusSetBt(bool up);
void uiStatusSetWifi(bool up);

// Copies at most sizeof(UiStatus::participant) - 1 characters; always
// terminates. Call once the pairing/assignment path knows the identity.
void uiStatusSetIdentity(uint16_t band_number, const char *participant);

UiStatus uiStatusSnapshot();

}  // namespace band
