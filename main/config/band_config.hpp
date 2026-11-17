#pragma once

#include <cstdint>

#include "driver/gpio.h"

namespace band {

// Pin map: ESP32-C3 Super Mini. See docs/BAND_PIN_DEFINITIONS.md.
inline constexpr gpio_num_t kPinBnoInt = GPIO_NUM_0;
inline constexpr gpio_num_t kPinMaxInt = GPIO_NUM_1;
inline constexpr gpio_num_t kPinLed1 = GPIO_NUM_2;
inline constexpr gpio_num_t kPinLed2 = GPIO_NUM_3;
inline constexpr gpio_num_t kPinBuzzer = GPIO_NUM_4;
inline constexpr gpio_num_t kPinButton1 = GPIO_NUM_5;
inline constexpr gpio_num_t kPinButton2 = GPIO_NUM_6;
inline constexpr gpio_num_t kPinButton0 = GPIO_NUM_7;
inline constexpr gpio_num_t kPinSda = GPIO_NUM_8;
inline constexpr gpio_num_t kPinScl = GPIO_NUM_9;
inline constexpr gpio_num_t kPinBnoReset = GPIO_NUM_10;

// BNO055 INT source. Auto keeps the data-ready source on SW 3.14+ and falls
// back to any-motion on older modules (this one reports 3.8). Set this to
// HighG when you want shock/impact detection, or NoMotion for inactivity.
enum class BnoIrqSource : uint8_t {
    Auto = 0,      // data-ready on SW >= 3.14, otherwise any-motion
    DataReady,     // ACC_BSX_DRDY: per-sample data available
    AnyMotion,     // ACC_AM: slope above threshold
    NoMotion,      // ACC_NM: below threshold for a duration
    HighG,         // ACC_HIGH_G: shock / impact spike
};

inline constexpr BnoIrqSource kBnoIrqSource = BnoIrqSource::Auto;

// Raw page-1 values for the selected source. Tune these when changing
// kBnoIrqSource; the driver writes them as-is.
// ACC_INT_SETTINGS: bits 4:2 = any/no-motion axes, bits 7:5 = high-G axes,
// bits 1:0 = any-motion duration.
inline constexpr uint8_t kBnoAnyMotionThres = 0x14;     // ACC_AM_THRES
inline constexpr uint8_t kBnoAnyMotionSettings = 0x1D;  // all axes, 2 samples
inline constexpr uint8_t kBnoNoMotionThres = 0x0A;      // ACC_NM_THRES
inline constexpr uint8_t kBnoNoMotionSet = 0x07;        // no-motion, ~4 s
inline constexpr uint8_t kBnoNoMotionSettings = 0x1C;   // all axes
inline constexpr uint8_t kBnoHighGThres = 0x80;         // ~2 g at 4 g range
inline constexpr uint8_t kBnoHighGDuration = 0x03;      // ~8 ms
inline constexpr uint8_t kBnoHighGSettings = 0xE0;      // all axes

// Shared-bus rate for the sensors (BNO055, MAX30102). Both parts are rated to
// 400 kHz; their transactions are a few bytes, so raising it buys nothing.
inline constexpr uint32_t kI2cFreqHz = 400'000;
// Display-only rate. A full-frame SSD1306 flush is ~1 KB, the bus's largest
// transfer, and it is what limits the UI frame rate. Sensors keep kI2cFreqHz on
// the same bus; the IDF master sets the clock per device.
inline constexpr uint32_t kDisplayI2cFreqHz = 1'000'000;
inline constexpr uint8_t kBno055Addr = 0x28;
inline constexpr uint8_t kBno055AltAddr = 0x29;
inline constexpr uint8_t kMax30102Addr = 0x57;
inline constexpr uint8_t kSsd1306Addr = 0x3C;

inline constexpr uint16_t kDisplayWidth = 128;
inline constexpr uint16_t kDisplayHeight = 64;
// Minimum time the boot logo stays on the panel before LVGL takes over, so a
// fast sensor init cannot make the splash flicker past.
inline constexpr uint32_t kBootSplashMs = 1200;

inline constexpr uint32_t kFrameWindowMs = 5000;
// Bicep contact runs lower than the finger demo (which used 12000).
inline constexpr uint32_t kPpgFingerThreshold = 3000;
// Perfusion index (pulse strength of the drift-removed IR, core/ppg_signal):
// separates "something is touching the sensor" from "there is a usable pulse".
// Starting guess for the arm, where the pulse is a few tenths of a percent.
// Tune on the bicep strap: sit still, read PI on the OXIMETER log line, and set
// this to about half the typical value.
inline constexpr uint16_t kPpgMinPerfusionPermille = 1;  // 0.1%
inline constexpr uint32_t kPpgSampleRateHz = 25;        // 100 sps / 4-sample average
// Pulse trace for the heart-rate page plot: every PPG sample (25 Hz), 64 of
// them, so the trace spans the last 2.56 s, about three beats at rest. A
// beat's upstroke lasts 0.1-0.15 s, so plotting less often than every sample
// blunts or skips it.
inline constexpr uint32_t kIrPlotWindowMs = 2560;
inline constexpr uint32_t kIrHistoryPushMs = 40;  // one PPG sample

// Staleness limits for consumers of SensorStore. Past these ages a reading is
// treated as absent rather than repeated.
inline constexpr uint32_t kImuMaxAgeMs = 500;
inline constexpr uint32_t kPpgMaxAgeMs = 1000;
inline constexpr uint32_t kHrMaxAgeMs = 10000;
inline constexpr uint32_t kButtonDebounceMs = 25;
// Interaction spec §4: one 1.5 s threshold for every long action and chord.
inline constexpr uint32_t kButtonLongPressMs = 1500;
// A second button must go down inside this window of the first to form a
// chord; later presses stay independent long presses.
inline constexpr uint32_t kButtonChordWindowMs = 250;

// IRQ bus. The dispatcher must not outrank sensor_task (6) or it can starve
// the sensor read path; it only debounces edges and forwards notifications.
inline constexpr uint32_t kIrqTaskPriority = 5;
inline constexpr uint32_t kIrqTaskStackBytes = 4096;
// Dispatcher wake-up for retry-mask housekeeping and periodic stats. Events
// wake it immediately; this is only the idle timeout.
inline constexpr uint32_t kIrqIdleTickMs = 100;
inline constexpr uint32_t kIrqStatsLogMs = 10000;

// Sensor task cadence. In IRQ mode the loop is driven by sensor interrupts;
// the 40 ms notification timeout keeps display/HR housekeeping running. Each
// sensor also has a 30 ms fallback so a missed or coalesced edge cannot stall
// its data path.
//
// Both sensor INTs are registered on the current hardware: MAX30102 PPG_RDY
// (falling edge) and BNO055 any-motion (rising edge; this module reports SW
// 3.8, so data-ready is unavailable). Any-motion is not per-sample, so IMU
// data is still read on the fallback at ~25 Hz. A 3.14+ module switches to
// ACC_BSX_DRDY automatically.
inline constexpr uint32_t kSensorLoopTickMs = 40;
inline constexpr uint32_t kSensorIrqFallbackMs = 30;
inline constexpr bool kBuzzerPassive = true;  // working hardware uses a passive piezo + LEDC tone
// Spec §8 proposes a lower pitch (~2 kHz): older adults often lose the high
// end, and the passive piezo has no volume control.
inline constexpr uint32_t kBuzzerFreqHz = 2000;

}  // namespace band
