#pragma once

#include <cstdint>

namespace band {

// Per-window accelerometer metrics for the `activity` frame fields
// (docs/ACTIVITY_SCORING.md). No ESP-IDF or FreeRTOS headers: `main/core`
// builds on the host, so the whole window contract is testable without a board
// (see test/activity_test.cpp).
//
// Slices implemented so far:
//   1. ENMO intensity, active fraction, worn/not-worn (§4).
//   2. Rep detection: amplitude-adaptive hysteresis, period gate, confidence (§5).
// Quality (§6) is still missing; the per-rep amplitude and period it needs are
// measured here already.
//
// The filter coefficients assume the sensor task's ~25 Hz cadence
// (kSensorLoopTickMs = 40). A materially different poll rate means redesigning
// them, not just porting the numbers.

// One IMU sample, in the units the BNO055 reports: acceleration in m/s^2
// (~1 mg resolution) and angular rate in deg/s.
struct ActivitySample {
    float accel_m_s2[3] = {};
    float gyro_dps[3] = {};
    uint32_t timestamp_ms = 0;
    bool valid = false;
};

// Which repetition band an assignment falls into. The gate exists because
// periodicity alone cannot tell a squat from an arm swing: a 1.5 Hz wave is a
// perfectly clean "rep" to a detector that does not know what was asked for.
enum class RepGate : uint8_t {
    Off = 0,       // no assignment, or a non-repetition block: never count
    LowerBody = 1, // squat, sit-to-stand, step: 1.2-6.0 s
    UpperBody = 2, // row, curl, press: 0.8-5.0 s
    Generic = 3,   // assigned but unrecognised: 0.8-6.0 s
};

// Exercise names in the wild are free text (`goblet_squat`, `step_ups`,
// `bodyweight_rows`, ...), and the protocol is ambiguous about `category`: the
// schema seeds `strength`/`endurance`, while the protocol example shows
// `squat_lunge`. So the name decides the band, and the category only rules out
// non-repetition work. Both interpretations therefore land somewhere sensible.
RepGate repGateFor(const char *exercise, const char *category);

// A closed window. `worn == false` is the only field that suppresses the others:
// when the band is off, the caller omits intensity, reps and quality entirely
// (ACTIVITY_SCORING §4.3), which is what keeps a band on a table from raising a
// false "idle" alarm.
struct ActivityWindow {
    bool worn = true;
    float enmo_g = 0.0f;           // mean ENMO over the window
    float intensity = 0.0f;        // 0..1, (ENMO - quiet) / span
    float active_fraction = 0.0f;  // share of samples with |lin| above the floor
    uint8_t reps = 0;              // completed reps that passed the period gate
    // The two counters (h and 1.6 h) agreed to within one rep. Not sent on the
    // wire; quality gating uses it (ACTIVITY_SCORING §6.4, gate 4).
    bool reps_consistent = true;
};

class ActivityAggregator {
public:
    // 5 s matches kFrameWindowMs; firmware passes it in so there is one source
    // of truth and this header stays free of the ESP-IDF config.
    static constexpr uint32_t kDefaultWindowMs = 5000;

    explicit ActivityAggregator(uint32_t window_ms = kDefaultWindowMs) : window_ms_(window_ms) {}

    // Drop all window and filter state (boot, exercise change, strap re-fit).
    // The learned noise floor, the quiet ENMO baseline and the HR-contact state
    // survive, since all three describe the participant and the strap rather
    // than the current sample burst; the floor re-adapts on its own if the
    // strap was moved.
    void reset(uint32_t now_ms);

    // The current assignment. Both may be null. Reps are gated by the exercise
    // name (see repGateFor); changing the assignment mid-window restarts rep
    // detection so a half-rep from the old movement cannot be counted.
    void setAssignment(const char *exercise, const char *category);
    RepGate repGate() const { return gate_; }

    // Feed one sample. `valid == false` is ignored, which is how a failed I2C
    // read becomes a gap rather than a spike at zero.
    void onSample(const ActivitySample& sample);

    // HR contact at the time the window closes. Only consulted when the window
    // is otherwise still: a still band with contact is a resting participant, a
    // still band without it is a band on a table. Left unknown (the default)
    // the aggregator assumes worn, so a caller that forgets to report contact
    // errs towards a harmless false "idle" and never towards a silent omission.
    void setHrContact(bool contact);

    // Copy the most recently closed window, if one has not been taken yet.
    // Returns false when nothing new closed; `out` is untouched then.
    bool takeWindow(ActivityWindow& out);

    // Quiet-baseline ENMO: the noise floor measured while the band was still,
    // used as the intensity deadband. Callers may seed it from a session
    // calibration; otherwise the first still window teaches it.
    float quietEnmo() const { return quiet_enmo_; }
    void setQuietEnmo(float enmo_g);

    // Last accepted rep, for logging and for the quality slice.
    float lastRepAmplitudeG() const { return last_rep_amp_g_; }
    float lastRepPeriodS() const { return last_rep_period_s_; }

private:
    enum class RepState : uint8_t { Idle, Trough, Peak };

    struct RepTracker {
        RepState state = RepState::Idle;
        uint32_t start_ms = 0;
        float min_g = 0.0f;
        float max_g = 0.0f;
        uint8_t count = 0;
    };

    void closeWindow();
    bool decideWorn() const;
    void feedTracker(RepTracker& tracker, float m, float h, uint32_t now_ms, bool primary);

    uint32_t window_ms_ = kDefaultWindowMs;

    // Gravity low-pass state, one transposed-direct-form-II pair per axis. The
    // coefficients are compile-time constants in activity.cpp (0.08 Hz, fs 25).
    float g_z1_[3] = {};
    float g_z2_[3] = {};
    // Movement band-pass state (0.15-2.5 Hz) on the vertical channel.
    float mov_hp_z1_ = 0.0f;
    float mov_hp_z2_ = 0.0f;
    float mov_lp_z1_ = 0.0f;
    float mov_lp_z2_ = 0.0f;
    bool primed_ = false;

    uint32_t window_start_ms_ = 0;
    uint32_t window_samples_ = 0;
    float sum_enmo_ = 0.0f;
    uint32_t active_samples_ = 0;
    float max_gyro_dps_ = 0.0f;

    // Measured noise floor of the gravity-removed channel, tracked from quiet
    // samples only (see onSample).
    float lin_floor_ = 0.0f;
    uint32_t floor_samples_ = 0;
    bool floor_init_ = false;

    float quiet_enmo_ = 0.0f;  // 0 until a still window (or a seed) sets it
    bool hr_contact_ = false;
    bool hr_contact_known_ = false;

    // Rep detection (ACTIVITY_SCORING §5).
    RepGate gate_ = RepGate::Off;
    float band_min_s_ = 0.0f;
    float band_max_s_ = 0.0f;
    float env_abs_ = 0.0f;  // envelope of |m|, drives the hysteresis threshold
    bool env_init_ = false;
    RepTracker primary_{};
    RepTracker secondary_{};
    float last_rep_amp_g_ = 0.0f;
    float last_rep_period_s_ = 0.0f;

    ActivityWindow pending_{};
    bool have_pending_ = false;
};

}  // namespace band
