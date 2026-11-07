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

UiStatus uiStatusSnapshot()
{
    portENTER_CRITICAL(&g_lock);
    const UiStatus copy = g_status;
    portEXIT_CRITICAL(&g_lock);
    return copy;
}

}  // namespace band
