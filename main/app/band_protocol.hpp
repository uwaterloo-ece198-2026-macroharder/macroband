#pragma once

#include <cstddef>
#include <cstdint>

namespace band {

class AppEventBus;
class SensorStore;
class TimeBase;

// App-visible notices produced by the protocol layer. `AppEventType::Protocol`
// carries one of these in `AppEvent::source`.
enum class ProtocolNotice : uint8_t {
    Assignment = 0,   // set_exercise applied
    Zone,             // set_zone applied
    CueOverZone,      // server asked for the over-zone cue
    CueAssignment,    // server asked for the new-assignment cue
    CueEaseOff,       // server cleared the over-zone state
    CueHelpAck,       // instructor/volunteer marked a help request as handled
    RequestAcked,     // a frame carrying a call/urgent request was acked
};

struct ProtocolCommandResult {
    int32_t cmd_id = 0;
    bool known = false;  // false -> command_ack "ignored"
};

// Wire the protocol layer to the event bus, clock and sensor store. Call once
// from app_main before bleStart().
void protocolInit(AppEventBus &events, TimeBase &time, SensorStore &sensors);

// Ingress from the BLE host task (protocol §3.2 / §5).
ProtocolCommandResult protocolHandleCommand(const char *json, size_t len);
void protocolHandleAck(const char *json, size_t len);

// Outbound session state, written by the app task and read by the frame task.
void protocolSetResting(bool resting);
void protocolSetRpe(uint8_t value);
void protocolQueueRequest(bool urgent);
void protocolCancelRequest();
// The relay link was lost after a request frame was notified but before it was
// acked. Re-open the request so the next frame on reconnect retries it.
void protocolRequestLinkLost();

// Frame assembly for the 5 s producer. Returns the JSON length, or 0 when
// there is no usable clock or the buffer is too small. The caller must call
// protocolFrameSent() only after the notification was accepted.
size_t protocolBuildFrame(char *out, size_t capacity, uint32_t seq, uint32_t now_ms);
void protocolFrameSent(uint32_t seq);

}  // namespace band
