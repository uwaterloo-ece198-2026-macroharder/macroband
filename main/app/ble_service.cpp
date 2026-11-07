#include "app/ble_service.hpp"

#include <cstdarg>
#include <cstdio>
#include <cstring>

#include "app/time_zone.hpp"
#include "app/ui_status.hpp"
#include "config/band_config.hpp"
#include "config/net_config.hpp"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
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
constexpr uint16_t kFramesUuid = 0xFFF1;   // notify: `frames` message
constexpr uint16_t kAckUuid = 0xFFF2;      // write: `ack` message
constexpr uint16_t kTimeUuid = 0xFFF3;     // write: 8-byte big-endian epoch ms
constexpr uint16_t kCommandUuid = 0xFFF4;  // write: `command` message

constexpr uint16_t kPreferredMtu = 247;
constexpr uint32_t kFramePeriodMs = 5000;

uint8_t g_own_addr_type = 0;
uint16_t g_conn_handle = BLE_HS_CONN_HANDLE_NONE;
uint16_t g_frames_handle = 0;
uint32_t g_seq = 0;
bool g_started = false;
// Set while a Wi-Fi attempt is in flight. Every restart path goes through
// startAdvertising(), so one flag covers adv_complete, disconnect, and a failed
// connect; sendFrame() also skips notifications while it is set.
volatile bool g_radio_quiet = false;

TimeBase *g_time = nullptr;
SensorStore *g_store = nullptr;

// Small append-only text buffer: fixed capacity, no heap, truncates instead of
// overrunning.
class Text {
public:
    explicit Text(size_t capacity) : capacity_(capacity) {}

    void add(const char *format, ...)
    {
        if (len_ >= capacity_ - 1) {
            return;
        }
        va_list args;
        va_start(args, format);
        const int written = std::vsnprintf(buffer_ + len_, capacity_ - len_, format, args);
        va_end(args);
        if (written > 0) {
            const size_t added = static_cast<size_t>(written);
            len_ = (added < capacity_ - len_) ? len_ + added : capacity_ - 1;
        }
    }

    const char *c_str() const { return buffer_; }
    size_t size() const { return len_; }

private:
    char buffer_[256]{};
    size_t capacity_ = 0;
    size_t len_ = 0;
};

void startAdvertising();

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

int ackAccess(uint16_t conn_handle, uint16_t attr_handle,
              ble_gatt_access_ctxt *ctxt, void *arg)
{
    (void)attr_handle;
    (void)arg;
    if (ctxt->op != BLE_GATT_ACCESS_OP_WRITE_CHR) {
        return BLE_ATT_ERR_UNLIKELY;
    }
    // The relay owns the ring buffer; the band only needs to free acked frames.
    // Wire this to the frame ring once it exists.
    ESP_LOGI(TAG, "ack received (%u bytes)", static_cast<unsigned>(OS_MBUF_PKTLEN(ctxt->om)));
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

    // Runs in the NimBLE host task. syncToServer rejects this sample when Wi-Fi
    // or SNTP already owns the clock for this boot.
    const Clock::Sync result = g_time->syncToServer(epoch_ms, 0, TimeSource::Ble);
    if (!result.accepted) {
        ESP_LOGW(TAG, "time write ignored (epoch=%llu)",
                 static_cast<unsigned long long>(epoch_ms));
        return 0;
    }

    timeZoneSetOffsetSeconds(offset_seconds);
    char label[16]{};
    timeZoneFormatOffset(label, sizeof(label));
    ESP_LOGI(TAG, "time write accepted (epoch=%llu, offset %ld s %s, delta %ld ms%s)",
             static_cast<unsigned long long>(epoch_ms), static_cast<long>(offset_seconds), label,
             static_cast<long>(result.delta_ms), result.stepped ? ", stepped" : "");
    return 0;
}

int commandAccess(uint16_t conn_handle, uint16_t attr_handle,
                  ble_gatt_access_ctxt *ctxt, void *arg)
{
    (void)conn_handle;
    (void)attr_handle;
    (void)arg;
    if (ctxt->op != BLE_GATT_ACCESS_OP_WRITE_CHR) {
        return BLE_ATT_ERR_UNLIKELY;
    }
    uint8_t buffer[192] = {};
    uint16_t len = sizeof(buffer) - 1;
    if (ble_hs_mbuf_to_flat(ctxt->om, buffer, sizeof(buffer) - 1, &len) != 0) {
        return BLE_ATT_ERR_UNLIKELY;
    }
    buffer[len] = '\0';
    ESP_LOGI(TAG, "command: %s", reinterpret_cast<const char *>(buffer));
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

void sendFrame()
{
    if (g_conn_handle == BLE_HS_CONN_HANDLE_NONE || g_time == nullptr || g_store == nullptr) {
        return;
    }
    if (g_radio_quiet) {
        // The NimBLE host outranks the WPA2 supplicant; skip one frame rather
        // than break a handshake. The next 5 s tick resumes normally.
        ESP_LOGI(TAG, "frame skipped while Wi-Fi associates");
        return;
    }
    if (!g_time->synced()) {
        return;  // protocol §6.4: no frames before the clock is synced
    }

    // The attribute table only exists after ble_gatts_start(), which runs after
    // the sync callback, so resolve the value handle on first use.
    if (g_frames_handle == 0) {
        uint16_t def_handle = 0;
        if (ble_gatts_find_chr(&kServiceUuidDef.u, &kFramesUuidDef.u, &def_handle,
                               &g_frames_handle) != 0) {
            ESP_LOGW(TAG, "frames characteristic not found");
            return;
        }
    }

    const uint32_t now_ms = static_cast<uint32_t>(g_time->monoMs());
    const SensorData snap = g_store->snapshot();
    const bool hr_ok = SensorStore::hrFresh(snap.hr, now_ms, kHrMaxAgeMs);

    Text activity(96);
    if (hr_ok) {
        activity.add("\"hr\":%u", static_cast<unsigned>(snap.hr.reading.bpm));
    }
    if (snap.battery.percent >= 0) {
        activity.add("%s\"battery\":%d", activity.size() > 0 ? "," : "",
                     static_cast<int>(snap.battery.percent));
    }

    Text message(256);
    message.add("{\"type\":\"frames\",\"boot_id\":%llu,\"frames\":[",
                static_cast<unsigned long long>(g_time->bootId()));
    message.add("{\"seq\":%lu,\"ts\":%llu,\"dur\":%u,\"v\":2",
                static_cast<unsigned long>(g_seq),
                static_cast<unsigned long long>(g_time->epochMs()), kFrameWindowMs);
    if (activity.size() > 0) {
        message.add(",\"activity\":{%s}", activity.c_str());
    }
    message.add("}]}");

    os_mbuf *om = ble_hs_mbuf_from_flat(message.c_str(), static_cast<uint16_t>(message.size()));
    if (om == nullptr) {
        ESP_LOGW(TAG, "notify: no mbuf");
        return;
    }
    const int rc = ble_gatts_notify_custom(g_conn_handle, g_frames_handle, om);
    if (rc != 0) {
        ESP_LOGW(TAG, "notify failed rc=%d", rc);
        return;
    }

    ESP_LOGI(TAG, "frame %lu sent (%u bytes)", static_cast<unsigned long>(g_seq),
             static_cast<unsigned>(message.size()));
    ++g_seq;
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
                g_conn_handle = event->connect.conn_handle;
                uiStatusSetBt(LinkState::Up);
                ESP_LOGI(TAG, "relay connected; waiting for the time characteristic");
            } else {
                ESP_LOGW(TAG, "connect failed, status=%d", event->connect.status);
                uiStatusSetBt(LinkState::Standby);
                startAdvertising();
            }
            break;

        case BLE_GAP_EVENT_DISCONNECT:
            ESP_LOGW(TAG, "relay disconnected, reason=%d", event->disconnect.reason);
            g_conn_handle = BLE_HS_CONN_HANDLE_NONE;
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

    ESP_LOGI(TAG, "BLE relay starting (name \"%s\")", net_cfg::kBleDeviceName);
    g_started = true;
    return ESP_OK;
}

void blePauseAdvertising()
{
    if (!g_started || g_radio_quiet) {
        return;
    }
    g_radio_quiet = true;
    if (g_conn_handle != BLE_HS_CONN_HANDLE_NONE) {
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
    if (g_conn_handle != BLE_HS_CONN_HANDLE_NONE) {
        ESP_LOGI(TAG, "notifications resumed");
        return;
    }
    ESP_LOGI(TAG, "advertising resumed");
    startAdvertising();
}

}  // namespace band
