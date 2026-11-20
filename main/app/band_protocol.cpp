#include "app/band_protocol.hpp"

#include <cstdarg>
#include <cstdio>
#include <cstring>

#include "app/activity_service.hpp"
#include "app/fitness_zone.hpp"
#include "app/sensor_state.hpp"
#include "app/time_base.hpp"
#include "app/ui_status.hpp"
#include "cJSON.h"
#include "config/band_config.hpp"
#include "config/ui_config.hpp"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "irq/app_event.hpp"

namespace band {
namespace {

constexpr const char *TAG = "PROTO";
constexpr uint32_t kNoSeq = 0xFFFFFFFFu;
// Tag for intensity/quality (ACTIVITY_SCORING §1): bump when a definition
// changes, never reuse a value for different math.
// q3: 6-axis complementary gravity + dual-channel rotational (deg) / vertical
// displacement (cm) rep & quality tracking + posture-locked Hold quality.
constexpr const char *kActivityAlg = "q3";

AppEventBus *g_events = nullptr;
TimeBase *g_time = nullptr;
SensorStore *g_sensors = nullptr;

// Written by the app task, read by the frame task and the NimBLE host task.
struct UploadState {
    bool resting = false;
    uint8_t rpe_pending = 0;       // 0 = nothing to attach
    bool request_pending = false;
    bool request_urgent = false;
    uint32_t request_ready_ms = 0;  // held for kUndoWindowMs so `<` can undo
    uint32_t request_seq = kNoSeq;  // set once the carrying frame was notified
    // Bumped whenever a request is queued or cancelled. The frame task captures
    // it so a late notify cannot attribute an older frame to a newer request.
    uint32_t request_generation = 0;
};

portMUX_TYPE g_lock = portMUX_INITIALIZER_UNLOCKED;
UploadState g_session{};

// Ring of recently applied command IDs (only accessed from NimBLE host task).
// Prevents duplicate delivery (e.g. relay poller racing /api/ingest commands)
// from resetting mid-set reps or re-alerting the participant.
constexpr size_t kRecentCmdCapacity = 16;
int32_t g_recent_cmds[kRecentCmdCapacity]{};
size_t g_recent_cmd_head = 0;
size_t g_recent_cmd_count = 0;

bool wasCommandApplied(int32_t cmd_id)
{
    if (cmd_id <= 0) {
        return false;
    }
    for (size_t i = 0; i < g_recent_cmd_count; ++i) {
        if (g_recent_cmds[i] == cmd_id) {
            return true;
        }
    }
    return false;
}

void recordCommandApplied(int32_t cmd_id)
{
    if (cmd_id <= 0) {
        return;
    }
    g_recent_cmds[g_recent_cmd_head] = cmd_id;
    g_recent_cmd_head = (g_recent_cmd_head + 1) % kRecentCmdCapacity;
    if (g_recent_cmd_count < kRecentCmdCapacity) {
        ++g_recent_cmd_count;
    }
}

// Only the single frame task touches these between build and notify.
bool g_frame_has_rpe = false;
uint8_t g_frame_rpe_value = 0;
bool g_frame_has_request = false;
uint32_t g_frame_request_generation = 0;

uint32_t nowMs()
{
    return static_cast<uint32_t>(esp_timer_get_time() / 1000);
}

size_t appendf(char *out, size_t capacity, size_t pos, const char *format, ...)
{
    if (pos >= capacity) {
        return capacity == 0 ? 0 : capacity - 1;
    }
    va_list args;
    va_start(args, format);
    const int written = std::vsnprintf(out + pos, capacity - pos, format, args);
    va_end(args);
    if (written <= 0) {
        return pos;
    }
    const size_t added = static_cast<size_t>(written);
    if (added >= capacity - pos) {
        return capacity - 1;
    }
    return pos + added;
}

void postNotice(ProtocolNotice notice)
{
    if (g_events == nullptr) {
        return;
    }
    AppEvent ev{AppEventType::Protocol, static_cast<uint8_t>(notice), nowMs()};
    g_events->post(ev);
}

UploadState sessionSnapshot()
{
    portENTER_CRITICAL(&g_lock);
    const UploadState copy = g_session;
    portEXIT_CRITICAL(&g_lock);
    return copy;
}

int32_t jsonInt(const cJSON *item, int32_t fallback = 0)
{
    return cJSON_IsNumber(item) ? static_cast<int32_t>(item->valuedouble) : fallback;
}

}  // namespace

void protocolInit(AppEventBus &events, TimeBase &time, SensorStore &sensors)
{
    g_events = &events;
    g_time = &time;
    g_sensors = &sensors;
    // Before sensor_task exists: the aggregator's lock must be in place by the
    // first IMU sample (ACTIVITY_SCORING §9).
    activityServiceInit();
}

ProtocolCommandResult protocolHandleCommand(const char *json, size_t len)
{
    ProtocolCommandResult result{};
    if (json == nullptr || len == 0) {
        return result;
    }

    cJSON *root = cJSON_ParseWithLength(json, len);
    if (root == nullptr) {
        ESP_LOGW(TAG, "command: invalid JSON");
        return result;
    }

    const cJSON *cmd_id = cJSON_GetObjectItemCaseSensitive(root, "cmd_id");
    const cJSON *cmd = cJSON_GetObjectItemCaseSensitive(root, "cmd");
    result.cmd_id = jsonInt(cmd_id);
    if (!cJSON_IsString(cmd) || cmd->valuestring == nullptr) {
        ESP_LOGW(TAG, "command: missing cmd");
        cJSON_Delete(root);
        return result;
    }
    if (wasCommandApplied(result.cmd_id)) {
        ESP_LOGI(TAG, "command id=%ld duplicate; re-acking without re-applying",
                 static_cast<long>(result.cmd_id));
        result.known = true;
        cJSON_Delete(root);
        return result;
    }

    if (std::strcmp(cmd->valuestring, "set_zone") == 0) {
        const int32_t low = jsonInt(cJSON_GetObjectItemCaseSensitive(root, "low_bpm"));
        const int32_t high = jsonInt(cJSON_GetObjectItemCaseSensitive(root, "high_bpm"));
        if (low > 0 && high > low && high <= 250) {
            uiStatusSetZone(static_cast<uint16_t>(low), static_cast<uint16_t>(high));
            ESP_LOGI(TAG, "zone %ld-%ld bpm", static_cast<long>(low), static_cast<long>(high));
            postNotice(ProtocolNotice::Zone);
            result.known = true;
        } else {
            ESP_LOGW(TAG, "set_zone rejected (%ld-%ld)", static_cast<long>(low),
                     static_cast<long>(high));
        }
    } else if (std::strcmp(cmd->valuestring, "set_exercise") == 0) {
        const cJSON *exercise = cJSON_GetObjectItemCaseSensitive(root, "exercise");
        const cJSON *category = cJSON_GetObjectItemCaseSensitive(root, "category");
        const cJSON *tracking = cJSON_GetObjectItemCaseSensitive(root, "tracking");
        const cJSON *reps = cJSON_GetObjectItemCaseSensitive(root, "target_reps");
        if (cJSON_IsString(exercise) && exercise->valuestring != nullptr &&
            exercise->valuestring[0] != '\0') {
            const int32_t target = cJSON_IsNumber(reps) ? jsonInt(reps) : 0;
            const uint16_t target_reps =
                (target > 0 && target <= 999) ? static_cast<uint16_t>(target) : 0;
            uiStatusSetAssignment(exercise->valuestring, target_reps);
            // The category picks the measuring method and the optional
            // `tracking` overrides it (ACTIVITY_SCORING §5.3). Both are
            // optional so older servers still work.
            const char *category_str =
                (cJSON_IsString(category) && category->valuestring != nullptr)
                    ? category->valuestring
                    : nullptr;
            const char *tracking_str =
                (cJSON_IsString(tracking) && tracking->valuestring != nullptr)
                    ? tracking->valuestring
                    : nullptr;
            activityServiceSetAssignment(exercise->valuestring, category_str, tracking_str);
            ESP_LOGI(TAG, "assignment \"%s\" category=%s tracking=%s target=%u",
                     exercise->valuestring, category_str != nullptr ? category_str : "-",
                     tracking_str != nullptr ? tracking_str : "-",
                     static_cast<unsigned>(target_reps));
            postNotice(ProtocolNotice::Assignment);
            result.known = true;
        } else {
            ESP_LOGW(TAG, "set_exercise rejected (missing exercise)");
        }
    } else if (std::strcmp(cmd->valuestring, "set_block") == 0) {
        const cJSON *block = cJSON_GetObjectItemCaseSensitive(root, "block");
        if (cJSON_IsString(block) && block->valuestring != nullptr &&
            (std::strcmp(block->valuestring, "warmup") == 0 ||
             std::strcmp(block->valuestring, "cardio") == 0 ||
             std::strcmp(block->valuestring, "strength") == 0 ||
             std::strcmp(block->valuestring, "cooldown") == 0)) {
            uiStatusSetBlock(block->valuestring);
            ESP_LOGI(TAG, "block \"%s\"", block->valuestring);
            result.known = true;
        } else {
            ESP_LOGW(TAG, "set_block rejected (unknown block)");
        }
    } else if (std::strcmp(cmd->valuestring, "cue") == 0) {
        const cJSON *kind = cJSON_GetObjectItemCaseSensitive(root, "kind");
        if (cJSON_IsString(kind) && kind->valuestring != nullptr) {
            if (std::strcmp(kind->valuestring, "over_zone") == 0) {
                postNotice(ProtocolNotice::CueOverZone);
                result.known = true;
            } else if (std::strcmp(kind->valuestring, "assignment") == 0) {
                postNotice(ProtocolNotice::CueAssignment);
                result.known = true;
            } else if (std::strcmp(kind->valuestring, "ease_off") == 0) {
                postNotice(ProtocolNotice::CueEaseOff);
                result.known = true;
            } else if (std::strcmp(kind->valuestring, "help_ack") == 0) {
                postNotice(ProtocolNotice::CueHelpAck);
                result.known = true;
            }
        }
        if (!result.known) {
            ESP_LOGW(TAG, "cue kind ignored");
        }
    } else {
        ESP_LOGW(TAG, "unknown command \"%s\"", cmd->valuestring);
    }

    if (result.known) {
        recordCommandApplied(result.cmd_id);
    }
    cJSON_Delete(root);
    return result;
}

void protocolHandleAck(const char *json, size_t len)
{
    if (json == nullptr || len == 0) {
        return;
    }

    cJSON *root = cJSON_ParseWithLength(json, len);
    if (root == nullptr) {
        ESP_LOGW(TAG, "ack: invalid JSON");
        return;
    }

    const cJSON *acked = cJSON_GetObjectItemCaseSensitive(root, "acked_seq");
    const cJSON *server_time = cJSON_GetObjectItemCaseSensitive(root, "server_time");
    const int64_t acked_seq = cJSON_IsNumber(acked) ? static_cast<int64_t>(acked->valuedouble) : -1;

    if (acked_seq >= 0) {
        uiStatusSetAckSeq(static_cast<int32_t>(acked_seq));
        ESP_LOGI(TAG, "ack seq=%ld", static_cast<long>(acked_seq));
    }

    // §6.4: an ack also carries the authoritative clock. The first accepted
    // source still owns the boot; a sample from another transport is rejected.
    if (g_time != nullptr && cJSON_IsNumber(server_time) && server_time->valuedouble > 0) {
        g_time->syncToServer(static_cast<uint64_t>(server_time->valuedouble), 0, TimeSource::Ble);
    }

    bool request_acked = false;
    portENTER_CRITICAL(&g_lock);
    if (g_session.request_pending && g_session.request_seq != kNoSeq &&
        acked_seq == static_cast<int64_t>(g_session.request_seq)) {
        // A later ack does not prove this frame arrived: the server allows seq
        // gaps. Only the ack for the exact carrying frame counts as delivered.
        g_session.request_pending = false;
        request_acked = true;
    }
    portEXIT_CRITICAL(&g_lock);

    cJSON_Delete(root);

    if (request_acked) {
        postNotice(ProtocolNotice::RequestAcked);
    }
}

void protocolSetResting(bool resting)
{
    portENTER_CRITICAL(&g_lock);
    g_session.resting = resting;
    portEXIT_CRITICAL(&g_lock);
    ESP_LOGI(TAG, "resting %s", resting ? "on" : "off");
}

void protocolSetRpe(uint8_t value)
{
    if (value < 1 || value > 10) {
        return;
    }
    portENTER_CRITICAL(&g_lock);
    g_session.rpe_pending = value;
    portEXIT_CRITICAL(&g_lock);
    ESP_LOGI(TAG, "rpe %u queued", static_cast<unsigned>(value));
}

void protocolQueueRequest(bool urgent)
{
    const uint32_t ready_ms = nowMs() + ui_cfg::kUndoWindowMs;
    portENTER_CRITICAL(&g_lock);
    g_session.request_pending = true;
    g_session.request_urgent = urgent;
    g_session.request_ready_ms = ready_ms;
    g_session.request_seq = kNoSeq;
    ++g_session.request_generation;
    portEXIT_CRITICAL(&g_lock);
    ESP_LOGI(TAG, "%s request queued (undo window %lu ms)", urgent ? "urgent" : "call",
             static_cast<unsigned long>(ui_cfg::kUndoWindowMs));
}

void protocolCancelRequest()
{
    portENTER_CRITICAL(&g_lock);
    g_session.request_pending = false;
    g_session.request_seq = kNoSeq;
    ++g_session.request_generation;
    portEXIT_CRITICAL(&g_lock);
    ESP_LOGI(TAG, "request cancelled");
}

void protocolRequestLinkLost()
{
    bool retried = false;
    portENTER_CRITICAL(&g_lock);
    if (g_session.request_pending && g_session.request_seq != kNoSeq) {
        g_session.request_seq = kNoSeq;
        ++g_session.request_generation;
        retried = true;
    }
    portEXIT_CRITICAL(&g_lock);
    if (retried) {
        ESP_LOGW(TAG, "request frame lost with the link; will retry on reconnect");
    }
}

size_t protocolBuildFrame(char *out, size_t capacity, uint32_t seq, uint32_t now_ms)
{
    if (out == nullptr || capacity < 64 || g_time == nullptr || g_sensors == nullptr) {
        return 0;
    }
    if (!g_time->synced()) {
        return 0;  // §6.4: no frames before the first clock sync
    }

    const uint64_t epoch_ms = g_time->epochMs();
    if (epoch_ms == 0) {
        return 0;
    }

    const SensorData data = g_sensors->snapshot();
    // Sample current monotonic time after the snapshot so sensor_task preemption
    // cannot make updated_ms appear newer than `now_ms`.
    const uint32_t sample_now_ms = nowMs();
    if (static_cast<int32_t>(sample_now_ms - now_ms) > 0) {
        now_ms = sample_now_ms;
    }
    const UiStatus status = uiStatusSnapshot();
    const UploadState session = sessionSnapshot();

    char activity[256]{};
    size_t apos = 0;

    const bool hr_ok = SensorStore::hrFresh(data.hr, now_ms, kHrMaxAgeMs) &&
                       data.hr.reading.contact == ContactState::Good;
    if (hr_ok) {
        apos = appendf(activity, sizeof(activity), apos, "\"hr\":%u",
                       static_cast<unsigned>(data.hr.reading.bpm));
    }

    const ZoneState zone = hr_ok ? zoneState(status, data.hr, now_ms) : ZoneState::Unknown;
    const char *zone_name = zoneProtocolName(zone);
    if (zone_name != nullptr) {
        apos = appendf(activity, sizeof(activity), apos, "%s\"zone\":\"%s\"",
                       apos > 0 ? "," : "", zone_name);
    }

    // RPE is an event, not a state: attach it to one window only.
    if (session.rpe_pending != 0) {
        apos = appendf(activity, sizeof(activity), apos, "%s\"rpe\":%u", apos > 0 ? "," : "",
                       static_cast<unsigned>(session.rpe_pending));
    }

    // Resting and request are additive optional fields (protocol §1: receivers
    // ignore unknown fields). They ride the same frame path as `rpe`.
    apos = appendf(activity, sizeof(activity), apos, "%s\"resting\":%s", apos > 0 ? "," : "",
                   session.resting ? "true" : "false");

    // Hold a queued request until the 5 s undo window closes so `<` genuinely
    // retracts it before it reaches the server.
    const bool include_request =
        session.request_pending && session.request_seq == kNoSeq &&
        static_cast<int32_t>(now_ms - session.request_ready_ms) >= 0;
    if (include_request) {
        apos = appendf(activity, sizeof(activity), apos, "%s\"request\":\"%s\"",
                       apos > 0 ? "," : "", session.request_urgent ? "urgent" : "call");
    }

    // Scored activity fields (ACTIVITY_SCORING §1). Everything is omitted when
    // the band is not worn: a band on a table must not look like an idle
    // participant. `alg` tags the definitions so stored history stays readable
    // when they change.
    ActivitySnapshot act;
    if (activityServiceSnapshot(act, now_ms) && act.window.worn) {
        if (act.gate != RepGate::Off) {
            apos = appendf(activity, sizeof(activity), apos, "%s\"reps\":%u",
                           apos > 0 ? "," : "",
                           static_cast<unsigned>(act.window.reps));
        }
        apos = appendf(activity, sizeof(activity), apos, "%s\"intensity\":%.2f",
                       apos > 0 ? "," : "", static_cast<double>(act.window.intensity));
        // Hold/timed seconds for planks, wall sits, stretches and carries
        // (ACTIVITY_SCORING §5.5). Additive: older servers ignore the field.
        if (act.window.has_timed) {
            apos = appendf(activity, sizeof(activity), apos, "%s\"timed_s\":%.1f",
                           apos > 0 ? "," : "", static_cast<double>(act.window.timed_s));
        }
        if (act.window.has_quality) {
            apos = appendf(
                activity, sizeof(activity), apos,
                "%s\"quality\":{\"consistency\":%.2f,\"rom\":%.2f,\"smoothness\":%.2f}",
                apos > 0 ? "," : "",
                static_cast<double>(act.window.quality.consistency),
                static_cast<double>(act.window.quality.rom),
                static_cast<double>(act.window.quality.smoothness));
        }
        apos = appendf(activity, sizeof(activity), apos, "%s\"alg\":\"%s\"",
                       apos > 0 ? "," : "", kActivityAlg);
    }

    size_t pos = appendf(out, capacity, 0,
                         "{\"type\":\"frames\",\"boot_id\":%llu,\"frames\":[{"
                         "\"seq\":%lu,\"ts\":%llu,\"dur\":%u,\"v\":2",
                         static_cast<unsigned long long>(g_time->bootId()),
                         static_cast<unsigned long>(seq),
                         static_cast<unsigned long long>(epoch_ms),
                         static_cast<unsigned>(kFrameWindowMs));
    if (data.battery.percent >= 0) {
        pos = appendf(out, capacity, pos, ",\"battery\":%d",
                      static_cast<int>(data.battery.percent));
    }
    pos = appendf(out, capacity, pos, ",\"activity\":{%s}}]}", activity);
    if (pos == 0 || pos >= capacity - 1) {
        return 0;
    }

    g_frame_has_rpe = session.rpe_pending != 0;
    g_frame_rpe_value = session.rpe_pending;
    g_frame_has_request = include_request;
    g_frame_request_generation = session.request_generation;
    return pos;
}

void protocolFrameSent(uint32_t seq)
{
    portENTER_CRITICAL(&g_lock);
    if (g_frame_has_rpe && g_session.rpe_pending == g_frame_rpe_value) {
        g_session.rpe_pending = 0;
    }
    if (g_frame_has_request && g_session.request_pending &&
        g_session.request_seq == kNoSeq &&
        g_session.request_generation == g_frame_request_generation) {
        g_session.request_seq = seq;
    }
    portEXIT_CRITICAL(&g_lock);

    g_frame_has_rpe = false;
    g_frame_rpe_value = 0;
    g_frame_has_request = false;
    g_frame_request_generation = 0;
}

}  // namespace band
