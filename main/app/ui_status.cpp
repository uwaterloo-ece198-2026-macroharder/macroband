#include "app/ui_status.hpp"

#include <cstddef>

#include "freertos/FreeRTOS.h"

namespace band {
namespace {

portMUX_TYPE g_lock = portMUX_INITIALIZER_UNLOCKED;
UiStatus g_status{};

}  // namespace

void uiStatusSetBt(LinkState state)
{
    portENTER_CRITICAL(&g_lock);
    g_status.bt = state;
    portEXIT_CRITICAL(&g_lock);
}

void uiStatusSetWifi(LinkState state)
{
    portENTER_CRITICAL(&g_lock);
    g_status.wifi = state;
    portEXIT_CRITICAL(&g_lock);
}

void uiStatusSetIdentity(uint16_t band_number, const char *participant)
{
    portENTER_CRITICAL(&g_lock);
    g_status.band_number = band_number;

    // A short copy loop, not strncpy: the critical section must not call into
    // libc, and sizeof() keeps the bound visible.
    size_t i = 0;
    if (participant != nullptr) {
        for (; i + 1 < sizeof(g_status.participant) && participant[i] != '\0'; ++i) {
            g_status.participant[i] = participant[i];
        }
    }
    g_status.participant[i] = '\0';
    portEXIT_CRITICAL(&g_lock);
}

void uiStatusSetAssignment(const char *exercise, uint16_t target_reps)
{
    portENTER_CRITICAL(&g_lock);
    size_t i = 0;
    if (exercise != nullptr) {
        for (; i + 1 < sizeof(g_status.assignment) && exercise[i] != '\0'; ++i) {
            // The protocol names are identifiers (`goblet_squat`); the screen
            // is a 16-glyph line, so show them as words.
            g_status.assignment[i] = exercise[i] == '_' ? ' ' : exercise[i];
        }
    }
    g_status.assignment[i] = '\0';
    g_status.target_reps = target_reps;
    portEXIT_CRITICAL(&g_lock);
}

void uiStatusSetZone(uint16_t low_bpm, uint16_t high_bpm)
{
    portENTER_CRITICAL(&g_lock);
    g_status.zone_low = low_bpm;
    g_status.zone_high = high_bpm;
    portEXIT_CRITICAL(&g_lock);
}

void uiStatusSetBlock(const char *block)
{
    portENTER_CRITICAL(&g_lock);
    size_t i = 0;
    if (block != nullptr) {
        for (; i + 1 < sizeof(g_status.block) && block[i] != '\0'; ++i) {
            g_status.block[i] = block[i];
        }
    }
    g_status.block[i] = '\0';
    portEXIT_CRITICAL(&g_lock);
}

void uiStatusSetAckSeq(int32_t acked_seq)
{
    portENTER_CRITICAL(&g_lock);
    g_status.last_ack_seq = acked_seq;
    portEXIT_CRITICAL(&g_lock);
}

UiStatus uiStatusSnapshot()
{
    portENTER_CRITICAL(&g_lock);
    const UiStatus copy = g_status;
    portEXIT_CRITICAL(&g_lock);
    return copy;
}

}  // namespace band
