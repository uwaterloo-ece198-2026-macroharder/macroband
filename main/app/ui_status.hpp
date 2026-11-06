#pragma once

namespace band {

// Link state for the status bar. Written by ble_service and net_task, read by
// the LVGL composer. Identity, assignment and zone fields join this struct once
// their producers exist.
struct UiStatus {
    bool bt_up = false;
    bool wifi_up = false;
};

void uiStatusSetBt(bool up);
void uiStatusSetWifi(bool up);
UiStatus uiStatusSnapshot();

}  // namespace band
