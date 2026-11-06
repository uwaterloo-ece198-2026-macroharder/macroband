#include "app/ui_status.hpp"

#include "freertos/FreeRTOS.h"

namespace band {
namespace {

portMUX_TYPE g_lock = portMUX_INITIALIZER_UNLOCKED;
UiStatus g_status{};

}  // namespace

void uiStatusSetBt(bool up)
{
    portENTER_CRITICAL(&g_lock);
    g_status.bt_up = up;
    portEXIT_CRITICAL(&g_lock);
}

void uiStatusSetWifi(bool up)
{
    portENTER_CRITICAL(&g_lock);
    g_status.wifi_up = up;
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
