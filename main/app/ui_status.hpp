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
//
// A link is never just up/down on the status bar: the badge also shows whether
// the transport exists this boot (Disabled), is working towards a link
// (Loading, blinking underline), or is initialised and idle (Standby, solid
// underline). Up keeps the existing inverted badge.
enum class LinkState : uint8_t {
    Disabled = 0,  // no path this boot: strikethrough
    Loading = 1,   // initialising/connecting: blinking underline
    Standby = 2,   // initialised and idle: solid underline
    Up = 3,        // connected: inverted badge
};

struct UiStatus {
    LinkState bt = LinkState::Loading;
    LinkState wifi = LinkState::Loading;
    uint16_t band_number = 0;   // 0 = not assigned
    char participant[8]{};      // "" = not assigned
    // Session state pushed by the server commands (protocol §3.2). The
    // assignment is humanized by the setter (underscores become spaces) and
    // capped at kAssignmentChars-1.
    char assignment[20]{};
    uint16_t target_reps = 0;  // 0 = no target
    uint16_t zone_low = 0;    // 0 = no zone set
    uint16_t zone_high = 0;
    // Session phase pushed by the `set_block` command (protocol §3.2).
    // One of warmup/cardio/strength/cooldown; empty = not yet pushed.
    char block[10]{};
    int32_t last_ack_seq = -1;  // -1 = no ack this boot

    bool hasBandNumber() const { return band_number != 0; }
    bool hasParticipant() const { return participant[0] != '\0'; }
    bool hasAssignment() const { return assignment[0] != '\0'; }
    bool hasZone() const { return zone_low != 0 && zone_high > zone_low; }
    bool hasBlock() const { return block[0] != '\0'; }
    bool btUp() const { return bt == LinkState::Up; }
    bool wifiUp() const { return wifi == LinkState::Up; }
};

void uiStatusSetBt(LinkState state);
void uiStatusSetWifi(LinkState state);

// Copies at most sizeof(UiStatus::participant) - 1 characters; always
// terminates. Call once the pairing/assignment path knows the identity.
void uiStatusSetIdentity(uint16_t band_number, const char *participant);

// Assignment, zone and block commands (protocol §3.2). All are safe from
// the NimBLE host task; the composer only reads a snapshot.
void uiStatusSetAssignment(const char *exercise, uint16_t target_reps);
void uiStatusSetZone(uint16_t low_bpm, uint16_t high_bpm);
void uiStatusSetBlock(const char *block);
void uiStatusSetAckSeq(int32_t acked_seq);

UiStatus uiStatusSnapshot();

}  // namespace band
