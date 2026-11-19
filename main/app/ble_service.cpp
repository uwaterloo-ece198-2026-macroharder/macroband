#include "app/ble_service.hpp"

#include <cstdarg>
#include <cstdio>
#include <cstring>

#include "app/band_protocol.hpp"
#include "app/time_zone.hpp"
#include "app/ui_status.hpp"
#include "config/band_config.hpp"
#include "core/imu_record.hpp"
#include "config/net_config.hpp"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/task.h"
#include "host/ble_hs.h"
#include "host/util/util.h"
#include "nimble/nimble_port.h"
#include "nimble/nimble_port_freertos.h"
#include "services/gap/ble_svc_gap.h"
#include "services/gatt/ble_svc_gatt.h"

namespace band {
namespace {

constexpr const char *TAG = "BLE";

// Bring-up UUIDs. See the header: production uses the 128-bit values.
constexpr uint16_t kServiceUuid = 0xFFF0;
constexpr uint16_t kFramesUuid = 0xFFF1;     // notify: `frames` message
constexpr uint16_t kAckUuid = 0xFFF2;        // write: `ack` message
constexpr uint16_t kTimeUuid = 0xFFF3;       // write: 8-byte BE epoch ms
constexpr uint16_t kCommandUuid = 0xFFF4;    // write: `command` message
constexpr uint16_t kCommandAckUuid = 0xFFF5; // notify: `command_ack` message
constexpr uint16_t kRecordUuid = 0xFFF6;     // notify: raw IMU batches (recording)

constexpr uint16_t kPreferredMtu = 247;
constexpr uint32_t kFramePeriodMs = kFrameWindowMs;

uint8_t g_own_addr_type = 0;
portMUX_TYPE g_ble_mux = portMUX_INITIALIZER_UNLOCKED;
uint16_t g_conn_handle = BLE_HS_CONN_HANDLE_NONE;
uint16_t g_frames_handle = 0;
uint16_t g_command_ack_handle = 0;
volatile bool g_frames_subscribed = false;
volatile bool g_command_ack_subscribed = false;
uint32_t g_seq = 0;
bool g_started = false;
// Set while a Wi-Fi attempt is in flight. Every restart path goes through
// startAdvertising(), so one flag covers adv_complete, disconnect, and a failed
// connect; sendFrame() also skips notifications while it is set.
volatile bool g_radio_quiet = false;

uint32_t bleNowMs()
{
    return static_cast<uint32_t>(esp_timer_get_time() / 1000);
}

uint16_t connHandle()
{
    portENTER_CRITICAL(&g_ble_mux);
    const uint16_t handle = g_conn_handle;
    portEXIT_CRITICAL(&g_ble_mux);
    return handle;
}

void setConnHandle(uint16_t handle)
{
    portENTER_CRITICAL(&g_ble_mux);
    g_conn_handle = handle;
    portEXIT_CRITICAL(&g_ble_mux);
}

TimeBase *g_time = nullptr;
SensorStore *g_store = nullptr;

// Raw IMU recording (core/imu_record.hpp, tools/ble_record.py). sensor_task
// only enqueues while a host is subscribed; the record task drains the queue
// and sends one packed batch per notification. With no recorder connected,
// normal operation pays one bool read per sample.
constexpr UBaseType_t kRecordQueueDepth = 64;  // ~2.5 s at 25 Hz
constexpr uint32_t kRecordFlushMs = 200;
constexpr size_t kRecordMaxBatch = 11;         // fits MTU 247
QueueHandle_t g_record_queue = nullptr;
uint16_t g_record_handle = 0;
volatile bool g_record_subscribed = false;
volatile uint32_t g_record_dropped = 0;
uint16_t g_record_seq = 0;

void startAdvertising();
const ble_uuid16_t &serviceUuid();

// ---------------------------------------------------------------- framing

// Protocol §5.2: a message is prefixed with a 2-byte big-endian length and then
// sliced at MTU-3. The relay owns the other end of this contract.
class MessageAssembler {
public:
    static constexpr uint16_t kCapacity = 512;
    // Drop stale partial messages if a slice was lost so the next message starts cleanly.
    static constexpr uint32_t kTimeoutMs = 2000;

    bool feed(const uint8_t *data, uint16_t len, uint32_t now_ms)
    {
        if (data == nullptr || len == 0) {
            return false;
        }
        if (active_ && (now_ms - last_chunk_ms_) > kTimeoutMs) {
            reset();
        }

        if (!active_) {
            if (len < 2) {
                return false;
            }
            const uint16_t announced =
                static_cast<uint16_t>((static_cast<uint16_t>(data[0]) << 8) | data[1]);
            if (announced == 0 || announced > kCapacity || (len - 2) > announced) {
                return false;
            }
            active_ = true;
            expected_ = announced;
            received_ = 0;
            last_chunk_ms_ = now_ms;
            const uint16_t payload = static_cast<uint16_t>(len - 2);
            std::memcpy(buffer_, data + 2, payload);
            received_ = payload;
            return finishIfComplete();
        }

        last_chunk_ms_ = now_ms;
        const uint16_t room = static_cast<uint16_t>(expected_ - received_);
        const uint16_t take = len < room ? len : room;
        std::memcpy(buffer_ + received_, data, take);
        received_ = static_cast<uint16_t>(received_ + take);
        return finishIfComplete();
    }

    const char *data() const { return buffer_; }
    size_t size() const { return expected_; }

    void reset()
    {
        active_ = false;
        expected_ = 0;
        received_ = 0;
        last_chunk_ms_ = 0;
    }

private:
    bool finishIfComplete()
    {
        if (received_ < expected_) {
            return false;
        }
        buffer_[expected_] = '\0';
        return true;
    }

    char buffer_[kCapacity + 1]{};
    uint16_t expected_ = 0;
    uint16_t received_ = 0;
    uint32_t last_chunk_ms_ = 0;
    bool active_ = false;
};

MessageAssembler g_ack_assembler;
MessageAssembler g_command_assembler;

void resetAssemblers()
{
    g_ack_assembler.reset();
    g_command_assembler.reset();
}

// HCI 0x13 = remote user terminated connection. NimBLE does not export the
// name in a public header, so keep the one value we need local.
constexpr uint8_t kHciRemoteUserTerm = 0x13;

// Sends one framed message, resolving the value handle on first use. Returns
// false when any slice could not be notified.
bool notifyMessage(const ble_uuid16_t &uuid, uint16_t &value_handle, const char *data,
                   size_t len)
{
    const uint16_t conn = connHandle();
    if (conn == BLE_HS_CONN_HANDLE_NONE || data == nullptr || len == 0) {
        return false;
    }

    if (value_handle == 0) {
        uint16_t def_handle = 0;
        if (ble_gatts_find_chr(&serviceUuid().u, &uuid.u, &def_handle, &value_handle) != 0 ||
            value_handle == 0) {
            ESP_LOGW(TAG, "characteristic not found");
            return false;
        }
    }

    uint16_t mtu = ble_att_mtu(conn);
    if (mtu < 23) {
        mtu = 23;
    }
    uint16_t chunk = static_cast<uint16_t>(mtu - 3);
    if (chunk > 244) {
        chunk = 244;
    }
    if (chunk < 3) {
        chunk = 3;
    }

    uint8_t first[244]{};
    size_t offset = 0;
    bool first_slice = true;
    bool sent_any = false;
    while (offset < len) {
        const uint8_t *slice = nullptr;
        size_t slice_len = 0;
        if (first_slice) {
            const size_t payload = (len < static_cast<size_t>(chunk - 2)) ? len : chunk - 2;
            first[0] = static_cast<uint8_t>((len >> 8) & 0xFF);
            first[1] = static_cast<uint8_t>(len & 0xFF);
            std::memcpy(first + 2, data, payload);
            slice = first;
            slice_len = payload + 2;
            offset = payload;
            first_slice = false;
        } else {
            const size_t remaining = len - offset;
            slice_len = remaining < chunk ? remaining : chunk;
            slice = reinterpret_cast<const uint8_t *>(data) + offset;
            offset += slice_len;
        }

        os_mbuf *om = ble_hs_mbuf_from_flat(slice, static_cast<uint16_t>(slice_len));
        if (om == nullptr) {
            ESP_LOGW(TAG, "notify: no mbuf");
            if (sent_any) {
                // A partial framed message would desynchronise the host's
                // reassembler. Drop the link so both ends restart cleanly.
                ble_gap_terminate(conn, kHciRemoteUserTerm);
            }
            return false;
        }
        const int rc = ble_gatts_notify_custom(conn, value_handle, om);
        if (rc != 0) {
            ESP_LOGW(TAG, "notify failed rc=%d", rc);
            if (sent_any) {
                ble_gap_terminate(conn, kHciRemoteUserTerm);
            }
            return false;
        }
        sent_any = true;
    }
    return true;
}

// ---------------------------------------------------------------- GATT access

int framesAccess(uint16_t conn_handle, uint16_t attr_handle,
                 ble_gatt_access_ctxt *ctxt, void *arg)
{
    (void)conn_handle;
    (void)arg;
    g_frames_handle = attr_handle;
    if (ctxt->op != BLE_GATT_ACCESS_OP_READ_CHR) {
        return BLE_ATT_ERR_UNLIKELY;
    }
    return 0;
}

int recordAccess(uint16_t conn_handle, uint16_t attr_handle,
                 ble_gatt_access_ctxt *ctxt, void *arg)
{
    (void)conn_handle;
    (void)arg;
    g_record_handle = attr_handle;
    if (ctxt->op != BLE_GATT_ACCESS_OP_READ_CHR) {
        return BLE_ATT_ERR_UNLIKELY;
    }
    return 0;
}

int commandAckAccess(uint16_t conn_handle, uint16_t attr_handle,
                     ble_gatt_access_ctxt *ctxt, void *arg)
{
    (void)conn_handle;
    (void)arg;
    g_command_ack_handle = attr_handle;
    if (ctxt->op != BLE_GATT_ACCESS_OP_READ_CHR) {
        return BLE_ATT_ERR_UNLIKELY;
    }
    return 0;
}

int ackAccess(uint16_t conn_handle, uint16_t attr_handle,
              ble_gatt_access_ctxt *ctxt, void *arg)
{
    (void)conn_handle;
    (void)attr_handle;
    (void)arg;
    if (ctxt->op != BLE_GATT_ACCESS_OP_WRITE_CHR) {
        return BLE_ATT_ERR_UNLIKELY;
    }

    uint8_t chunk[256] = {};
    uint16_t len = sizeof(chunk);
    if (ble_hs_mbuf_to_flat(ctxt->om, chunk, sizeof(chunk), &len) != 0) {
        return BLE_ATT_ERR_UNLIKELY;
    }
    if (g_ack_assembler.feed(chunk, len, bleNowMs())) {
        protocolHandleAck(g_ack_assembler.data(), g_ack_assembler.size());
        g_ack_assembler.reset();
    }
    return 0;
}

int timeAccess(uint16_t conn_handle, uint16_t attr_handle,
               ble_gatt_access_ctxt *ctxt, void *arg)
{
    (void)conn_handle;
    (void)attr_handle;
    (void)arg;

    // Read: 1 byte, non-zero when the band already has a clock. The host reads
    // this first so it does not send time that another transport already set.
    if (ctxt->op == BLE_GATT_ACCESS_OP_READ_CHR) {
        const uint8_t status = (g_time != nullptr && g_time->synced()) ? 1 : 0;
        if (os_mbuf_append(ctxt->om, &status, sizeof(status)) != 0) {
            return BLE_ATT_ERR_INSUFFICIENT_RES;
        }
        return 0;
    }
    if (ctxt->op != BLE_GATT_ACCESS_OP_WRITE_CHR || g_time == nullptr) {
        return BLE_ATT_ERR_UNLIKELY;
    }

    // Write: 8-byte big-endian Unix epoch ms + 4-byte big-endian signed UTC
    // offset in seconds. The offset travels with the clock so a relay-only boot
    // never needs the IP-geolocation lookup.
    constexpr uint16_t kPayloadLen = 12;
    constexpr uint64_t kMinEpochMs = 1'600'000'000'000ull;  // 2020-09-13
    constexpr uint64_t kMaxEpochMs = 4'102'444'800'000ull;  // 2100-01-01

    if (OS_MBUF_PKTLEN(ctxt->om) != kPayloadLen) {
        ESP_LOGW(TAG, "time write must be %u bytes, got %u",
                 static_cast<unsigned>(kPayloadLen),
                 static_cast<unsigned>(OS_MBUF_PKTLEN(ctxt->om)));
        return BLE_ATT_ERR_INVALID_ATTR_VALUE_LEN;
    }

    uint8_t data[kPayloadLen] = {};
    uint16_t len = sizeof(data);
    if (ble_hs_mbuf_to_flat(ctxt->om, data, sizeof(data), &len) != 0 ||
        len != sizeof(data)) {
        return BLE_ATT_ERR_INVALID_ATTR_VALUE_LEN;
    }

    uint64_t epoch_ms = 0;
    for (uint8_t i = 0; i < 8; ++i) {
        epoch_ms = (epoch_ms << 8) | data[i];
    }
    uint32_t raw_offset = 0;
    for (uint8_t i = 8; i < 12; ++i) {
        raw_offset = (raw_offset << 8) | data[i];
    }
    const int32_t offset_seconds = static_cast<int32_t>(raw_offset);

    if (epoch_ms < kMinEpochMs || epoch_ms >= kMaxEpochMs) {
        ESP_LOGW(TAG, "time write rejected (epoch=%llu out of range)",
                 static_cast<unsigned long long>(epoch_ms));
        return BLE_ATT_ERR_INVALID_ATTR_VALUE_LEN;
    }
    if (offset_seconds < -net_cfg::kTimeZoneMaxOffsetSeconds ||
        offset_seconds > net_cfg::kTimeZoneMaxOffsetSeconds) {
        ESP_LOGW(TAG, "time write rejected (offset=%ld s out of range)",
                 static_cast<long>(offset_seconds));
        return BLE_ATT_ERR_INVALID_ATTR_VALUE_LEN;
    }

    // The offset travels with the clock update, but it is still useful when
    // another transport owns the clock for this boot. Apply it before the
    // sync acceptance check so a rejected BLE time sample does not drop the
    // relay's local offset.
    timeZoneSetOffsetSeconds(offset_seconds);

    // Runs in the NimBLE host task. syncToServer rejects this sample when Wi-Fi
    // or SNTP already owns the clock for this boot.
    const Clock::Sync result = g_time->syncToServer(epoch_ms, 0, TimeSource::Ble);
    if (!result.accepted) {
        ESP_LOGW(TAG, "time write ignored (epoch=%llu)",
                 static_cast<unsigned long long>(epoch_ms));
        return 0;
    }
    char label[16]{};
    timeZoneFormatOffset(label, sizeof(label));
    ESP_LOGI(TAG, "time write accepted (epoch=%llu, offset %ld s %s, delta %ld ms%s)",
             static_cast<unsigned long long>(epoch_ms), static_cast<long>(offset_seconds), label,
             static_cast<long>(result.delta_ms), result.stepped ? ", stepped" : "");
    return 0;
}

void sendCommandAck(int32_t cmd_id, bool applied);

int commandAccess(uint16_t conn_handle, uint16_t attr_handle,
                  ble_gatt_access_ctxt *ctxt, void *arg)
{
    (void)conn_handle;
    (void)attr_handle;
    (void)arg;
    if (ctxt->op != BLE_GATT_ACCESS_OP_WRITE_CHR) {
        return BLE_ATT_ERR_UNLIKELY;
    }

    uint8_t chunk[256] = {};
    uint16_t len = sizeof(chunk);
    if (ble_hs_mbuf_to_flat(ctxt->om, chunk, sizeof(chunk), &len) != 0) {
        return BLE_ATT_ERR_UNLIKELY;
    }
    if (g_command_assembler.feed(chunk, len, bleNowMs())) {
        const ProtocolCommandResult result =
            protocolHandleCommand(g_command_assembler.data(), g_command_assembler.size());
        g_command_assembler.reset();
        if (result.cmd_id != 0) {
            sendCommandAck(result.cmd_id, result.known);
        }
    }
    return 0;
}

// NimBLE's tables are C aggregates: 16-bit UUIDs need real objects in C++
// (the DECLARE macros take the address of a compound literal), and partial
// designated initializers are normal here.
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wmissing-field-initializers"

static const ble_uuid16_t kServiceUuidDef = BLE_UUID16_INIT(kServiceUuid);
static const ble_uuid16_t kFramesUuidDef = BLE_UUID16_INIT(kFramesUuid);
static const ble_uuid16_t kAckUuidDef = BLE_UUID16_INIT(kAckUuid);
static const ble_uuid16_t kTimeUuidDef = BLE_UUID16_INIT(kTimeUuid);
static const ble_uuid16_t kCommandUuidDef = BLE_UUID16_INIT(kCommandUuid);
static const ble_uuid16_t kCommandAckUuidDef = BLE_UUID16_INIT(kCommandAckUuid);
static const ble_uuid16_t kRecordUuidDef = BLE_UUID16_INIT(kRecordUuid);

const ble_uuid16_t &serviceUuid()
{
    return kServiceUuidDef;
}

const ble_gatt_chr_def kCharacteristics[] = {
    {
        .uuid = &kFramesUuidDef.u,
        .access_cb = framesAccess,
        .flags = BLE_GATT_CHR_F_NOTIFY | BLE_GATT_CHR_F_READ,
    },
    {
        .uuid = &kAckUuidDef.u,
        .access_cb = ackAccess,
        .flags = BLE_GATT_CHR_F_WRITE | BLE_GATT_CHR_F_WRITE_NO_RSP,
    },
    {
        .uuid = &kTimeUuidDef.u,
        .access_cb = timeAccess,
        .flags = BLE_GATT_CHR_F_READ | BLE_GATT_CHR_F_WRITE | BLE_GATT_CHR_F_WRITE_NO_RSP,
    },
    {
        .uuid = &kCommandUuidDef.u,
        .access_cb = commandAccess,
        .flags = BLE_GATT_CHR_F_WRITE | BLE_GATT_CHR_F_WRITE_NO_RSP,
    },
    {
        .uuid = &kCommandAckUuidDef.u,
        .access_cb = commandAckAccess,
        .flags = BLE_GATT_CHR_F_NOTIFY | BLE_GATT_CHR_F_READ,
    },
    {
        .uuid = &kRecordUuidDef.u,
        .access_cb = recordAccess,
        .flags = BLE_GATT_CHR_F_NOTIFY | BLE_GATT_CHR_F_READ,
    },
    {0},
};

const ble_gatt_svc_def kServices[] = {
    {
        .type = BLE_GATT_SVC_TYPE_PRIMARY,
        .uuid = &kServiceUuidDef.u,
        .characteristics = kCharacteristics,
    },
    {0},
};

#pragma GCC diagnostic pop

// ---------------------------------------------------------------- frame output

uint16_t resolveHandle(const ble_uuid16_t &uuid, uint16_t &cache)
{
    if (cache == 0) {
        uint16_t def_handle = 0;
        uint16_t value_handle = 0;
        if (ble_gatts_find_chr(&serviceUuid().u, &uuid.u, &def_handle, &value_handle) == 0) {
            cache = value_handle;
        }
    }
    return cache;
}

uint16_t framesHandle() { return resolveHandle(kFramesUuidDef, g_frames_handle); }
uint16_t commandAckHandle() { return resolveHandle(kCommandAckUuidDef, g_command_ack_handle); }
uint16_t recordHandle() { return resolveHandle(kRecordUuidDef, g_record_handle); }

void sendFrame()
{
    if (connHandle() == BLE_HS_CONN_HANDLE_NONE || !g_frames_subscribed ||
        g_time == nullptr || g_store == nullptr) {
        return;
    }
    if (g_radio_quiet) {
        // The NimBLE host outranks the WPA2 supplicant; skip one frame rather
        // than break a handshake. The next 5 s tick resumes normally.
        ESP_LOGI(TAG, "frame skipped while Wi-Fi associates");
        return;
    }

    char message[384]{};
    const size_t len = protocolBuildFrame(message, sizeof(message), g_seq,
                                          static_cast<uint32_t>(g_time->monoMs()));
    if (len == 0) {
        return;  // clock not synced yet, or the frame did not fit
    }

    if (!notifyMessage(kFramesUuidDef, g_frames_handle, message, len)) {
        return;
    }

    protocolFrameSent(g_seq);
    ESP_LOGI(TAG, "frame %lu sent (%u bytes)", static_cast<unsigned long>(g_seq),
             static_cast<unsigned>(len));
    ++g_seq;
}

void sendCommandAck(int32_t cmd_id, bool applied)
{
    if (!g_command_ack_subscribed) {
        return;
    }
    char message[96]{};
    const int written = std::snprintf(message, sizeof(message),
                                      "{\"type\":\"command_ack\",\"cmd_id\":%ld,\"status\":\"%s\"}",
                                      static_cast<long>(cmd_id), applied ? "applied" : "ignored");
    if (written <= 0) {
        return;
    }
    const size_t len = static_cast<size_t>(written) < sizeof(message)
                           ? static_cast<size_t>(written)
                           : sizeof(message) - 1;
    (void)notifyMessage(kCommandAckUuidDef, g_command_ack_handle, message, len);
    ESP_LOGI(TAG, "command_ack id=%ld %s", static_cast<long>(cmd_id),
             applied ? "applied" : "ignored");
}

void stopRecording(const char *why)
{
    if (!g_record_subscribed) {
        return;
    }
    g_record_subscribed = false;
    if (g_record_queue != nullptr) {
        xQueueReset(g_record_queue);
    }
    ESP_LOGI(TAG, "recording stopped (%s), dropped=%lu", why,
             static_cast<unsigned long>(g_record_dropped));
}

// Sends everything queued, in batches that fit one notification each.
void flushRecording()
{
    const uint16_t conn = connHandle();
    if (!g_record_subscribed || g_record_queue == nullptr ||
        conn == BLE_HS_CONN_HANDLE_NONE) {
        return;
    }
    const uint16_t mtu = ble_att_mtu(conn);
    const size_t payload = mtu > 3 ? static_cast<size_t>(mtu - 3) : 0;
    size_t per_batch = imuRecordMaxSamples(payload);
    if (per_batch == 0) {
        // MTU 23 cannot carry even one sample; the host must negotiate more.
        static bool warned = false;
        if (!warned) {
            ESP_LOGW(TAG, "recording needs MTU >= 31 (have %u)", static_cast<unsigned>(mtu));
            warned = true;
        }
        xQueueReset(g_record_queue);
        return;
    }
    if (per_batch > kRecordMaxBatch) {
        per_batch = kRecordMaxBatch;
    }

    ImuRecordSample batch[kRecordMaxBatch];
    uint8_t packed[kImuRecordHeaderBytes + kRecordMaxBatch * kImuRecordSampleBytes];
    for (;;) {
        size_t n = 0;
        while (n < per_batch && xQueueReceive(g_record_queue, &batch[n], 0) == pdTRUE) {
            ++n;
        }
        if (n == 0) {
            return;
        }
        if (g_radio_quiet) {
            g_record_dropped = g_record_dropped + n;  // Wi-Fi association owns the radio
            continue;
        }
        const size_t len = imuRecordPack(batch, n, g_record_seq, packed, sizeof(packed));
        const uint16_t handle = recordHandle();
        os_mbuf *om = (len > 0 && handle != 0)
                          ? ble_hs_mbuf_from_flat(packed, static_cast<uint16_t>(len))
                          : nullptr;
        if (om == nullptr || ble_gatts_notify_custom(conn, handle, om) != 0) {
            // A lost batch shows up as a batch_seq gap on the host; keep going.
            g_record_dropped = g_record_dropped + n;
        }
        ++g_record_seq;
    }
}

void recordTask(void *arg)
{
    (void)arg;
    for (;;) {
        vTaskDelay(pdMS_TO_TICKS(kRecordFlushMs));
        flushRecording();
    }
}

void frameTask(void *arg)
{
    (void)arg;
    for (;;) {
        vTaskDelay(pdMS_TO_TICKS(kFramePeriodMs));
        sendFrame();
    }
}

// ---------------------------------------------------------------- GAP

int gapEvent(ble_gap_event *event, void *arg)
{
    (void)arg;

    switch (event->type) {
        case BLE_GAP_EVENT_CONNECT:
            if (event->connect.status == 0) {
                g_frames_subscribed = false;
                g_command_ack_subscribed = false;
                setConnHandle(event->connect.conn_handle);
                resetAssemblers();
                uiStatusSetBt(LinkState::Up);
                ESP_LOGI(TAG, "relay connected; waiting for subscriptions and time");
            } else {
                ESP_LOGW(TAG, "connect failed, status=%d", event->connect.status);
                uiStatusSetBt(LinkState::Standby);
                startAdvertising();
            }
            break;

        case BLE_GAP_EVENT_DISCONNECT:
            ESP_LOGW(TAG, "relay disconnected, reason=%d", event->disconnect.reason);
            setConnHandle(BLE_HS_CONN_HANDLE_NONE);
            g_frames_subscribed = false;
            g_command_ack_subscribed = false;
            stopRecording("disconnected");
            resetAssemblers();
            protocolRequestLinkLost();
            uiStatusSetBt(LinkState::Standby);
            startAdvertising();
            break;

        case BLE_GAP_EVENT_ADV_COMPLETE:
            ESP_LOGW(TAG, "advertising complete (reason=%d), restarting",
                     event->adv_complete.reason);
            startAdvertising();
            break;

        case BLE_GAP_EVENT_MTU:
            ESP_LOGI(TAG, "mtu=%d", event->mtu.value);
            break;

        case BLE_GAP_EVENT_SUBSCRIBE:
            if (event->subscribe.attr_handle == framesHandle()) {
                g_frames_subscribed = event->subscribe.cur_notify != 0;
                ESP_LOGI(TAG, "frames %s", g_frames_subscribed ? "subscribed" : "unsubscribed");
            } else if (event->subscribe.attr_handle == commandAckHandle()) {
                g_command_ack_subscribed = event->subscribe.cur_notify != 0;
            } else if (event->subscribe.attr_handle == recordHandle()) {
                if (event->subscribe.cur_notify != 0) {
                    if (g_record_queue != nullptr) {
                        xQueueReset(g_record_queue);
                    }
                    g_record_dropped = 0;
                    g_record_seq = 0;
                    g_record_subscribed = g_record_queue != nullptr;
                    ESP_LOGI(TAG, "recording %s",
                             g_record_subscribed ? "started" : "unavailable");
                } else {
                    stopRecording("unsubscribed");
                }
            }
            break;

        default:
            break;
    }
    return 0;
}

void startAdvertising()
{
    if (g_radio_quiet) {
        return;
    }

    ble_svc_gap_device_name_set(net_cfg::kBleDeviceName);

    ble_hs_adv_fields fields{};
    fields.flags = BLE_HS_ADV_F_DISC_GEN | BLE_HS_ADV_F_BREDR_UNSUP;
    fields.name = reinterpret_cast<uint8_t *>(const_cast<char *>(net_cfg::kBleDeviceName));
    fields.name_len = static_cast<uint8_t>(strlen(net_cfg::kBleDeviceName));
    fields.name_is_complete = 1;
    ble_gap_adv_set_fields(&fields);

    ble_gap_adv_params params{};
    params.conn_mode = BLE_GAP_CONN_MODE_UND;
    params.disc_mode = BLE_GAP_DISC_MODE_GEN;

    const int rc =
        ble_gap_adv_start(g_own_addr_type, nullptr, BLE_HS_FOREVER, &params, gapEvent, nullptr);
    if (rc != 0) {
        ESP_LOGE(TAG, "adv_start failed rc=%d", rc);
        return;
    }
    // Initialised and waiting for a peer: solid underline until GAP connects.
    uiStatusSetBt(LinkState::Standby);
    ESP_LOGI(TAG, "advertising as \"%s\"", net_cfg::kBleDeviceName);
}

// ---------------------------------------------------------------- host

void onSync()
{
    int rc = ble_hs_util_ensure_addr(0);
    if (rc != 0) {
        ESP_LOGE(TAG, "ensure_addr rc=%d", rc);
        return;
    }
    rc = ble_hs_id_infer_auto(0, &g_own_addr_type);
    if (rc != 0) {
        ESP_LOGE(TAG, "infer_auto rc=%d", rc);
        return;
    }

    ble_att_set_preferred_mtu(kPreferredMtu);
    startAdvertising();
}

void onReset(int reason)
{
    ESP_LOGW(TAG, "host reset, reason=%d", reason);
}

void hostTask(void *param)
{
    (void)param;
    nimble_port_run();
    nimble_port_freertos_deinit();
}

}  // namespace

esp_err_t bleStart(TimeBase &time, SensorStore &store)
{
    g_time = &time;
    g_store = &store;
    uiStatusSetBt(LinkState::Loading);

    esp_err_t err = nimble_port_init();
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "nimble_port_init: %s", esp_err_to_name(err));
        return err;
    }

    ble_hs_cfg.sync_cb = onSync;
    ble_hs_cfg.reset_cb = onReset;
    // Bring-up transport: no pairing yet. The GATT relay will need bonding and
    // an encrypted `info` characteristic before it leaves the bench (§5.3).
    ble_hs_cfg.sm_io_cap = BLE_SM_IO_CAP_NO_IO;
    ble_hs_cfg.sm_bonding = 0;
    ble_hs_cfg.sm_mitm = 0;

    // Services must be registered before the host starts: ble_gatts_start()
    // runs before sync_cb, and any later add is ignored.
    ble_svc_gap_init();
    ble_svc_gatt_init();
    esp_err_t svc_err = ESP_OK;
    if (ble_gatts_count_cfg(kServices) != 0) {
        svc_err = ESP_FAIL;
    } else if (ble_gatts_add_svcs(kServices) != 0) {
        svc_err = ESP_FAIL;
    }
    if (svc_err != ESP_OK) {
        ESP_LOGE(TAG, "GATT service registration failed");
        return svc_err;
    }
    ble_svc_gap_device_name_set(net_cfg::kBleDeviceName);

    nimble_port_freertos_init(hostTask);

    if (xTaskCreate(frameTask, "ble_frames", 4096, nullptr, 3, nullptr) != pdPASS) {
        ESP_LOGE(TAG, "frame task: no memory");
        return ESP_ERR_NO_MEM;
    }

    // Recording is optional: without its queue or task the relay still works.
    g_record_queue = xQueueCreate(kRecordQueueDepth, sizeof(ImuRecordSample));
    if (g_record_queue == nullptr ||
        xTaskCreate(recordTask, "ble_record", 4096, nullptr, 3, nullptr) != pdPASS) {
        ESP_LOGW(TAG, "recording unavailable: no memory");
        if (g_record_queue != nullptr) {
            vQueueDelete(g_record_queue);
            g_record_queue = nullptr;
        }
    }

    ESP_LOGI(TAG, "BLE relay starting (name \"%s\")", net_cfg::kBleDeviceName);
    g_started = true;
    return ESP_OK;
}

void bleRecordImu(const ImuSample &sample)
{
    if (!g_record_subscribed || g_record_queue == nullptr || !sample.valid) {
        return;
    }
    ImuRecordSample s;
    s.accel_m_s2[0] = sample.accel_x;
    s.accel_m_s2[1] = sample.accel_y;
    s.accel_m_s2[2] = sample.accel_z;
    s.gyro_dps[0] = sample.gyro_x;
    s.gyro_dps[1] = sample.gyro_y;
    s.gyro_dps[2] = sample.gyro_z;
    s.euler_deg[0] = sample.yaw;
    s.euler_deg[1] = sample.roll;
    s.euler_deg[2] = sample.pitch;
    s.t_ms = sample.timestamp_ms;
    // Never block the sensor task: a full queue drops this sample.
    if (xQueueSend(g_record_queue, &s, 0) != pdTRUE) {
        g_record_dropped = g_record_dropped + 1;
    }
}

bool bleRelayConnected()
{
    return connHandle() != BLE_HS_CONN_HANDLE_NONE;
}

void blePauseAdvertising()
{
    if (!g_started || g_radio_quiet) {
        return;
    }
    g_radio_quiet = true;
    if (connHandle() != BLE_HS_CONN_HANDLE_NONE) {
        // A connected relay does not advertise anyway; the flag keeps the next
        // disconnect from restarting it mid-association and gates notifications.
        ESP_LOGI(TAG, "notifications paused for a Wi-Fi attempt");
        return;
    }
    const int rc = ble_gap_adv_stop();
    if (rc == 0) {
        ESP_LOGI(TAG, "advertising paused for a Wi-Fi attempt");
    } else if (rc != BLE_HS_EALREADY) {
        ESP_LOGW(TAG, "adv_stop rc=%d", rc);
    }
}

void bleResumeAdvertising()
{
    if (!g_started || !g_radio_quiet) {
        return;
    }
    g_radio_quiet = false;
    if (connHandle() != BLE_HS_CONN_HANDLE_NONE) {
        ESP_LOGI(TAG, "notifications resumed");
        return;
    }
    ESP_LOGI(TAG, "advertising resumed");
    startAdvertising();
}

}  // namespace band
