// Host test for main/core/ppg_signal.cpp. No ESP-IDF, no hardware.
//
//   clang++ -std=c++17 -Wall -Wextra -Werror -I main test/ppg_signal_test.cpp main/core/ppg_signal.cpp -o build/host/ppg_signal_test && build/host/ppg_signal_test
//
// Synthetic signals are modelled on a bench log from the arm: IR near 98,000
// counts, drifting down ~60 counts/s, with a pulse of a few tenths of a percent.

#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdio>

#include "core/ppg_signal.hpp"

namespace {

int failures = 0;

void expect(bool condition, const char *what)
{
    if (!condition) {
        std::printf("FAIL: %s\n", what);
        ++failures;
    }
}

constexpr float kRateHz = 25.0f;
constexpr float kPi = 3.14159265f;

// Arm-like IR: drifting level plus a sine pulse of `pp_permille` peak-to-peak.
uint32_t armSample(size_t n, float pp_permille, float bpm)
{
    const float t = static_cast<float>(n) / kRateHz;
    const float level = 98000.0f - 60.0f * t;
    const float pulse = 0.5f * (pp_permille / 1000.0f) * level *
                        std::sin(2.0f * kPi * (bpm / 60.0f) * t);
    return static_cast<uint32_t>(level + pulse);
}

void testDriftAloneIsNotPulse()
{
    band::PpgSignal s;
    for (size_t n = 0; n < 250; ++n) {
        expect(!s.update(armSample(n, 0.0f, 70.0f)).jump, "steady drift never flags a jump");
    }
    // The old 10 s peak-to-peak read this same drift as ~0.6% "perfusion".
    expect(s.perfusionPermille() == 0, "drift-only signal has no pulse strength");
}

void testArmPulseIsMeasured()
{
    band::PpgSignal s;
    bool jumped = false;
    for (size_t n = 0; n < 250; ++n) {
        jumped = jumped || s.update(armSample(n, 3.0f, 70.0f)).jump;
    }
    const uint16_t pi = s.perfusionPermille();
    std::printf("  arm pulse 0.3%% p-p at 70 bpm -> PI %u.%u%%\n", pi / 10u, pi % 10u);
    expect(!jumped, "pulse never flags a jump");
    expect(pi >= 2 && pi <= 4, "0.3% pulse reads as about 0.3%");
}

void testStrongFingerPulseIsNotAJump()
{
    band::PpgSignal s;
    bool jumped = false;
    for (size_t n = 0; n < 250; ++n) {
        jumped = jumped || s.update(armSample(n, 50.0f, 120.0f)).jump;
    }
    expect(!jumped, "a 5% fingertip pulse at 120 bpm is not a jump");
}

void testStrengthNeedsThreeSeconds()
{
    band::PpgSignal s;
    for (size_t n = 0; n < band::PpgSignal::kStrengthSamples - 1; ++n) {
        s.update(armSample(n, 3.0f, 70.0f));
    }
    expect(s.perfusionPermille() == 0, "no strength before 3 s");
    s.update(armSample(band::PpgSignal::kStrengthSamples, 3.0f, 70.0f));
    expect(s.perfusionPermille() > 0, "strength available at 3 s");
}

void testBandPutOnFlagsJumps()
{
    // The bench log's bad readings came from a window that still held the
    // band going on: IR climbing to ~99,000 over about half a second.
    // The ramp ends at the settled level, so only the climb itself is a jump.
    band::PpgSignal s;
    size_t jumps = 0;
    for (size_t n = 0; n < 12; ++n) {
        const uint32_t ir = 10000u + static_cast<uint32_t>(n) * 8000u;  // ends at 98,000
        jumps += s.update(ir).jump ? 1u : 0u;
    }
    expect(jumps == 11, "every step of the rising edge restarts the conditioner");
    for (size_t n = 0; n < 100; ++n) {
        expect(!s.update(armSample(n, 3.0f, 70.0f)).jump, "settled contact stops flagging");
    }
}

void testJumpRestartsStrength()
{
    band::PpgSignal s;
    for (size_t n = 0; n < 100; ++n) {
        s.update(armSample(n, 3.0f, 70.0f));
    }
    expect(s.perfusionPermille() > 0, "strength before the bump");
    expect(s.update(60000).jump, "a 40% step is a jump");
    expect(s.perfusionPermille() == 0, "a jump restarts the 3 s strength window");
}

void testSmootherWaitsForThreeResults()
{
    band::BpmSmoother m;
    expect(m.push(68) == 0, "one result is not shown");
    expect(m.push(70) == 0, "two results are not shown");
    expect(m.push(69) == 69, "third result shows the median");
}

void testSmootherIgnoresZero()
{
    band::BpmSmoother m;
    m.push(68);
    m.push(68);
    m.push(68);
    expect(m.push(0) == 68, "a no-rate result leaves the value alone");
}

void testSmootherDropsLoneOutlier()
{
    // Steady log values with one wild result in the middle.
    band::BpmSmoother m;
    const uint16_t in[] = {68, 65, 68, 150, 65, 68, 42, 68};
    bool wild = false;
    for (const uint16_t v : in) {
        const uint16_t shown = m.push(v);
        wild = wild || (shown != 0 && (shown < 60 || shown > 75));
    }
    expect(!wild, "lone 150 and 42 never reach the screen");
    expect(m.value() == 68, "value stays at the steady rate");
}

void testSmootherAcceptsRealChange()
{
    band::BpmSmoother m;
    for (int i = 0; i < 5; ++i) {
        m.push(70);
    }
    int seconds = 0;
    while (m.push(100) != 100 && seconds < 10) {
        ++seconds;
    }
    std::printf("  70 -> 100 bpm accepted after %d more result(s)\n", seconds + 1);
    expect(seconds + 1 <= 4, "a sustained change is accepted within 4 results");
}

void testSmootherTracksGradualChange()
{
    band::BpmSmoother m;
    uint16_t bpm = 70;
    for (int i = 0; i < 5; ++i) {
        m.push(bpm);
    }
    // Warm-up: +3 bpm per second, always inside the step limit.
    for (int i = 0; i < 10; ++i) {
        bpm = static_cast<uint16_t>(bpm + 3);
        m.push(bpm);
    }
    expect(m.value() >= 94, "a gradual climb is followed without a hold");
}

// Arm-like pulse with a sharp upstroke and slow fall, as reflected IR shows it
// (the level dips as blood volume rises). `noise` adds +/- that many counts.
uint32_t pulseSample(size_t n, float bpm, float depth_counts, float noise)
{
    const float t = static_cast<float>(n) / kRateHz;
    const float period = 60.0f / bpm;
    const float phase = std::fmod(t, period) / period;
    const float shape = phase < 0.15f ? phase / 0.15f : (1.0f - phase) / 0.85f;
    const float jitter = noise * std::sin(static_cast<float>(n) * 2.399f);
    return static_cast<uint32_t>(98000.0f - 40.0f * t - depth_counts * shape + jitter);
}

struct TraceRun {
    size_t beats = 0;
    uint32_t interval = 0;
};

TraceRun runTrace(float bpm, float depth, float noise, size_t samples)
{
    band::PpgSignal sig;
    band::PulseTrace trace;
    TraceRun out{};
    for (size_t n = 0; n < samples; ++n) {
        const uint32_t ir = pulseSample(n, bpm, depth, noise);
        out.beats += trace.update(sig.update(ir).ac, ir).beat ? 1u : 0u;
    }
    out.interval = trace.lastIntervalSamples();
    return out;
}

void testTraceMarksEachBeat()
{
    // 70 bpm for 20 s: 23 beats, minus the 1 s settle.
    const TraceRun r = runTrace(70.0f, 300.0f, 0.0f, 500);
    std::printf("  trace 70 bpm, 20 s -> %zu beats, interval %u samples\n", r.beats,
                static_cast<unsigned>(r.interval));
    expect(r.beats >= 20 && r.beats <= 23, "one mark per beat at 70 bpm");
    expect(r.interval >= 20 && r.interval <= 22, "interval is about 21.4 samples");
}

void testTraceFastRate()
{
    const TraceRun r = runTrace(150.0f, 300.0f, 0.0f, 500);
    std::printf("  trace 150 bpm, 20 s -> %zu beats\n", r.beats);
    expect(r.beats >= 44 && r.beats <= 50, "one mark per beat at 150 bpm");
}

void testTraceWithNoise()
{
    // Noise at a fifth of the pulse depth must not add or drop beats.
    const TraceRun r = runTrace(70.0f, 300.0f, 60.0f, 500);
    std::printf("  trace 70 bpm + noise -> %zu beats\n", r.beats);
    expect(r.beats >= 20 && r.beats <= 23, "noise does not double-count beats");
}

void testTraceIgnoresNoiseAlone()
{
    // No pulse, only +/- 20 counts of noise: below the 0.05% floor (49 counts).
    const TraceRun r = runTrace(70.0f, 0.0f, 20.0f, 500);
    expect(r.beats == 0, "noise alone marks no beats");
    expect(r.interval == 0, "no interval without beats");
}

void testTraceBeatsPointUp()
{
    // Reflected IR dips on each beat; the trace inverts it, so its value
    // must be highest where the IR is lowest.
    band::PpgSignal sig;
    band::PulseTrace trace;
    float hi = -1e9f;
    float lo = 1e9f;
    for (size_t n = 0; n < 250; ++n) {
        const uint32_t ir = pulseSample(n, 70.0f, 300.0f, 0.0f);
        const band::TraceStep s = trace.update(sig.update(ir).ac, ir);
        if (n > 50) {
            hi = s.value > hi ? s.value : hi;
            lo = s.value < lo ? s.value : lo;
        }
    }
    expect(hi > 100.0f && lo < -50.0f, "trace swings around zero with the pulse");
}

void testTraceIntervalGoesStale()
{
    band::PpgSignal sig;
    band::PulseTrace trace;
    for (size_t n = 0; n < 250; ++n) {
        const uint32_t ir = pulseSample(n, 70.0f, 300.0f, 0.0f);
        trace.update(sig.update(ir).ac, ir);
    }
    expect(trace.lastIntervalSamples() != 0, "interval while beating");
    for (size_t n = 0; n < 100; ++n) {
        trace.update(0.0f, 98000);
    }
    expect(trace.lastIntervalSamples() == 0, "interval clears after 3 s without a beat");
}

void testSmootherReset()
{
    band::BpmSmoother m;
    for (int i = 0; i < 5; ++i) {
        m.push(70);
    }
    m.reset();
    expect(m.value() == 0, "reset clears the shown value");
    expect(m.push(90) == 0, "after reset it waits for three results again");
}

// Realistic arterial PPG waveform (sharp systole + 2nd/3rd harmonics).
float arterialShape(float phase)
{
    return std::sin(2.0f * kPi * phase) +
           0.35f * std::sin(4.0f * kPi * phase - 0.8f) +
           0.10f * std::sin(6.0f * kPi * phase);
}

// Deterministic pseudo-noise in [-1, 1] so host tests are reproducible.
float detNoise(size_t n)
{
    uint32_t x = static_cast<uint32_t>(n * 2654435761u);
    x ^= x >> 13;
    x *= 1274126177u;
    x ^= x >> 16;
    return (static_cast<float>(x & 0xFFFFu) / 32767.5f) - 1.0f;
}

void testTrackerSubharmonicRejection()
{
    // 100 bpm arm pulse hit with heavy 50 bpm alternating modulation and 0.72 Hz
    // (43 bpm) drift for 10 s: must stay near 100 bpm and never drop to 40-55.
    band::HrTracker tr;
    band::HrImuInput still{};
    still.accel_z = 9.81f;
    still.valid = true;
    float phase = 0.0f;
    uint16_t min_seen = 999;
    uint16_t max_seen = 0;
    for (size_t n = 0; n < 30 * 25; ++n) {
        const float t = static_cast<float>(n) / kRateHz;
        phase += (100.0f / 60.0f) / kRateHz;
        const float sub = (t >= 12.0f && t <= 22.0f)
                              ? 0.45f * std::sin(2.0f * kPi * (50.0f / 60.0f) * t)
                              : 0.0f;
        const float drift = (t >= 12.0f && t <= 22.0f)
                                ? 150.0f * std::sin(2.0f * kPi * 0.72f * t)
                                : 0.0f;
        const float ir_f = 98000.0f - 40.0f * t -
                           180.0f * (1.0f + sub) * arterialShape(phase) +
                           drift + 25.0f * detNoise(n);
        tr.pushSample(static_cast<uint32_t>(ir_f), still);
        if ((n + 1) % 25 == 0) {
            const uint16_t bpm = tr.estimate(kRateHz);
            if ((n + 1) / 25 >= 8) {
                if (bpm < min_seen) min_seen = bpm;
                if (bpm > max_seen) max_seen = bpm;
            }
        }
    }
    std::printf("  tracker 100 bpm + 50 bpm subharmonic -> range [%u, %u]\n",
                static_cast<unsigned>(min_seen), static_cast<unsigned>(max_seen));
    expect(min_seen >= 95 && max_seen <= 105,
           "tracker stays locked near 100 bpm despite subharmonic + 43 bpm drift");
}

void testTrackerExerciseOnsetAndCurls()
{
    // 95 bpm still -> at t=12 s: 5% IR strap shift + 1.5 s chaotic onset ->
    // rhythmic 0.85 Hz (51/min) curls with 5x motion artifact while HR climbs
    // from 95 to 130 bpm. Must not drop to 51 bpm or blank out on onset.
    band::HrTracker tr;
    float phase = 0.0f;
    bool dipped_low = false;
    bool dropped_zero = false;
    uint16_t final_bpm = 0;
    for (size_t n = 0; n < 38 * 25; ++n) {
        const float t = static_cast<float>(n) / kRateHz;
        const float bpm_true = t < 12.0f ? 95.0f
                                         : (95.0f + 1.5f * (t - 12.0f) > 130.0f
                                                ? 130.0f
                                                : 95.0f + 1.5f * (t - 12.0f));
        phase += (bpm_true / 60.0f) / kRateHz;
        const float dc = t < 12.0f ? 98000.0f : 93000.0f;
        band::HrImuInput imu{};
        imu.accel_z = 9.81f;
        imu.valid = true;
        float motion_ppg = 0.0f;
        if (t >= 12.0f && t < 13.5f) {
            imu.accel_x = 4.0f * std::sin(2.0f * kPi * 1.3f * (t - 12.0f)) + 1.5f * detNoise(n + 11);
            imu.accel_y = 3.0f * std::cos(2.0f * kPi * 0.9f * (t - 12.0f));
            imu.gyro_x = 120.0f;
            motion_ppg = 1200.0f * std::sin(2.0f * kPi * 0.75f * (t - 12.0f)) + 400.0f * detNoise(n + 7);
        } else if (t >= 13.5f) {
            imu.accel_x = 5.5f * std::sin(2.0f * kPi * 0.85f * (t - 13.5f));
            imu.accel_y = 2.5f * std::sin(2.0f * kPi * 1.70f * (t - 13.5f) + 0.4f);
            imu.gyro_x = 80.0f * std::cos(2.0f * kPi * 0.85f * (t - 13.5f));
            motion_ppg = 900.0f * std::sin(2.0f * kPi * 0.85f * (t - 13.5f) - 0.25f) +
                         300.0f * std::sin(2.0f * kPi * 1.70f * (t - 13.5f) + 0.1f);
        }
        const float ir_f = dc - 180.0f * arterialShape(phase) + motion_ppg + 25.0f * detNoise(n);
        tr.pushSample(static_cast<uint32_t>(ir_f), imu);
        if ((n + 1) % 25 == 0) {
            const uint16_t est = tr.estimate(kRateHz);
            const size_t sec = (n + 1) / 25;
            if (sec >= 8) {
                if (est == 0) dropped_zero = true;
                if (est > 0 && est < 85) dipped_low = true;
            }
            final_bpm = est;
        }
    }
    std::printf("  tracker onset + curls (51/min) -> final %u bpm (dipped=%d zero=%d)\n",
                static_cast<unsigned>(final_bpm), dipped_low ? 1 : 0, dropped_zero ? 1 : 0);
    expect(!dropped_zero, "onset step does not blank BPM to 0");
    expect(!dipped_low, "never locks onto 51/min curl cadence or drops to 40s");
    expect(final_bpm >= 118 && final_bpm <= 135, "tracks rising HR up near 130 bpm");
}

void testTrackerJoggingMotionCancellation()
{
    // 75 bpm -> jogging at 2.4 Hz (144 spm) with 5.5x motion artifact while HR
    // climbs to 130 bpm.
    band::HrTracker tr;
    float phase = 0.0f;
    bool jumped_to_cadence = false;
    uint16_t final_bpm = 0;
    for (size_t n = 0; n < 38 * 25; ++n) {
        const float t = static_cast<float>(n) / kRateHz;
        const float bpm_true = t < 10.0f ? 75.0f
                                         : (75.0f + 2.0f * (t - 10.0f) > 130.0f
                                                ? 130.0f
                                                : 75.0f + 2.0f * (t - 10.0f));
        phase += (bpm_true / 60.0f) / kRateHz;
        band::HrImuInput imu{};
        imu.accel_z = 9.81f;
        imu.valid = true;
        float motion_ppg = 0.0f;
        if (t >= 10.0f) {
            imu.accel_x = 8.0f * std::sin(2.0f * kPi * 2.4f * (t - 10.0f));
            imu.accel_y = 4.0f * std::cos(2.0f * kPi * 2.4f * (t - 10.0f));
            motion_ppg = 1100.0f * std::sin(2.0f * kPi * 2.4f * (t - 10.0f) - 0.3f);
        }
        const float ir_f = 95000.0f - 200.0f * arterialShape(phase) + motion_ppg + 25.0f * detNoise(n);
        tr.pushSample(static_cast<uint32_t>(ir_f), imu);
        if ((n + 1) % 25 == 0) {
            const uint16_t est = tr.estimate(kRateHz);
            const size_t sec = (n + 1) / 25;
            if (sec >= 10 && sec <= 22 && est > 135) {
                jumped_to_cadence = true;
            }
            final_bpm = est;
        }
    }
    std::printf("  tracker jogging 144 spm -> final %u bpm\n", static_cast<unsigned>(final_bpm));
    expect(!jumped_to_cadence, "does not jump to 144 spm jogging cadence");
    expect(final_bpm >= 112 && final_bpm <= 135, "tracks rising HR during jogging");
}

void testTrackerLowAndHighRates()
{
    band::HrImuInput still{};
    still.accel_z = 9.81f;
    still.valid = true;

    // Low resting HR = 52 bpm with strong 2nd harmonic at 104 bpm.
    band::HrTracker low_tr;
    float ph = 0.0f;
    uint16_t low_est = 0;
    for (size_t n = 0; n < 18 * 25; ++n) {
        ph += (52.0f / 60.0f) / kRateHz;
        const float ir_f = 98000.0f - 200.0f * arterialShape(ph) + 20.0f * detNoise(n);
        low_tr.pushSample(static_cast<uint32_t>(ir_f), still);
        if ((n + 1) % 25 == 0) {
            low_est = low_tr.estimate(kRateHz);
        }
    }
    expect(low_est >= 50 && low_est <= 54, "locks onto low 52 bpm without doubling to 104");

    // High exercise HR = 165 bpm.
    band::HrTracker high_tr;
    ph = 0.0f;
    uint16_t high_est = 0;
    for (size_t n = 0; n < 18 * 25; ++n) {
        ph += (165.0f / 60.0f) / kRateHz;
        const float ir_f = 98000.0f - 220.0f * arterialShape(ph) + 20.0f * detNoise(n);
        high_tr.pushSample(static_cast<uint32_t>(ir_f), still);
        if ((n + 1) % 25 == 0) {
            high_est = high_tr.estimate(kRateHz);
        }
    }
    expect(high_est >= 162 && high_est <= 168, "locks onto high 165 bpm without halving");
}

void testTrackerReacquiresAndUsesMeasuredSps()
{
    band::HrImuInput still{};
    still.accel_z = 9.81f;
    still.valid = true;

    // Bad 48 bpm artifact for first 8 s, then clean 102 bpm -> must re-lock.
    band::HrTracker tr;
    float ph = 0.0f;
    uint16_t est = 0;
    for (size_t n = 0; n < 28 * 25; ++n) {
        const float t = static_cast<float>(n) / kRateHz;
        ph += (102.0f / 60.0f) / kRateHz;
        const float ir_f = t < 8.0f
                               ? 98000.0f + 500.0f * std::sin(2.0f * kPi * (48.0f / 60.0f) * t)
                               : 98000.0f - 180.0f * arterialShape(ph) + 15.0f * detNoise(n);
        tr.pushSample(static_cast<uint32_t>(ir_f), still);
        if ((n + 1) % 25 == 0) {
            est = tr.estimate(kRateHz);
        }
    }
    expect(est >= 99 && est <= 105, "re-acquires true 102 bpm after bad initial lock");

    // Non-nominal oscillator rate (26.2 Hz), true 100 bpm.
    band::HrTracker sps_tr;
    const float real_fs = 26.2f;
    ph = 0.0f;
    uint16_t sps_est = 0;
    for (size_t n = 0; n < static_cast<size_t>(16.0f * real_fs); ++n) {
        ph += (100.0f / 60.0f) / real_fs;
        const float ir_f = 98000.0f - 180.0f * arterialShape(ph) + 15.0f * detNoise(n);
        sps_tr.pushSample(static_cast<uint32_t>(ir_f), still);
        if ((n + 1) % 26 == 0) {
            sps_est = sps_tr.estimate(real_fs);
        }
    }
    expect(sps_est >= 98 && sps_est <= 102, "measured sps compensates oscillator tolerance");
}

void testTrackerCoastsThenClearsOnDeadSignal()
{
    band::HrTracker tr;
    band::HrImuInput no_imu{};
    float ph = 0.0f;
    for (size_t n = 0; n < 12 * 25; ++n) {
        ph += (88.0f / 60.0f) / kRateHz;
        const float ir_f = 98000.0f - 180.0f * arterialShape(ph);
        tr.pushSample(static_cast<uint32_t>(ir_f), no_imu);
        if ((n + 1) % 25 == 0) {
            tr.estimate(kRateHz);
        }
    }
    expect(tr.bpm() >= 86 && tr.bpm() <= 90, "locked at 88 bpm without IMU");

    // 3 s of flat/dead signal -> should still coast at ~88 bpm.
    for (size_t s = 0; s < 3; ++s) {
        for (size_t n = 0; n < 25; ++n) {
            tr.pushSample(98000u, no_imu);
        }
        tr.estimate(kRateHz);
    }
    expect(tr.bpm() >= 86 && tr.bpm() <= 90, "coasts through brief 3 s dropout");

    // 25 more seconds of flat signal -> must clear rather than hold forever.
    for (size_t s = 0; s < 25; ++s) {
        for (size_t n = 0; n < 25; ++n) {
            tr.pushSample(98000u, no_imu);
        }
        tr.estimate(kRateHz);
    }
    expect(tr.bpm() == 0, "clears BPM after prolonged loss of readable pulse");
}

void testTrackerIgnoresInanimateSurfaceNoise()
{
    // Band sitting face-down on a desk: high steady IR (~60,000) with tiny
    // +/- 5 count ADC/ambient ripple (PI = 0.0%) must never false-lock.
    band::HrTracker tr;
    band::HrImuInput still{};
    still.accel_z = 9.81f;
    still.valid = true;
    uint16_t max_bpm = 0;
    for (size_t n = 0; n < 20 * 25; ++n) {
        const float t = static_cast<float>(n) / kRateHz;
        const float ripple = 4.0f * std::sin(2.0f * kPi * (168.0f / 60.0f) * t);
        const float ir_f = 60040.0f + ripple + 3.0f * detNoise(n);
        tr.pushSample(static_cast<uint32_t>(ir_f), still);
        if ((n + 1) % 25 == 0) {
            const uint16_t bpm = tr.estimate(kRateHz);
            if (bpm > max_bpm) max_bpm = bpm;
        }
    }
    expect(max_bpm == 0, "inanimate surface ripple never false-locks a BPM");
}

void testTrackerWeakBicepAndRecoveryFrom50BpmTrap()
{
    // 1. Weak 0.08% bicep pulse at 86 bpm must not be rejected by the noise floor.
    band::HrTracker weak_tr;
    band::HrImuInput still{};
    still.accel_z = 9.81f;
    still.valid = true;
    float ph = 0.0f;
    uint16_t weak_est = 0;
    for (size_t n = 0; n < 16 * 25; ++n) {
        ph += (86.0f / 60.0f) / kRateHz;
        const float ir_f = 95000.0f - 38.0f * arterialShape(ph) + 5.0f * detNoise(n);
        weak_tr.pushSample(static_cast<uint32_t>(ir_f), still);
        if ((n + 1) % 25 == 0) {
            weak_est = weak_tr.estimate(kRateHz);
        }
    }
    expect(weak_est >= 83 && weak_est <= 89, "weak 0.08% bicep pulse still locks cleanly");

    // 2. Bad ~50 bpm lock at startup followed by true 98 bpm pulse + residual
    //    50 bpm drift must NOT get trapped at 50 bpm by the 2x harmonic guard.
    band::HrTracker trap_tr;
    ph = 0.0f;
    uint16_t trap_est = 0;
    for (size_t n = 0; n < 24 * 25; ++n) {
        const float t = static_cast<float>(n) / kRateHz;
        ph += (98.0f / 60.0f) / kRateHz;
        const float ir_f = t < 9.0f
                               ? 95000.0f + 400.0f * std::sin(2.0f * kPi * (50.0f / 60.0f) * t)
                               : 95000.0f - 120.0f * arterialShape(ph) +
                                     45.0f * std::sin(2.0f * kPi * (50.0f / 60.0f) * t) +
                                     10.0f * detNoise(n);
        trap_tr.pushSample(static_cast<uint32_t>(ir_f), still);
        if ((n + 1) % 25 == 0) {
            trap_est = trap_tr.estimate(kRateHz);
        }
    }
    expect(trap_est >= 95 && trap_est <= 101, "recovers from bad 50 bpm startup lock to 98 bpm");
}

void testTrackerNoDropOnHugeLowDriftAndEscapes50BpmTrap()
{
    band::HrImuInput still{};
    still.accel_z = 9.81f;
    still.valid = true;

    // 1. Locked at 96 bpm, then hit with a 6x larger amplitude (36x power)
    //    46 bpm non-harmonic smooth strap-drift wave for 12 s while true HR
    //    climbs 96 -> 106 bpm: must NOT drop to 40-50 bpm and must track rise.
    band::HrTracker drop_tr;
    float ph = 0.0f;
    uint16_t min_seen = 999;
    uint16_t final_est = 0;
    for (size_t n = 0; n < 26 * 25; ++n) {
        const float t = static_cast<float>(n) / kRateHz;
        const float bpm_true = t < 10.0f ? 96.0f
                                         : (96.0f + (t - 10.0f) > 106.0f ? 106.0f : 96.0f + (t - 10.0f));
        ph += (bpm_true / 60.0f) / kRateHz;
        const float drift = (t >= 10.0f && t <= 22.0f)
                                ? 720.0f * std::sin(2.0f * kPi * (46.0f / 60.0f) * t)
                                : 0.0f;
        const float ir_f = 95000.0f - 120.0f * arterialShape(ph) + drift + 12.0f * detNoise(n);
        drop_tr.pushSample(static_cast<uint32_t>(ir_f), still);
        if ((n + 1) % 25 == 0) {
            const uint16_t est = drop_tr.estimate(kRateHz);
            if ((n + 1) / 25 >= 8 && est > 0 && est < min_seen) {
                min_seen = est;
            }
            final_est = est;
        }
    }
    std::printf("  tracker 96->106 bpm + 6x 46 bpm drift -> min %u, final %u\n",
                static_cast<unsigned>(min_seen), static_cast<unsigned>(final_est));
    expect(min_seen >= 90, "never drops to 40-50 bpm during huge 46 bpm drift burst");
    expect(final_est >= 101 && final_est <= 110, "keeps tracking HR rise through 46 bpm drift");

    // 2. Genuinely locked onto a 52 bpm arterial signal first, then real HR is
    //    94 bpm while a persistent 50 bpm drift wave of 2x amplitude (4x power!)
    //    remains (non-harmonic: 50 vs 94). Must escape 50 bpm instead of trapping.
    band::HrTracker escape_tr;
    float ph52 = 0.0f;
    float ph94 = 0.0f;
    uint16_t locked_low = 0;
    uint16_t escaped = 0;
    for (size_t n = 0; n < 28 * 25; ++n) {
        const float t = static_cast<float>(n) / kRateHz;
        ph52 += (52.0f / 60.0f) / kRateHz;
        ph94 += (94.0f / 60.0f) / kRateHz;
        const float ir_f = t < 12.0f
                               ? 95000.0f - 180.0f * arterialShape(ph52) + 12.0f * detNoise(n)
                               : 95000.0f - 140.0f * arterialShape(ph94) +
                                     280.0f * std::sin(2.0f * kPi * (50.0f / 60.0f) * t) +
                                     12.0f * detNoise(n);
        escape_tr.pushSample(static_cast<uint32_t>(ir_f), still);
        if ((n + 1) % 25 == 0) {
            const uint16_t est = escape_tr.estimate(kRateHz);
            if ((n + 1) / 25 == 12) {
                locked_low = est;
            }
            escaped = est;
        }
    }
    std::printf("  tracker escape 52 -> 94 bpm (+ 2x 50 bpm drift) -> low %u, final %u\n",
                static_cast<unsigned>(locked_low), static_cast<unsigned>(escaped));
    expect(locked_low >= 49 && locked_low <= 55, "first genuinely locks at 52 bpm");
    expect(escaped >= 91 && escaped <= 97, "escapes 50 bpm trap to real 94 bpm despite 2x persistent 50 bpm drift");
}

}  // namespace

int main()
{
    testDriftAloneIsNotPulse();
    testArmPulseIsMeasured();
    testStrongFingerPulseIsNotAJump();
    testStrengthNeedsThreeSeconds();
    testBandPutOnFlagsJumps();
    testJumpRestartsStrength();
    testSmootherWaitsForThreeResults();
    testSmootherIgnoresZero();
    testSmootherDropsLoneOutlier();
    testSmootherAcceptsRealChange();
    testSmootherTracksGradualChange();
    testSmootherReset();
    testTraceMarksEachBeat();
    testTraceFastRate();
    testTraceWithNoise();
    testTraceIgnoresNoiseAlone();
    testTraceBeatsPointUp();
    testTraceIntervalGoesStale();
    testTrackerSubharmonicRejection();
    testTrackerExerciseOnsetAndCurls();
    testTrackerJoggingMotionCancellation();
    testTrackerLowAndHighRates();
    testTrackerReacquiresAndUsesMeasuredSps();
    testTrackerCoastsThenClearsOnDeadSignal();
    testTrackerIgnoresInanimateSurfaceNoise();
    testTrackerWeakBicepAndRecoveryFrom50BpmTrap();
    testTrackerNoDropOnHugeLowDriftAndEscapes50BpmTrap();
    if (failures == 0) {
        std::printf("ppg_signal_test: all passed\n");
    }
    return failures == 0 ? 0 : 1;
}
