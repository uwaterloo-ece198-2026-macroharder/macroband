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
    if (failures == 0) {
        std::printf("ppg_signal_test: all passed\n");
    }
    return failures == 0 ? 0 : 1;
}
