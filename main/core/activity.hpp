#pragma once

#include <cstdint>

namespace band {

// Per-window 6-axis IMU activity metrics for the `activity` frame fields
// (docs/ACTIVITY_SCORING.md, algorithm `q3`). Pure C++: no ESP-IDF, no
// FreeRTOS, no heap, so the full pipeline is host-tested in
// test/activity_test.cpp against both synthetic and real band recordings.
//
// Pipeline (`q3`):
//   1. 6-axis accel + gyro complementary gravity tracker (magnetometer-free,
//      with online 1g scale-bias tracking) separates true world-vertical linear
//      acceleration from arm tilt with zero 0.08 Hz rotation lag.
//   2. Dual orientation-free motion channels run in parallel:
//        - Rotational: 3D leaky-integrated gyro angle projected onto its
//          online dominant axis (degrees) + filtered angular rate (deg/s).
//        - Vertical: high-passed world-vertical velocity -> displacement (cm)
//          + bandpass vertical acceleration (g) for jerk/smoothness.
//      Lower-body exercises use Vertical; upper-body / generic / mobility
//      exercises auto-select whichever channel carries the stronger movement
//      so curls, front raises, arm rainbows, rows, and shoulder presses all
//      work regardless of strap rotation or forearm vs. bicep placement.
//   3. Excursion-and-return turnaround rep detector with end-of-set pause
//      completion counts the final rep immediately and rejects casual fidgets.
//   4. Speed-independent ROM (degrees or cm), robust MAD consistency (resists
//      Rep-1 stance-setup outliers), rate-domain smoothness, and posture-locked
//      Hold timing + stability quality for planks, wall sits, and stretches.

// One IMU sample, in the units the BNO055 reports: acceleration in m/s^2
// (~1 mg resolution) and angular rate in deg/s.
struct ActivitySample {
    float accel_m_s2[3] = {};
    float gyro_dps[3] = {};
    uint32_t timestamp_ms = 0;
    bool valid = false;
};

// Which repetition band an assignment falls into.
enum class RepGate : uint8_t {
    Off = 0,       // no assignment, or a non-repetition block: never count
    LowerBody = 1, // squat, sit-to-stand, step: 1.2-6.0 s (vertical channel)
    UpperBody = 2, // push, pull (curl, row, press, fly): 0.7-6.0 s (auto)
    Generic = 3,   // hinge, core, mobility, or unrecognised: 0.7-8.0 s (auto)
};

// Picks the band from the assignment (ACTIVITY_SCORING §5.3). In order:
//   1. No exercise: Off.
//   2. `tracking` set: "reps" counts (on the category's band, else the name's);
//      "hold", "timed", "none" or any unknown mode never counts.
//   3. A clinic category decides: squat_lunge -> LowerBody, push/pull ->
//      UpperBody, hinge/core/mobility -> Generic, carry/stretch -> Off.
//   4. No clinic category (missing, or older values like `strength`): the
//      pre-category rule guesses from words in the exercise name.
// Any argument may be null.
RepGate repGateFor(const char *exercise, const char *category, const char *tracking = nullptr);

// Time-based measurement for exercises that are not counted in reps
// (ACTIVITY_SCORING §5.5). Hold counts worn seconds holding a locked posture
// (plank, wall sit, stretch); Timed counts seconds spent moving (carry).
enum class TimedMode : uint8_t {
    None = 0,
    Hold = 1,
    Timed = 2,
};

// `tracking` wins when set: "hold" -> Hold, "timed" -> Timed, anything else
// -> None. Unset, the category decides: stretch -> Hold, carry -> Timed,
// everything else -> None. Any argument may be null.
TimedMode timedModeFor(const char *exercise, const char *category, const char *tracking = nullptr);

// Which physical channel measured a rep baseline (so degrees and cm are never
// compared against each other).
enum class MotionChannel : uint8_t {
    Auto = 0,
    Rotational = 1,  // degrees (3D gyro principal angle)
    Vertical = 2,    // centimeters (6-axis world-vertical displacement)
};

// Movement quality for the assigned exercise (ACTIVITY_SCORING §6). All three
// are 0..1, higher is better, and all three are always produced together — the
// protocol carries the object or nothing, never a partial score.
struct QualityScores {
    float consistency = 0.0f;
    float rom = 0.0f;
    float smoothness = 0.0f;
};

// The participant's own good reps for this exercise (§7). `amp` is in degrees
// when `channel == Rotational` and centimeters when `channel == Vertical`.
struct QualityBaseline {
    float amp = 0.0f;
    float curvature = 0.0f;
    MotionChannel channel = MotionChannel::Auto;
    bool valid = false;
};

// A closed window. `worn == false` is the only field that suppresses the others:
// when the band is off, the caller omits intensity, reps and quality entirely.
struct ActivityWindow {
    bool worn = true;
    float enmo_g = 0.0f;           // mean ENMO over the window
    float intensity = 0.0f;        // 0..1, (ENMO - quiet) / span
    float active_fraction = 0.0f;  // share of samples with |lin| above the floor
    uint8_t reps = 0;              // completed reps that passed the period gate
    bool reps_consistent = true;   // primary & stricter counters agreed
    bool has_quality = false;
    QualityScores quality;
    bool has_timed = false;
    float timed_s = 0.0f;
};

class ActivityAggregator {
public:
    static constexpr uint32_t kDefaultWindowMs = 5000;

    explicit ActivityAggregator(uint32_t window_ms = kDefaultWindowMs) : window_ms_(window_ms) {}

    // Drop all window and filter state (boot, strap re-fit). The learned noise
    // floor, quiet ENMO baseline, HR-contact state, and set totals survive.
    void reset(uint32_t now_ms);

    // Set the active assignment. Changing assignment restarts rep/hold tracking
    // and clears per-exercise quality/baseline state.
    void setAssignment(const char *exercise, const char *category,
                       const char *tracking = nullptr);
    RepGate repGate() const { return gate_; }
    TimedMode timedMode() const { return timed_; }
    MotionChannel activeChannel() const { return active_chan_; }

    // Running totals since the last setAssignment(), for the band's Home reps
    // page.
    uint16_t totalReps() const { return total_reps_; }
    float totalTimedS() const { return total_timed_s_; }

    // Feed one ~25 Hz IMU sample. `valid == false` is ignored.
    void onSample(const ActivitySample& sample);

    // HR contact at the time the window closes (used only when the band is
    // completely still to tell a resting participant from a band on a table).
    void setHrContact(bool contact);

    // Close the open window on demand (called by the frame builder on its 5 s
    // tick). Returns false when coverage is too thin to publish.
    bool cut(uint32_t now_ms);

    // Copy the most recently closed window if not yet taken.
    bool takeWindow(ActivityWindow& out);

    // Quiet-baseline ENMO deadband for intensity scaling.
    float quietEnmo() const { return quiet_enmo_; }
    void setQuietEnmo(float enmo_g);

    // Last accepted rep (amp in degrees or cm depending on activeChannel()).
    float lastRepAmplitude() const { return last_rep_amp_; }
    float lastRepPeriodS() const { return last_rep_period_s_; }

    // Personal baseline for the current exercise.
    QualityBaseline baseline() const;
    void setBaseline(const QualityBaseline& baseline);

private:
    enum class TurnState : uint8_t { Idle, Outbound, Returning };

    static constexpr uint32_t kWavePoints = 40;
    static constexpr uint32_t kSegmentCapacity = 160;
    static constexpr uint32_t kRepRingCapacity = 6;

    struct RepRecord {
        float amp = 0.0f;         // deg (Rotational) or cm (Vertical)
        float period_s = 0.0f;
        float curvature = 0.0f;   // rate-channel normalized curvature
        uint32_t completed_ms = 0;
        float wave[kWavePoints] = {};
    };

    struct ChannelTracker {
        // Primary turnaround detector (captures segment for quality).
        TurnState state = TurnState::Idle;
        int8_t pol = 0;
        float base = 0.0f;
        uint32_t base_t = 0;
        uint32_t start_t = 0;
        float mid_val = 0.0f;
        float ret_val = 0.0f;
        uint32_t ret_t = 0;
        uint32_t stall_t = 0;
        float run_amp = 0.0f;
        bool inited = false;
        uint8_t window_count = 0;

        // Stricter secondary counter (1.6x min_amp) for confidence gate.
        TurnState sec_state = TurnState::Idle;
        int8_t sec_pol = 0;
        float sec_base = 0.0f;
        uint32_t sec_base_t = 0;
        uint32_t sec_start_t = 0;
        float sec_mid_val = 0.0f;
        float sec_ret_val = 0.0f;
        uint32_t sec_ret_t = 0;
        uint32_t sec_stall_t = 0;
        float sec_run_amp = 0.0f;
        bool sec_inited = false;
        uint8_t sec_window_count = 0;

        // Active rep segment (position + rate) and rolling rep history.
        float seg_pos[kSegmentCapacity] = {};
        float seg_rate[kSegmentCapacity] = {};
        uint32_t seg_len = 0;
        RepRecord reps[kRepRingCapacity] = {};
        uint32_t rep_fill = 0;

        // Per-channel baseline & calibration.
        QualityBaseline baseline{};
        uint8_t calib_count = 0;
        float calib_amp[3] = {};
        float calib_curv[3] = {};
        bool outlier_checked = false;
    };

    bool closeWindow(uint32_t now_ms);
    bool decideWorn() const;
    void resetChannel(ChannelTracker& ch, bool keep_baseline);
    void feedChannel(ChannelTracker& ch, float pos, float rate, float min_amp,
                     uint32_t now_ms, MotionChannel tag);
    void feedSecondary(ChannelTracker& ch, float pos, float min_amp, uint32_t now_ms);
    void finishRep(ChannelTracker& ch, uint32_t end_t, bool to_outbound,
                   float pos, float rate, float min_amp, MotionChannel tag);
    void computeRepQuality(ChannelTracker& ch, ActivityWindow& window, uint32_t now_ms);
    void computeHoldQuality(ActivityWindow& window) const;
    void updateBaseline(QualityBaseline& b, float amp_med, float curv_med);

    uint32_t window_ms_ = kDefaultWindowMs;

    // 6-axis accel + gyro complementary gravity state.
    float gb_[3] = {0.0f, 0.0f, 1.0f};
    float g_mag_ = 1.0f;
    uint32_t last_sample_ms_ = 0;
    bool primed_ = false;

    // Vertical acceleration bandpass (0.15-2.5 Hz) and velocity/displacement.
    float mov_hp_z1_ = 0.0f;
    float mov_hp_z2_ = 0.0f;
    float mov_lp_z1_ = 0.0f;
    float mov_lp_z2_ = 0.0f;
    float vel_v_ = 0.0f;
    float vel_dc_ = 0.0f;
    float disp_v_ = 0.0f;

    // 3D gyro leaky integration + online PCA for orientation-free angle (deg).
    float theta_[3] = {};
    float theta_lp_[3] = {};
    float gyro_lp_z1_ = 0.0f;
    float gyro_lp_z2_ = 0.0f;
    float cov_g_[3][3] = {};
    float u_g_[3] = {0.57735f, 0.57735f, 0.57735f};

    // Envelopes for automatic Rotational vs Vertical channel selection.
    float env_rot_ = 0.0f;
    float env_vert_ = 0.0f;
    MotionChannel active_chan_ = MotionChannel::Rotational;

    // Open-window volume & worn accumulators.
    uint32_t window_start_ms_ = 0;
    uint32_t window_samples_ = 0;
    float sum_enmo_ = 0.0f;
    uint32_t active_samples_ = 0;
    float max_gyro_dps_ = 0.0f;

    // Adaptive quiet-floor for active_fraction / carry.
    float lin_floor_ = 0.0f;
    uint32_t floor_samples_ = 0;
    bool floor_init_ = false;
    float quiet_enmo_ = 0.0f;
    bool hr_contact_ = false;
    bool hr_contact_known_ = false;

    // Assignment & period gate.
    RepGate gate_ = RepGate::Off;
    float band_min_s_ = 0.0f;
    float band_max_s_ = 0.0f;
    TimedMode timed_ = TimedMode::None;
    uint32_t timed_samples_ = 0;

    // Posture-locked Hold state & window stability accumulators.
    bool hold_locked_ = false;
    float hold_ref_[3] = {0.0f, 0.0f, 1.0f};
    float hold_still_s_ = 0.0f;
    uint32_t hold_still_samples_ = 0;
    uint32_t hold_win_samples_ = 0;
    float hold_tilt_sum_ = 0.0f;
    float hold_tilt_max_ = 0.0f;
    float hold_gyro_sum_ = 0.0f;

    // Dual rep channels (Rotational in deg, Vertical in cm).
    ChannelTracker rot_ch_{};
    ChannelTracker vert_ch_{};
    float last_rep_amp_ = 0.0f;
    float last_rep_period_s_ = 0.0f;

    // Running totals since last setAssignment().
    uint16_t total_reps_ = 0;
    float total_timed_s_ = 0.0f;

    ActivityWindow pending_{};
    bool have_pending_ = false;
};

}  // namespace band
