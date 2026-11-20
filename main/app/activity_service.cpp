// RTOS glue for the activity aggregator (docs/ACTIVITY_SCORING.md §9).

#include "app/activity_service.hpp"

#include <cmath>
#include <cstdio>
#include <cstring>

#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "nvs.h"
#include "nvs_flash.h"

namespace band {
namespace {

constexpr const char *TAG = "ACTIVITY";

// NVS layout: one blob per exercise, keyed by a hash of the name (NVS keys are
// limited to 15 characters, exercise names are not).
constexpr const char *kNamespace = "activity";
constexpr uint32_t kBaselineMagic = 0x514C3300u;  // "QL3\0": q3 schema tag (deg or cm + channel)
constexpr uint32_t kSaveIntervalMs = 60000;

struct StoredBaseline {
    uint32_t magic = kBaselineMagic;
    float amp = 0.0f;
    float curvature = 0.0f;
    uint8_t channel = static_cast<uint8_t>(MotionChannel::Auto);
};

ActivityAggregator g_agg;
SemaphoreHandle_t g_lock = nullptr;

ActivitySnapshot g_latest;
RepGate g_gate = RepGate::Off;

char g_key[16] = {};  // hex hash of the current exercise, "" = none
StoredBaseline g_saved;
bool g_dirty = false;
uint32_t g_last_save_ms = 0;
uint32_t g_samples_since_check = 0;

void lock()
{
    if (g_lock != nullptr) {
        xSemaphoreTake(g_lock, portMAX_DELAY);
    }
}

void unlock()
{
    if (g_lock != nullptr) {
        xSemaphoreGive(g_lock);
    }
}

uint32_t exerciseHash(const char *exercise)
{
    uint32_t h = 2166136261u;
    for (const char *p = exercise; p != nullptr && *p != '\0'; ++p) {
        h ^= static_cast<uint8_t>(*p);
        h *= 16777619u;
    }
    return h;
}

// NVS may not be up yet during very early bring-up; every failure here is a
// missing nicety, never a reason to stop measuring.
void loadBaseline(const char *key)
{
    if (key == nullptr || key[0] == '\0') {
        return;
    }
    nvs_handle_t handle = 0;
    if (nvs_open(kNamespace, NVS_READONLY, &handle) != ESP_OK) {
        return;
    }
    StoredBaseline stored;
    size_t size = sizeof(stored);
    const esp_err_t err = nvs_get_blob(handle, key, &stored, &size);
    nvs_close(handle);

    if (err != ESP_OK || size != sizeof(stored) || stored.magic != kBaselineMagic) {
        return;
    }
    QualityBaseline baseline;
    baseline.amp = stored.amp;
    baseline.curvature = stored.curvature;
    baseline.channel = static_cast<MotionChannel>(stored.channel);
    baseline.valid = stored.amp > 0.0f;

    lock();
    g_agg.setBaseline(baseline);
    g_saved = stored;
    unlock();
    ESP_LOGI(TAG, "baseline restored: A0=%.2f ch=%u R0=%.4f", static_cast<double>(stored.amp),
             static_cast<unsigned>(stored.channel), static_cast<double>(stored.curvature));
}

// All shared state is touched under g_lock, including these NVS calls: they
// happen at most once a minute, and a 30 ms stall of the sensor task costs one
// sample, which is far cheaper than reasoning about a half-updated baseline.
void persistBaseline(const QualityBaseline &baseline)
{
    lock();
    if (g_key[0] == '\0' || !baseline.valid) {
        unlock();
        return;
    }
    nvs_handle_t handle = 0;
    if (nvs_open(kNamespace, NVS_READWRITE, &handle) != ESP_OK) {
        unlock();
        return;
    }
    const StoredBaseline stored{kBaselineMagic, baseline.amp, baseline.curvature,
                                static_cast<uint8_t>(baseline.channel)};
    const esp_err_t err = nvs_set_blob(handle, g_key, &stored, sizeof(stored));
    if (err == ESP_OK) {
        nvs_commit(handle);
    }
    nvs_close(handle);
    if (err == ESP_OK) {
        g_saved = stored;
        g_dirty = false;
    }
    unlock();
    if (err == ESP_OK) {
        ESP_LOGI(TAG, "baseline saved: A0=%.2f ch=%u R0=%.4f",
                 static_cast<double>(baseline.amp),
                 static_cast<unsigned>(baseline.channel),
                 static_cast<double>(baseline.curvature));
    } else {
        ESP_LOGW(TAG, "baseline save failed: %s", esp_err_to_name(err));
    }
}

// Runs about once a second from sensor_task. NVS writes take tens of
// milliseconds, so they happen at most once a minute, only from the sensor
// task, and never from the BLE host task: a blocked NimBLE host risks a
// connection event, while a blocked sensor read costs one sample.
//
// That is also why an assignment change does not force a save. The outgoing
// baseline is at most a minute stale on flash, which is a far cheaper trade
// than stalling the command path on a flash write while the instructor waits
// for an ack.
void maybeSaveBaseline(const QualityBaseline &baseline, uint32_t now_ms)
{
    lock();
    if (!baseline.valid || g_key[0] == '\0') {
        unlock();
        return;
    }
    if (std::fabs(baseline.amp - g_saved.amp) > 0.5f ||
        std::fabs(baseline.curvature - g_saved.curvature) > 0.001f ||
        static_cast<uint8_t>(baseline.channel) != g_saved.channel) {
        g_dirty = true;
    }
    const bool due = g_dirty && now_ms - g_last_save_ms >= kSaveIntervalMs;
    if (due) {
        g_last_save_ms = now_ms;
    }
    unlock();
    if (due) {
        persistBaseline(baseline);
    }
}

}  // namespace

void activityServiceInit()
{
    if (g_lock == nullptr) {
        g_lock = xSemaphoreCreateMutex();
    }
}

void activityServiceOnImu(const ImuSample &sample, uint32_t now_ms)
{
    if (!sample.valid) {
        return;
    }

    ActivitySample s;
    s.accel_m_s2[0] = sample.accel_x;
    s.accel_m_s2[1] = sample.accel_y;
    s.accel_m_s2[2] = sample.accel_z;
    s.gyro_dps[0] = sample.gyro_x;
    s.gyro_dps[1] = sample.gyro_y;
    s.gyro_dps[2] = sample.gyro_z;
    s.timestamp_ms = sample.timestamp_ms != 0 ? sample.timestamp_ms : now_ms;
    s.valid = true;

    QualityBaseline baseline;
    lock();
    g_agg.onSample(s);
    if (++g_samples_since_check >= 25) {  // ~1 s at 25 Hz
        g_samples_since_check = 0;
        baseline = g_agg.baseline();
    }
    unlock();

    if (baseline.valid) {
        maybeSaveBaseline(baseline, now_ms);
    }
}

void activityServiceSetHrContact(bool good)
{
    lock();
    g_agg.setHrContact(good);
    unlock();
}

bool activityServiceSnapshot(ActivitySnapshot &out, uint32_t now_ms)
{
    lock();
    ActivityWindow window;
    (void)g_agg.cut(now_ms);
    // Drain to the newest freshly closed window. Only return true when a new
    // window actually closed: re-emitting the previous g_latest on low coverage
    // or a stalled IMU would double-count reps and timed_s on the server.
    bool got_new = false;
    while (g_agg.takeWindow(window)) {
        g_latest.window = window;
        g_latest.valid = true;
        got_new = true;
    }
    g_latest.gate = g_gate;
    if (got_new) {
        out = g_latest;
    } else {
        out = ActivitySnapshot{};
    }
    unlock();
    return got_new;
}

void activityServiceTotals(ActivityTotals &out)
{
    lock();
    out.gate = g_agg.repGate();
    out.timed = g_agg.timedMode();
    out.reps = g_agg.totalReps();
    out.timed_s = g_agg.totalTimedS();
    unlock();
}

bool activityServicePeek(ActivitySnapshot &out)
{
    lock();
    out = g_latest;
    unlock();
    return out.valid;
}

void activityServiceSetAssignment(const char *exercise, const char *category,
                                  const char *tracking)
{
    char key[sizeof(g_key)] = {};
    if (exercise != nullptr && exercise[0] != '\0') {
        std::snprintf(key, sizeof(key), "%08x", static_cast<unsigned>(exerciseHash(exercise)));
    }

    RepGate gate = RepGate::Off;
    lock();
    std::memcpy(g_key, key, sizeof(g_key));
    g_saved = StoredBaseline{};
    g_dirty = false;
    g_last_save_ms = 0;
    g_agg.setAssignment(exercise, category, tracking);
    gate = g_agg.repGate();
    g_gate = gate;
    g_latest = ActivitySnapshot{};
    unlock();

    // A read, not a write: small, bounded, and the participant's next rep is
    // measured against it, so it cannot be deferred.
    loadBaseline(key);

    ESP_LOGI(TAG, "assignment \"%s\" gate=%d", exercise != nullptr ? exercise : "",
             static_cast<int>(gate));
}

}  // namespace band
