#include "app/sensor_hub.hpp"

#include "app/activity_service.hpp"
#include "app/ble_service.hpp"
#include "config/band_config.hpp"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/task.h"

namespace band {
namespace {

constexpr const char *TAG = "SENSOR_HUB";

uint32_t nowMs()
{
    return static_cast<uint32_t>(esp_timer_get_time() / 1000);
}

// Contact is decided from two independent signals: the IR DC level says the
// emitter sees tissue, the perfusion index says the AC component is large
// enough to trust. Either one alone produces false positives on a loose strap.
ContactState contactFor(uint32_t ir, uint16_t perfusion_permille)
{
    if (ir <= kPpgFingerThreshold) {
        return ContactState::None;
    }
    if (perfusion_permille < kPpgMinPerfusionPermille) {
        return ContactState::Weak;
    }
    return ContactState::Good;
}

// The plot takes unsigned levels and scales its own window, so a
// fixed offset keeps the signed pulse positive without changing its shape.
uint32_t plotLevel(float ac)
{
    constexpr float kBias = 1048576.0f;  // 2^20, far beyond any pulse swing
    const float v = ac + kBias;
    if (v <= 0.0f) {
        return 0;
    }
    if (v >= 2.0f * kBias) {
        return 2u * 1048576u;
    }
    return static_cast<uint32_t>(v);
}

}  // namespace

esp_err_t SensorHub::init(I2cBus &bus, SensorStore &store, bool enable_irq)
{
    esp_err_t result = ESP_OK;
    store_ = &store;

    if (imu_.init(bus, &task_, enable_irq) == ESP_OK) {
        imu_ready_ = true;
    } else {
        ESP_LOGW(TAG, "BNO055 unavailable");
        result = ESP_FAIL;
    }

    if (ppg_.init(bus, &task_, enable_irq) == ESP_OK) {
        ppg_ready_ = true;
    } else {
        ESP_LOGW(TAG, "MAX30102 unavailable");
        result = ESP_FAIL;
    }

    // The IRQ handlers run in irq_task and publish which sensor fired. The
    // sensor task clears the mask, reads only that sensor, then rearms.
    imu_.setIrqSink(&irq_pending_, kImuIrqBit);
    ppg_.setIrqSink(&irq_pending_, kHrIrqBit);

    if (hr_.init(kPpgSampleRateHz) != ESP_OK) {
        ESP_LOGW(TAG, "HR algorithm unavailable");
        result = ESP_FAIL;
    }

    // Publish the boot value once; -1 means "unknown" and keeps the frame's
    // `battery` field absent rather than lying.
    store_->setBattery(static_cast<int8_t>(battery_.readPercent()), nowMs());

    return result;
}

esp_err_t SensorHub::start(IrqBus *irq)
{
    // Priority 8: above the WPA2 supplicant task (wpa2T, priority 7) so an
    // enterprise association cannot starve the PPG read past the 32-sample
    // MAX30102 FIFO (1.3 s); still well below the Wi-Fi driver (23). The task
    // runs ~1 ms every 40 ms, so the preemption cost is negligible.
    BaseType_t ok = xTaskCreate(taskEntry, "sensor_task", 8192, this, 8, &task_);
    if (ok != pdPASS) {
        task_ = nullptr;
        return ESP_ERR_NO_MEM;
    }

    // Register only after the task handle exists: the IRQ handlers notify
    // task_ and must not run against a null handle.
    if (irq != nullptr) {
        bool registered = true;
        if (imu_ready_ && imu_.irqEnabled()) {
            esp_err_t err = imu_.registerIrq(*irq);
            if (err != ESP_OK) {
                ESP_LOGW(TAG, "BNO055 IRQ registration failed: %s", esp_err_to_name(err));
                registered = false;
            }
        }
        if (ppg_ready_ && ppg_.irqEnabled()) {
            esp_err_t err = ppg_.registerIrq(*irq);
            if (err != ESP_OK) {
                ESP_LOGW(TAG, "MAX30102 IRQ registration failed: %s", esp_err_to_name(err));
                registered = false;
            }
        }
        if (registered) {
            irq_ = irq;
            use_irq_ = true;
        }
    }

    ESP_LOGI(TAG, "sensor task started (%s)", use_irq_ ? "irq" : "polled");
    return ESP_OK;
}

void SensorHub::taskEntry(void *arg)
{
    static_cast<SensorHub *>(arg)->run();
}

void SensorHub::readImu(uint32_t now)
{
    ImuSample sample;
    esp_err_t err = imu_.read(sample);
    if (err == ESP_OK) {
        last_imu_sample_ = sample;
        last_imu_sample_ms_ = now;
        store_->setImu(sample, now);
        // The activity window is a measurement pipeline of its own: it consumes
        // the raw sample, not a snapshot of the store (ACTIVITY_SCORING §9).
        activityServiceOnImu(sample, now);
        // Raw samples for offline tuning, only while a recorder is subscribed.
        bleRecordImu(sample);
    } else if (now - last_imu_error_log_ms_ >= 1000) {
        last_imu_error_log_ms_ = now;
        ESP_LOGW(TAG, "BNO055 read: %s", esp_err_to_name(err));
    }
    imu_.clearInterrupt();
    last_imu_read_ms_ = now;
}

void SensorHub::readPpg(uint32_t now)
{
    uint32_t red[32]{};
    uint32_t ir[32]{};
    size_t got = 0;
    esp_err_t err = ppg_.readFifo(red, ir, 32, &got);

    if (err == ESP_OK && got > 0) {
        if (ppg_first_sample_ms_ == 0) {
            ppg_first_sample_ms_ = now != 0 ? now : 1;
        } else {
            ppg_sample_total_ += static_cast<uint32_t>(got);
        }
        ppg_sec_samples_ += static_cast<uint32_t>(got);

        HrImuInput imu_in{};
        if (imu_ready_ && last_imu_sample_.valid &&
            freshFor(last_imu_sample_ms_, now, 200)) {
            imu_in.accel_x = last_imu_sample_.accel_x;
            imu_in.accel_y = last_imu_sample_.accel_y;
            imu_in.accel_z = last_imu_sample_.accel_z;
            imu_in.gyro_x = last_imu_sample_.gyro_x;
            imu_in.gyro_y = last_imu_sample_.gyro_y;
            imu_in.gyro_z = last_imu_sample_.gyro_z;
            imu_in.valid = true;
        }

        uint32_t max_ir = 0;
        for (size_t i = 0; i < got; ++i) {
            if (ir[i] > max_ir) {
                max_ir = ir[i];
            }
            if (ir[i] > kPpgFingerThreshold) {
                contact_lost_samples_ = 0;
                const PpgStep step = ppg_signal_.update(ir[i]);
                if (step.jump) {
                    // esp_health has no step absorption, so restart its window
                    // for clean ALG_BPM diagnostics. HrTracker absorbs the step
                    // inline without blanking BPM.
                    hr_.reset();
                }
                hr_.addSample(ir[i]);

                // Motion-cleaned, bandpass-filtered PPG drives both the primary
                // HR tracker and the live OLED waveform trace.
                const float clean = hr_tracker_.pushSample(ir[i], imu_in);
                // PulseTrace negates its input (raw IR dips on systole); passing
                // -clean * ir restores its expected sign and count scale.
                const float trace_ac = -clean * static_cast<float>(ir[i]);
                const TraceStep trace = pulse_trace_.update(trace_ac, ir[i]);
                store_->pushIrHistory(plotLevel(trace.value), trace.beat);
            } else {
                // Contact broke for this sample. Wait ~200 ms (5 samples) before
                // resetting HrTracker so a lone 1-sample glitch never wipes an
                // active lock, while genuine strap removal clears promptly.
                hr_.reset();
                ppg_signal_.reset();
                pulse_trace_.reset();
                if (contact_lost_samples_ < 255) {
                    ++contact_lost_samples_;
                }
                if (contact_lost_samples_ >= 5) {
                    hr_tracker_.reset();
                }
                // Flat trace while contact is broken, instead of freezing.
                store_->pushIrHistory(plotLevel(0.0f), false);
            }
        }
        // Contact is judged on the newest sample.
        const bool finger_present = ir[got - 1] > kPpgFingerThreshold;

        store_->setPpg({red[got - 1], ir[got - 1]}, now);

        if (finger_present) {
            const uint16_t bpm = hr_tracker_.bpm();
            const uint16_t permille = ppg_signal_.perfusionPermille();
            ContactState contact = contactFor(max_ir, permille);
            // On the bicep, PI routinely hovers around 0.0%-0.1%; once
            // HrTracker holds a valid locked HR and IR sees tissue, keep
            // contact Good so the UI/frame does not flicker to "Signal weak".
            if (contact == ContactState::Weak && bpm > 0) {
                contact = ContactState::Good;
            }
            store_->setHr({bpm, permille, contact}, now);
            if (contact != last_contact_) {
                last_contact_ = contact;
                // Only a known contact can say a still band is on a body
                // (ACTIVITY_SCORING §4.3).
                activityServiceSetHrContact(contact == ContactState::Good);
            }
        } else {
            hr_.reset();
            store_->clearHr(now);
            if (last_contact_ != ContactState::None) {
                last_contact_ = ContactState::None;
                activityServiceSetHrContact(false);
            }
        }
    } else if (err == ESP_ERR_INVALID_STATE) {
        // FIFO overflow: the stream has a discontinuity.
        hr_.reset();
        ppg_signal_.reset();
        hr_tracker_.reset();
        pulse_trace_.reset();
        contact_lost_samples_ = 0;
        ppg_sec_gap_ = true;
        store_->clearHr(now);
        if (last_contact_ != ContactState::None) {
            last_contact_ = ContactState::None;
            activityServiceSetHrContact(false);
        }
    } else if (err != ESP_OK) {
        ESP_LOGW(TAG, "MAX30102 read: %s", esp_err_to_name(err));
    }

    ppg_.clearInterrupt();
    last_ppg_read_ms_ = now;
}

void SensorHub::logTelemetry(uint32_t now)
{
    const SensorData snap = store_->snapshot();

    // Fields for checking BPM against a watch or a counted pulse: BPM is
    // HrTracker's motion-cleaned tracked value, SPEC its raw spectral peak,
    // SQI its peak energy share, ALG_BPM esp_health's raw output for
    // comparison, BEAT_BPM the trace detector's last interval, SPS the
    // measured PPG sample rate.
    const uint32_t interval = pulse_trace_.lastIntervalSamples();
    const unsigned beat_bpm =
        interval != 0 ? static_cast<unsigned>((60u * kPpgSampleRateHz + interval / 2) / interval)
                      : 0u;
    uint32_t sps_x100 = 0;
    if (ppg_first_sample_ms_ != 0 && now - ppg_first_sample_ms_ >= 1000) {
        sps_x100 = static_cast<uint32_t>(static_cast<uint64_t>(ppg_sample_total_) * 100000u /
                                         (now - ppg_first_sample_ms_));
    }

    ESP_LOGI("OXIMETER",
             "RAW_IR:%6lu RAW_RED:%6lu BPM:%3u CONTACT:%s PI:%u.%u%% ALG_BPM:%3d BEAT_BPM:%3u "
             "SPS:%lu.%02lu SPEC:%3u SQI:%3u%% MOT:%u",
             static_cast<unsigned long>(snap.ppg.reading.ir),
             static_cast<unsigned long>(snap.ppg.reading.red),
             static_cast<unsigned>(snap.hr.reading.bpm),
             snap.hr.reading.contact == ContactState::Good ? "GOOD"
                 : snap.hr.reading.contact == ContactState::Weak ? "WEAK"
                                                               : "NONE",
             snap.hr.reading.perfusion_permille / 10,
             snap.hr.reading.perfusion_permille % 10, hr_.bpm(), beat_bpm,
             static_cast<unsigned long>(sps_x100 / 100),
             static_cast<unsigned long>(sps_x100 % 100),
             static_cast<unsigned>(hr_tracker_.lastSpectralBpm()),
             static_cast<unsigned>(hr_tracker_.sqiPercent()),
             hr_tracker_.moving() ? 1u : 0u);

    const ImuSample &s = snap.imu.sample;
    if (s.valid) {
        ESP_LOGI("BNO055", "H:%5.1f R:%5.1f P:%5.1f Acc:%4.1f/%4.1f/%4.1f Cal[S%u G%u A%u M%u] T:%dC",
                 s.yaw, s.roll, s.pitch, s.accel_x, s.accel_y, s.accel_z,
                 static_cast<unsigned>(s.calib_sys), static_cast<unsigned>(s.calib_gyro),
                 static_cast<unsigned>(s.calib_accel), static_cast<unsigned>(s.calib_mag),
                 static_cast<int>(s.temperature));
    } else {
        ESP_LOGW("BNO055", "no valid sample at %lu ms", static_cast<unsigned long>(now));
    }
}

void SensorHub::run()
{
    for (;;) {
        uint32_t pending = 0;
        if (use_irq_) {
            // Sensor ISR handlers give this task a notification. The timeout
            // keeps HR processing and logging running even when no INT arrives.
            (void)ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(kSensorLoopTickMs));
            portENTER_CRITICAL(&irq_mux_);
            pending = irq_pending_;
            irq_pending_ = 0;
            portEXIT_CRITICAL(&irq_mux_);
        }

        uint32_t now = nowMs();
        const bool imu_fallback = use_irq_ && imu_ready_ &&
                                  (now - last_imu_read_ms_ >= kSensorIrqFallbackMs);
        const bool ppg_fallback = use_irq_ && ppg_ready_ &&
                                  (now - last_ppg_read_ms_ >= kSensorIrqFallbackMs);

        const bool read_imu = !use_irq_ || imu_fallback || ((pending & kImuIrqBit) != 0);
        const bool read_ppg = !use_irq_ || ppg_fallback || ((pending & kHrIrqBit) != 0);

        if (read_imu && imu_ready_) {
            readImu(now);
        }
        if (read_ppg && ppg_ready_) {
            readPpg(now);
        }

        if (use_irq_) {
            // Deferred sources are re-armed by the worker after the read.
            if (read_imu && imu_ready_) {
                irq_->rearm(IrqId::Imu);
            }
            if (read_ppg && ppg_ready_) {
                irq_->rearm(IrqId::Hr);
            }
        }

        now = nowMs();

        if (now - last_hr_process_ms_ >= 1000) {
            const uint32_t dt_ms = now - last_hr_process_ms_;
            if (last_hr_process_ms_ != 0 && !ppg_sec_gap_ && dt_ms >= 500 && dt_ms <= 2000) {
                const float inst_sps = static_cast<float>(ppg_sec_samples_) * 1000.0f /
                                       static_cast<float>(dt_ms);
                if (inst_sps >= 20.0f && inst_sps <= 30.0f) {
                    measured_sps_ = 0.85f * measured_sps_ + 0.15f * inst_sps;
                }
            }
            ppg_sec_samples_ = 0;
            ppg_sec_gap_ = false;
            last_hr_process_ms_ = now;

            hr_tracker_.estimate(measured_sps_);
            (void)hr_.process();
        }

        if (now - last_log_ms_ >= 1000) {
            last_log_ms_ = now;
            logTelemetry(now);
        }

        if (!use_irq_) {
            vTaskDelay(pdMS_TO_TICKS(kSensorLoopTickMs));
        }
    }
}

}  // namespace band
