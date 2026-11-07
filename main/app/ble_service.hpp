#pragma once

#include "app/sensor_state.hpp"
#include "app/time_base.hpp"
#include "esp_err.h"

namespace band {

// BLE peripheral that relays protocol messages to a host (protocol §5).
//
// For bring-up the "app" role is played by a Python relay on a laptop, which
// subscribes to `frames`, forwards them to the server, and writes `time` and
// `ack` back. That keeps TLS, certificates, and Wi-Fi credentials off the band.
//
// UUIDs are 16-bit 0xFFF0-range for bring-up; the protocol leaves them TBD and
// production should move to the 128-bit values it specifies.
//
// Ownership: NimBLE runs its own host task; the frame producer runs its own
// task. Call start() once from app_main. `time` and `store` must outlive it.
esp_err_t bleStart(TimeBase &time, SensorStore &store);

// True while a host/relay is connected. The app uses this to fail a request
// immediately instead of waiting for the frame timeout when there is no link.
bool bleRelayConnected();

// Pause/resume advertising around a Wi-Fi association window. The NimBLE host
// task outranks the WPA2 supplicant, and the shared 2.4 GHz radio makes an
// enterprise handshake unreliable while BLE is advertising. Both calls are
// no-ops until bleStart() has run, and they never touch an active connection.
void blePauseAdvertising();
void bleResumeAdvertising();

}  // namespace band
