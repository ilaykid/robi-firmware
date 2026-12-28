#ifndef ROBI_MOTION_H_
#define ROBI_MOTION_H_

#include <algorithm>
#include <array>
#include <atomic>
#include <cctype>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <mutex>
#include <string>

#ifdef ESP_PLATFORM
#include <driver/gpio.h>
#include <driver/i2c_master.h>
#include <esp_heap_caps.h>
#include <esp_log.h>
#include <esp_timer.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <nvs.h>
#include <nvs_flash.h>
#endif

namespace robi {

enum class MotionAction : uint8_t {
    kStop = 0,
    kWaveRight,
    kWaveLeft,
    kWaveBoth,
    kRaiseRightArm,
    kRaiseLeftArm,
    kRaiseBothArms,
    kLowerArms,
    kDance,
    kCheer,
    kMoveForward,
    kMoveBackward,
    kTurnLeft,
    kTurnRight,
    kSpinAround,
    kWiggle,
    kDizzyFlutter,
};

struct MotionCalib {
    int arm_left_center_us = 1500;
    int arm_right_center_us = 1500;
    int wheel_left_stop_us = 1500;
    int wheel_right_stop_us = 1500;
    int wheel_dir_sign = 1;   // +1 normal, -1 inverted
    int arm_dir_sign = 1;     // +1 normal, -1 inverted
    bool cliff_guard = true;  // TCRT5000 GPIO18 forward cliff protection
    bool auto_gestures = true;
};

struct MotionPwmFrame {
    // 0 means PCA9685 FULL_OFF (zero idle current / zero servo hum)
    uint16_t ch_us[4] = {0, 0, 0, 0};
    bool active = false;
    bool cliff_emergency_triggered = false;
    bool cliff_blocked_start = false;
};

inline std::string NormalizeActionKey(const std::string& raw) {
    std::string out;
    out.reserve(raw.size());
    for (unsigned char c : raw) {
        if (c == '-' || c == ' ') {
            out.push_back('_');
        } else if (std::isalnum(c) || c == '_') {
            out.push_back(static_cast<char>(std::tolower(c)));
        }
    }
    return out;
}

inline bool ParseMotionAction(const std::string& raw, MotionAction& out) {
    const std::string k = NormalizeActionKey(raw);
    if (k.empty()) return false;
    if (k == "stop" || k == "halt" || k == "freeze") {
        out = MotionAction::kStop;
        return true;
    }
    if (k == "wave_right" || k == "right_wave" || k == "move_right_arm" || k == "right_arm") {
        out = MotionAction::kWaveRight;
        return true;
    }
    if (k == "wave_left" || k == "left_wave" || k == "move_left_arm" || k == "left_arm") {
        out = MotionAction::kWaveLeft;
        return true;
    }
    if (k == "wave_both" || k == "wave" || k == "hello" || k == "goodbye" || k == "move_arms") {
        out = MotionAction::kWaveBoth;
        return true;
    }
    if (k == "raise_right_arm" || k == "lift_right_arm" || k == "right_arm_up") {
        out = MotionAction::kRaiseRightArm;
        return true;
    }
    if (k == "raise_left_arm" || k == "lift_left_arm" || k == "left_arm_up") {
        out = MotionAction::kRaiseLeftArm;
        return true;
    }
    if (k == "raise_both_arms" || k == "raise_arms" || k == "hands_up" || k == "arms_up") {
        out = MotionAction::kRaiseBothArms;
        return true;
    }
    if (k == "lower_arms" || k == "arms_down" || k == "hands_down" || k == "rest_arms") {
        out = MotionAction::kLowerArms;
        return true;
    }
    if (k == "dance" || k == "party") {
        out = MotionAction::kDance;
        return true;
    }
    if (k == "cheer" || k == "celebrate" || k == "victory" || k == "excited" || k == "happy") {
        out = MotionAction::kCheer;
        return true;
    }
    if (k == "move_forward" || k == "forward" || k == "come_here" || k == "advance" || k == "ahead") {
        out = MotionAction::kMoveForward;
        return true;
    }
    if (k == "move_backward" || k == "backward" || k == "back" || k == "reverse" || k == "retreat") {
        out = MotionAction::kMoveBackward;
        return true;
    }
    if (k == "turn_left" || k == "left" || k == "rotate_left" || k == "spin_left") {
        out = MotionAction::kTurnLeft;
        return true;
    }
    if (k == "turn_right" || k == "right" || k == "rotate_right" || k == "spin_right") {
        out = MotionAction::kTurnRight;
        return true;
    }
    if (k == "spin_around" || k == "spin" || k == "turn_around" || k == "circle") {
        out = MotionAction::kSpinAround;
        return true;
    }
    if (k == "wiggle" || k == "shimmy" || k == "shake" || k == "shake_no") {
        out = MotionAction::kWiggle;
        return true;
    }
    if (k == "dizzy" || k == "dizzy_flutter") {
        out = MotionAction::kDizzyFlutter;
        return true;
    }
    return false;
}

inline const char* MotionActionName(MotionAction a) {
    switch (a) {
        case MotionAction::kStop: return "stop";
        case MotionAction::kWaveRight: return "wave_right";
        case MotionAction::kWaveLeft: return "wave_left";
        case MotionAction::kWaveBoth: return "wave_both";
        case MotionAction::kRaiseRightArm: return "raise_right_arm";
        case MotionAction::kRaiseLeftArm: return "raise_left_arm";
        case MotionAction::kRaiseBothArms: return "raise_both_arms";
        case MotionAction::kLowerArms: return "lower_arms";
        case MotionAction::kDance: return "dance";
        case MotionAction::kCheer: return "cheer";
        case MotionAction::kMoveForward: return "move_forward";
        case MotionAction::kMoveBackward: return "move_backward";
        case MotionAction::kTurnLeft: return "turn_left";
        case MotionAction::kTurnRight: return "turn_right";
        case MotionAction::kSpinAround: return "spin_around";
        case MotionAction::kWiggle: return "wiggle";
        case MotionAction::kDizzyFlutter: return "dizzy_flutter";
    }
    return "idle";
}

// Deterministic bilingual (Hebrew + English) spoken-command intent matcher used as a zero-miss
// on-device safety net whenever the Live audio model replies verbally without emitting toolCall.
inline bool MatchDirectVoiceMotionIntent(const std::string& raw, MotionAction& out) {
    if (raw.empty() || raw.size() > 190 || raw[0] == '[') {
        return false;
    }
    std::string s;
    s.reserve(raw.size() + 2);
    s.push_back(' ');
    for (unsigned char c : raw) {
        if (c >= 'A' && c <= 'Z') {
            s.push_back(static_cast<char>(c + ('a' - 'A')));
        } else if (c == ',' || c == '.' || c == '!' || c == '?' || c == ':' || c == ';' ||
                   c == '"' || c == '\'' || c == '-' || c == '\n' || c == '\r' || c == '\t') {
            s.push_back(' ');
        } else {
            s.push_back(static_cast<char>(c));
        }
    }
    s.push_back(' ');

    auto has = [&](const char* sub) -> bool { return s.find(sub) != std::string::npos; };

    // 1. Stop / Freeze commands (override everything, including negations)
    if (has(" עצור ") || has(" תעצור ") || has(" תפסיק לזוז ") || has(" תפסיק לרקוד ") ||
        has(" עמוד במקום ") || has(" stop moving ") || has(" stop dancing ") || has(" freeze ")) {
        out = MotionAction::kStop;
        return true;
    }

    // 2. Respect explicit negative commands ("don't move!")
    if (has("אל תזוז") || has("אל תזיז") || has("אל תרקוד") || has("לא לזוז") ||
        has("בלי לזוז") || has("don t move") || has("dont move") || has("do not move")) {
        return false;
    }

    const bool move_verb = has("תזיז") || has("להזיז") || has("הזז") || has("מזיז") ||
                           has("תנופף") || has("לנופף") || has("נופף") || has("תנפנף") ||
                           has("לנפנף") || has("תניף") || has("שלום") ||
                           has("move ") || has("wave ");
    const bool raise_verb = has("תרים") || has("להרים") || has("הרם") || has("למעלה") ||
                            has("raise ") || has("lift ");
    const bool lower_verb = has("תוריד") || has("להוריד") || has("הורד") || has("למטה") ||
                            has("lower ") || has("put down");

    // 3. Specific Right Arm vs Left Arm
    if (has("יד ימין") || has("היד הימנית") || has("ביד ימין") ||
        has("right arm") || has("right hand")) {
        if (raise_verb) {
            out = MotionAction::kRaiseRightArm;
            return true;
        }
        if (move_verb || lower_verb || raw.size() <= 34) {
            out = MotionAction::kWaveRight;
            return true;
        }
    }
    if (has("יד שמאל") || has("היד השמאלית") || has("ביד שמאל") ||
        has("left arm") || has("left hand")) {
        if (raise_verb) {
            out = MotionAction::kRaiseLeftArm;
            return true;
        }
        if (move_verb || lower_verb || raw.size() <= 34) {
            out = MotionAction::kWaveLeft;
            return true;
        }
    }

    // 4. Both Arms (up / down / wave)
    if (has("ידיים") || has("הידיים") || has("arms") || has("hands")) {
        if (raise_verb || has("hands up") || has("arms up")) {
            out = MotionAction::kRaiseBothArms;
            return true;
        }
        if (lower_verb || has("hands down") || has("arms down")) {
            out = MotionAction::kLowerArms;
            return true;
        }
        if (move_verb) {
            out = MotionAction::kWaveBoth;
            return true;
        }
    }
    if (has("תנופף") || has("לנופף") || has("נופף") || has("תנפנף") || has("לנפנף") ||
        has("תעשה שלום") || has("wave hello") || has("wave to")) {
        out = MotionAction::kWaveBoth;
        return true;
    }

    // 5. Dance & Cheer
    if (has("תרקוד") || has("לרקוד") || has("נרקוד") || has("תעשה ריקוד") || has("ריקוד") ||
        has(" dance ")) {
        out = MotionAction::kDance;
        return true;
    }
    if (has("תחגוג") || has("תריע") || has("תעשה יש")) {
        out = MotionAction::kCheer;
        return true;
    }

    // 6. Turns, Spins, Forward, Backward & General "Move!"
    if (has("שמאלה") && (has("פנה") || has("תפנה") || has("לפנות") || has("תסתובב") ||
                         has("זוז") || has("תזוז") || has("סע") || raw.size() <= 28)) {
        out = MotionAction::kTurnLeft;
        return true;
    }
    if (has("ימינה") && (has("פנה") || has("תפנה") || has("לפנות") || has("תסתובב") ||
                         has("זוז") || has("תזוז") || has("סע") || raw.size() <= 28)) {
        out = MotionAction::kTurnRight;
        return true;
    }
    if (has("turn left")) {
        out = MotionAction::kTurnLeft;
        return true;
    }
    if (has("turn right")) {
        out = MotionAction::kTurnRight;
        return true;
    }
    if (has("תעשה סיבוב") || has("סיבוב שלם") || has("סיבוב במקום") ||
        has("תסתובב") || has("להסתובב") || has("spin around") || has("do a spin")) {
        out = MotionAction::kSpinAround;
        return true;
    }
    if (has("סע קדימה") || has("לנסוע קדימה") || has("זוז קדימה") || has("תזוז קדימה") ||
        has("תתקדם") || has("להתקדם") || has("בוא אליי") || has("בוא אלי ") ||
        has("בוא לפה") || has("בוא הנה") || has("move forward") || has("go forward") ||
        has("come here")) {
        out = MotionAction::kMoveForward;
        return true;
    }
    if (has("סע אחורה") || has("לנסוע אחורה") || has("זוז אחורה") || has("תזוז אחורה") ||
        has("לך אחורה") || has("תתרחק") || has("רברס") ||
        has("move backward") || has("go backward") || has("back up") || has("go back")) {
        out = MotionAction::kMoveBackward;
        return true;
    }
    if (has("תתנענע") || has("להתנענע") || has("תנענע") || has("תזוז") || has("זוז קצת") ||
        has("לזוז") || has(" wiggle ")) {
        out = MotionAction::kWiggle;
        return true;
    }
    return false;
}

// Pure, deterministic 4-channel servo choreography & cliff-safety engine
// (host-testable with ASan+UBSan, zero RTOS dependencies).
// Channel map on PCA9685 (0x40):
//   Ch 0: Left Wheel  (Feetech FS90R 360 continuous)
//   Ch 1: Right Wheel (Feetech FS90R 360 continuous, mirror-mounted 180 deg)
//   Ch 2: Left Arm    (PES GH-S37D positional micro-servo)
//   Ch 3: Right Arm   (PES GH-S37D positional micro-servo, mirror-mounted 180 deg)
class MotionSequencer {
public:
    static constexpr int kChWheelLeft = 0;
    static constexpr int kChWheelRight = 1;
    static constexpr int kChArmLeft = 2;
    static constexpr int kChArmRight = 3;
    static constexpr int16_t kArmKeep = 9999;

    struct Keyframe {
        int duration_ms = 0;
        int8_t wheel_l_pct = 0;   // -100..+100 (+ = robot forward)
        int8_t wheel_r_pct = 0;   // -100..+100 (+ = robot forward)
        int16_t arm_l_deg = 0;    // -65..+65 deg relative to neutral, or kArmKeep
        int16_t arm_r_deg = 0;    // -65..+65 deg relative to neutral, or kArmKeep
        bool forward_cliff_sensitive = false;
    };

    void SetCalib(const MotionCalib& c) {
        calib_ = c;
        calib_.arm_left_center_us = std::clamp(calib_.arm_left_center_us, 1150, 1850);
        calib_.arm_right_center_us = std::clamp(calib_.arm_right_center_us, 1150, 1850);
        calib_.wheel_left_stop_us = std::clamp(calib_.wheel_left_stop_us, 1400, 1600);
        calib_.wheel_right_stop_us = std::clamp(calib_.wheel_right_stop_us, 1400, 1600);
        calib_.wheel_dir_sign = (calib_.wheel_dir_sign >= 0) ? 1 : -1;
        calib_.arm_dir_sign = (calib_.arm_dir_sign >= 0) ? 1 : -1;
    }

    const MotionCalib& calib() const { return calib_; }
    bool is_active() const { return step_idx_ < step_count_ || arm_hold_ms_ > 0; }
    MotionAction current_action() const { return (step_idx_ < step_count_) ? cur_action_ : MotionAction::kStop; }

    void StopImmediate() {
        step_count_ = 0;
        step_idx_ = 0;
        step_elapsed_ms_ = 0;
        arm_hold_ms_ = 0;
        arms_powered_ = false;
        cur_action_ = MotionAction::kStop;
    }

    // Starts a choreography action. Returns false ONLY if `kMoveForward` was immediately blocked
    // at start because `cliff_guard` is enabled and `cliff_now` is already true.
    bool StartAction(MotionAction action, int custom_duration_ms = 0, bool cliff_now = false) {
        step_count_ = 0;
        step_idx_ = 0;
        step_elapsed_ms_ = 0;
        pending_cliff_blocked_ = false;
        cur_action_ = action;

        if (action == MotionAction::kStop) {
            StopImmediate();
            return true;
        }

        const int dur = (custom_duration_ms > 0) ? std::clamp(custom_duration_ms, 220, 3000) : 0;

        switch (action) {
            case MotionAction::kWaveRight: {
                Push({300, 0, 0, 0, +58, false});
                for (int i = 0; i < 3; ++i) {
                    Push({320, 0, 0, 0, -34, false});
                    Push({320, 0, 0, 0, +58, false});
                }
                Push({320, 0, 0, 0, 0, false});
                break;
            }
            case MotionAction::kWaveLeft: {
                Push({300, 0, 0, +58, 0, false});
                for (int i = 0; i < 3; ++i) {
                    Push({320, 0, 0, -34, 0, false});
                    Push({320, 0, 0, +58, 0, false});
                }
                Push({320, 0, 0, 0, 0, false});
                break;
            }
            case MotionAction::kWaveBoth: {
                Push({300, 0, 0, +58, +58, false});
                for (int i = 0; i < 3; ++i) {
                    Push({300, 0, 0, -30, +58, false});
                    Push({300, 0, 0, +58, -30, false});
                }
                Push({320, 0, 0, 0, 0, false});
                break;
            }
            case MotionAction::kRaiseRightArm: {
                int hold = (dur > 0) ? dur : 1500;
                Push({hold, 0, 0, 0, +58, false});
                Push({280, 0, 0, 0, 0, false});
                break;
            }
            case MotionAction::kRaiseLeftArm: {
                int hold = (dur > 0) ? dur : 1500;
                Push({hold, 0, 0, +58, 0, false});
                Push({280, 0, 0, 0, 0, false});
                break;
            }
            case MotionAction::kRaiseBothArms: {
                int hold = (dur > 0) ? dur : 1500;
                Push({hold, 0, 0, +58, +58, false});
                Push({280, 0, 0, 0, 0, false});
                break;
            }
            case MotionAction::kLowerArms: {
                Push({300, 0, 0, 0, 0, false});
                break;
            }
            case MotionAction::kCheer: {
                Push({240, -55, +55, +60, +60, false});
                Push({240, +55, -55, +24, +24, false});
                Push({240, -55, +55, +60, +60, false});
                Push({240, +55, -55, +58, +58, false});
                Push({280, 0, 0, 0, 0, false});
                break;
            }
            case MotionAction::kDance: {
                // Rhythmic in-place Pixar dance (balanced left/right twists so net displacement == 0!)
                int loops = (dur >= 2400) ? 3 : 2;
                for (int i = 0; i < loops; ++i) {
                    Push({280, -65, +65, +58, -22, false});
                    Push({280, +65, -65, -22, +58, false});
                    Push({240, +65, -65, +58, -22, false});
                    Push({240, -65, +65, -22, +58, false});
                }
                Push({300, 0, 0, +58, +58, false});
                Push({280, 0, 0, 0, 0, false});
                break;
            }
            case MotionAction::kMoveForward: {
                if (calib_.cliff_guard && cliff_now) {
                    // Already seeing cliff / void / dark pad before starting: refuse forward drive,
                    // do a tiny cautious arm perk so user sees Robi reacted safely.
                    pending_cliff_blocked_ = true;
                    Push({260, 0, 0, +35, +35, false});
                    Push({240, 0, 0, 0, 0, false});
                    return false;
                }
                int run_ms = (dur > 0) ? std::min(dur, 2200) : 720;
                Push({run_ms, +65, +65, +22, +22, true});
                Push({220, 0, 0, 0, 0, false});
                break;
            }
            case MotionAction::kMoveBackward: {
                int run_ms = (dur > 0) ? std::min(dur, 2000) : 650;
                Push({run_ms, -62, -62, -18, -18, false});
                Push({220, 0, 0, 0, 0, false});
                break;
            }
            case MotionAction::kTurnLeft: {
                int turn_ms = (dur > 0) ? std::min(dur, 2400) : 480;
                Push({turn_ms, -65, +65, +36, 0, false});
                Push({220, 0, 0, 0, 0, false});
                break;
            }
            case MotionAction::kTurnRight: {
                int turn_ms = (dur > 0) ? std::min(dur, 2400) : 480;
                Push({turn_ms, +65, -65, 0, +36, false});
                Push({220, 0, 0, 0, 0, false});
                break;
            }
            case MotionAction::kSpinAround: {
                int spin_ms = (dur > 0) ? std::min(dur, 2600) : 1320;
                Push({spin_ms, +72, -72, +42, +42, false});
                Push({250, 0, 0, 0, 0, false});
                break;
            }
            case MotionAction::kWiggle: {
                for (int i = 0; i < 2; ++i) {
                    Push({170, -65, +65, +36, -20, false});
                    Push({170, +65, -65, -20, +36, false});
                }
                Push({220, 0, 0, 0, 0, false});
                break;
            }
            case MotionAction::kDizzyFlutter: {
                for (int i = 0; i < 3; ++i) {
                    Push({150, 0, 0, +48, -32, false});
                    Push({150, 0, 0, -32, +48, false});
                }
                Push({240, 0, 0, 0, 0, false});
                break;
            }
            case MotionAction::kStop:
                break;
        }
        return true;
    }

    // Subtle arm-only micro-gesture on strong emotions while speaking (never drives wheels!).
    bool StartEmotionMicroGesture(const char* emotion) {
        if (!calib_.auto_gestures || emotion == nullptr || is_active()) {
            return false;
        }
        step_count_ = 0;
        step_idx_ = 0;
        step_elapsed_ms_ = 0;
        if (std::strcmp(emotion, "laughing") == 0 || std::strcmp(emotion, "happy") == 0) {
            cur_action_ = MotionAction::kCheer;
            Push({190, 0, 0, +34, +34, false});
            Push({190, 0, 0, +12, +12, false});
            Push({190, 0, 0, +36, +36, false});
            Push({240, 0, 0, 0, 0, false});
            return true;
        }
        if (std::strcmp(emotion, "surprised") == 0 || std::strcmp(emotion, "shocked") == 0) {
            cur_action_ = MotionAction::kRaiseBothArms;
            Push({340, 0, 0, +48, +48, false});
            Push({260, 0, 0, 0, 0, false});
            return true;
        }
        if (std::strcmp(emotion, "winking") == 0 || std::strcmp(emotion, "cool") == 0) {
            cur_action_ = MotionAction::kWaveRight;
            Push({220, 0, 0, 0, +44, false});
            Push({200, 0, 0, 0, +18, false});
            Push({220, 0, 0, 0, +44, false});
            Push({240, 0, 0, 0, 0, false});
            return true;
        }
        if (std::strcmp(emotion, "loving") == 0) {
            cur_action_ = MotionAction::kWaveBoth;
            Push({360, 0, 0, +32, +32, false});
            Push({260, 0, 0, 0, 0, false});
            return true;
        }
        return false;
    }

    MotionPwmFrame Step(int dt_ms, bool cliff_detected, bool inhibit_wheels) {
        MotionPwmFrame out = {};
        if (dt_ms <= 0) dt_ms = 1;
        dt_ms = std::min(dt_ms, 200);

        if (pending_cliff_blocked_) {
            out.cliff_blocked_start = true;
            pending_cliff_blocked_ = false;
        }

        int8_t wl_pct = 0;
        int8_t wr_pct = 0;

        if (step_idx_ < step_count_) {
            // Check real-time forward cliff sensor emergency stop!
            if (calib_.cliff_guard && cliff_detected && steps_[step_idx_].forward_cliff_sensitive) {
                // Emergency reverse brake (150ms) + startled arms up, then stop!
                step_count_ = 0;
                step_idx_ = 0;
                step_elapsed_ms_ = 0;
                cur_action_ = MotionAction::kStop;
                Push({150, -68, -68, +52, +52, false});
                Push({260, 0, 0, 0, 0, false});
                out.cliff_emergency_triggered = true;
            }
        }

        if (step_idx_ < step_count_) {
            const Keyframe& kf = steps_[step_idx_];
            wl_pct = inhibit_wheels ? 0 : kf.wheel_l_pct;
            wr_pct = inhibit_wheels ? 0 : kf.wheel_r_pct;

            if (kf.arm_l_deg != kArmKeep) {
                target_arm_l_us_ = ArmDegToUs(true, kf.arm_l_deg);
            }
            if (kf.arm_r_deg != kArmKeep) {
                target_arm_r_us_ = ArmDegToUs(false, kf.arm_r_deg);
            }
            if (!arms_powered_) {
                cur_arm_l_us_ = ArmDegToUs(true, 0);
                cur_arm_r_us_ = ArmDegToUs(false, 0);
                arms_powered_ = true;
            }
            arm_hold_ms_ = 320;  // Keep arm servos energized briefly after reaching final rest pose

            step_elapsed_ms_ += dt_ms;
            if (step_elapsed_ms_ >= kf.duration_ms) {
                step_elapsed_ms_ -= kf.duration_ms;
                ++step_idx_;
                if (step_idx_ >= step_count_) {
                    cur_action_ = MotionAction::kStop;
                    target_arm_l_us_ = ArmDegToUs(true, 0);
                    target_arm_r_us_ = ArmDegToUs(false, 0);
                }
            }
        }

        out.ch_us[kChWheelLeft] = WheelPctToUs(true, wl_pct);
        out.ch_us[kChWheelRight] = WheelPctToUs(false, wr_pct);

        if (arms_powered_) {
            const int max_slew = std::max(14, (dt_ms * 1650) / 1000);  // ~1650 us/sec crisp smooth slew
            cur_arm_l_us_ = SlewToward(cur_arm_l_us_, target_arm_l_us_, max_slew);
            cur_arm_r_us_ = SlewToward(cur_arm_r_us_, target_arm_r_us_, max_slew);
            out.ch_us[kChArmLeft] = static_cast<uint16_t>(cur_arm_l_us_);
            out.ch_us[kChArmRight] = static_cast<uint16_t>(cur_arm_r_us_);

            if (step_idx_ >= step_count_ &&
                cur_arm_l_us_ == target_arm_l_us_ &&
                cur_arm_r_us_ == target_arm_r_us_) {
                arm_hold_ms_ = std::max(0, arm_hold_ms_ - dt_ms);
                if (arm_hold_ms_ == 0) {
                    arms_powered_ = false;
                    out.ch_us[kChArmLeft] = 0;
                    out.ch_us[kChArmRight] = 0;
                }
            }
        }

        out.active = (out.ch_us[0] != 0 || out.ch_us[1] != 0 ||
                      out.ch_us[2] != 0 || out.ch_us[3] != 0 ||
                      step_idx_ < step_count_);
        return out;
    }

private:
    static constexpr size_t kMaxSteps = 20;

    void Push(const Keyframe& kf) {
        if (step_count_ < kMaxSteps) {
            steps_[step_count_++] = kf;
        }
    }

    static int SlewToward(int cur, int tgt, int max_step) {
        if (cur < tgt) return std::min(tgt, cur + max_step);
        if (cur > tgt) return std::max(tgt, cur - max_step);
        return cur;
    }

    uint16_t WheelPctToUs(bool is_left, int8_t pct) const {
        if (pct == 0) return 0;  // PCA9685 FULL_OFF
        int clamped = std::clamp<int>(pct, -100, 100);
        int mag = std::abs(clamped);
        int delta_us = 75 + (mag * 145) / 100;  // 76..220 us smooth torque range outside FS90R deadband
        int signed_delta = (clamped > 0) ? delta_us : -delta_us;
        signed_delta *= calib_.wheel_dir_sign;
        // Left wheel (Ch 0): +delta = CCW = forward; Right wheel (Ch 1, mirror-mounted): -delta = CW = forward
        int center = is_left ? calib_.wheel_left_stop_us : calib_.wheel_right_stop_us;
        int us = is_left ? (center + signed_delta) : (center - signed_delta);
        return static_cast<uint16_t>(std::clamp(us, 1100, 1900));
    }

    int ArmDegToUs(bool is_left, int16_t deg) const {
        int clamped_deg = std::clamp<int>(deg, -65, 65);
        int delta_us = (clamped_deg * 55) / 10;  // 5.5 us/deg -> +-65 deg = +-357 us
        delta_us *= calib_.arm_dir_sign;
        // Mirror-mounted left/right GH-S37D shoulder servos: opposite PWM delta moves both arms together!
        int center = is_left ? calib_.arm_left_center_us : calib_.arm_right_center_us;
        int us = is_left ? (center - delta_us) : (center + delta_us);
        return std::clamp(us, 1080, 1920);
    }

    MotionCalib calib_ = {};
    std::array<Keyframe, kMaxSteps> steps_ = {};
    size_t step_count_ = 0;
    size_t step_idx_ = 0;
    int step_elapsed_ms_ = 0;
    MotionAction cur_action_ = MotionAction::kStop;

    bool arms_powered_ = false;
    bool pending_cliff_blocked_ = false;
    int cur_arm_l_us_ = 1500;
    int cur_arm_r_us_ = 1500;
    int target_arm_l_us_ = 1500;
    int target_arm_r_us_ = 1500;
    int arm_hold_ms_ = 0;
};

#ifdef ESP_PLATFORM

// Non-panicking PCA9685 (I2C_NUM_1: SDA=GPIO16, SCL=GPIO17, addr=0x40) + TCRT5000 (GPIO18)
// motion controller running on a PSRAM-backed low-priority task (<400 B internal SRAM).
class RobiMotionService {
public:
    static constexpr gpio_num_t kPinSda = GPIO_NUM_16;
    static constexpr gpio_num_t kPinScl = GPIO_NUM_17;
    static constexpr gpio_num_t kPinCliffDo = GPIO_NUM_18;
    static constexpr uint8_t kPca9685Addr = 0x40;

    enum class TriggerOutcome : uint8_t {
        kStarted = 0,
        kHardwareUnavailable,
        kBlockedByCliffSensor,
        kInvalidAction,
    };

    static RobiMotionService& GetInstance() {
        static RobiMotionService instance;
        return instance;
    }

    bool Initialize() {
#if defined(CONFIG_BOARD_TYPE_WAVESHARE_ESP32_S3_TOUCH_AMOLED_1_75C)
        return false;
#else
        if (initialized_.exchange(true, std::memory_order_acq_rel)) {
            return available_.load(std::memory_order_acquire);
        }

        LoadCalibFromNvs();

        // 1. Configure GPIO 18 (TCRT5000 DO) as digital input with internal weak pull-up
        gpio_config_t io_cfg = {};
        io_cfg.pin_bit_mask = (1ULL << static_cast<uint32_t>(kPinCliffDo));
        io_cfg.mode = GPIO_MODE_INPUT;
        io_cfg.pull_up_en = GPIO_PULLUP_ENABLE;
        io_cfg.pull_down_en = GPIO_PULLDOWN_DISABLE;
        io_cfg.intr_type = GPIO_INTR_DISABLE;
        gpio_config(&io_cfg);
        cliff_raw_.store(gpio_get_level(kPinCliffDo) != 0, std::memory_order_relaxed);

        // 2. Initialize dedicated external I2C master bus on I2C_NUM_1 (GPIO 16 / GPIO 17)
        i2c_master_bus_config_t bus_cfg = {};
        bus_cfg.i2c_port = I2C_NUM_1;
        bus_cfg.sda_io_num = kPinSda;
        bus_cfg.scl_io_num = kPinScl;
        bus_cfg.clk_source = I2C_CLK_SRC_DEFAULT;
        bus_cfg.glitch_ignore_cnt = 7;
        bus_cfg.flags.enable_internal_pullup = true;

        if (i2c_new_master_bus(&bus_cfg, &bus_) != ESP_OK || bus_ == nullptr) {
            ESP_LOGW("RobiMotion", "Failed to create external I2C_NUM_1 bus on GPIO16/17");
            return false;
        }

        std::lock_guard<std::mutex> lk(mutex_);
        return TryAttachPca9685Locked();
#endif
    }

    bool IsAvailable() const { return available_.load(std::memory_order_acquire); }
    bool IsCliffDetected() const { return cliff_debounced_.load(std::memory_order_relaxed); }
    bool IsMoving() const { return moving_.load(std::memory_order_relaxed); }

    std::string GetActiveActionName() const {
        std::lock_guard<std::mutex> lk(mutex_);
        return MotionActionName(seq_.current_action());
    }

    MotionCalib GetCalib() const {
        std::lock_guard<std::mutex> lk(mutex_);
        return seq_.calib();
    }

    void UpdateCalib(const MotionCalib& c, bool save_nvs = true) {
        {
            std::lock_guard<std::mutex> lk(mutex_);
            seq_.SetCalib(c);
        }
        if (save_nvs) {
            SaveCalibToNvs(c);
        }
    }

    void SetWheelsInhibited(bool inhibited) {
        wheels_inhibited_.store(inhibited, std::memory_order_relaxed);
    }

    void SetListeningQuietMode(bool mic_listening) {
        mic_listening_.store(mic_listening, std::memory_order_relaxed);
    }

    void StopAll() {
        std::lock_guard<std::mutex> lk(mutex_);
        seq_.StopImmediate();
    }

    TriggerOutcome TriggerByName(const std::string& action_name, int duration_ms = 0) {
        MotionAction act = MotionAction::kStop;
        if (!ParseMotionAction(action_name, act)) {
            return TriggerOutcome::kInvalidAction;
        }
        return TriggerAction(act, duration_ms);
    }

    TriggerOutcome TriggerAction(MotionAction action, int duration_ms = 0) {
        std::lock_guard<std::mutex> lk(mutex_);
        if (!available_.load(std::memory_order_acquire)) {
            if (!TryAttachPca9685Locked()) {
                return TriggerOutcome::kHardwareUnavailable;
            }
        }
        bool cliff_now = (gpio_get_level(kPinCliffDo) != 0);
        cliff_raw_.store(cliff_now, std::memory_order_relaxed);
        bool ok = seq_.StartAction(action, duration_ms, cliff_now);
        moving_.store(seq_.is_active(), std::memory_order_relaxed);
        return ok ? TriggerOutcome::kStarted : TriggerOutcome::kBlockedByCliffSensor;
    }

    // Subtle automatic arm gesture on strong emotion transitions while speaking (never while mic listening!)
    void NotifyEmotionWhileSpeaking(const char* emotion) {
        if (!available_.load(std::memory_order_acquire) ||
            mic_listening_.load(std::memory_order_relaxed) ||
            wheels_inhibited_.load(std::memory_order_relaxed) ||
            emotion == nullptr) {
            return;
        }
        int64_t now_us = esp_timer_get_time();
        if (now_us - last_auto_gesture_us_.load(std::memory_order_relaxed) < 9000000LL) {
            return;  // Minimum 9s cooldown so auto-gestures feel organic, never spammy
        }
        std::lock_guard<std::mutex> lk(mutex_);
        if (seq_.StartEmotionMicroGesture(emotion)) {
            last_auto_gesture_us_.store(now_us, std::memory_order_relaxed);
            moving_.store(true, std::memory_order_relaxed);
        }
    }

    bool ConsumeCliffEmergencyAlert() {
        return pending_cliff_alert_.exchange(false, std::memory_order_acq_rel);
    }

private:
    RobiMotionService() = default;

    bool TryAttachPca9685Locked() {
        if (available_.load(std::memory_order_relaxed)) return true;
        if (bus_ == nullptr) return false;
        if (i2c_master_probe(bus_, kPca9685Addr, 35) != ESP_OK) {
            return false;
        }
        if (dev_ == nullptr) {
            i2c_device_config_t dev_cfg = {};
            dev_cfg.dev_addr_length = I2C_ADDR_BIT_LEN_7;
            dev_cfg.device_address = kPca9685Addr;
            dev_cfg.scl_speed_hz = 100 * 1000;
            if (i2c_master_bus_add_device(bus_, &dev_cfg, &dev_) != ESP_OK || dev_ == nullptr) {
                dev_ = nullptr;
                return false;
            }
        }
        if (!ConfigurePca9685For50Hz()) {
            return false;
        }
        available_.store(true, std::memory_order_release);
        ESP_LOGI("RobiMotion", "PCA9685 @ 0x40 (GPIO16/17) + TCRT5000 (GPIO18=%d) active!",
                 cliff_raw_.load() ? 1 : 0);
        if (task_handle_ == nullptr) {
            if (task_stack_ == nullptr) {
                task_stack_ = static_cast<StackType_t*>(
                    heap_caps_malloc(3072, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
            }
            if (task_tcb_ == nullptr) {
                task_tcb_ = static_cast<StaticTask_t*>(
                    heap_caps_malloc(sizeof(StaticTask_t), MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT));
            }
            if (task_stack_ != nullptr && task_tcb_ != nullptr) {
                task_handle_ = xTaskCreateStatic(
                    [](void* arg) { static_cast<RobiMotionService*>(arg)->TaskLoop(); },
                    "robi_mot", 3072, this, 3, task_stack_, task_tcb_);
            } else {
                xTaskCreate(
                    [](void* arg) { static_cast<RobiMotionService*>(arg)->TaskLoop(); },
                    "robi_mot", 3072, this, 3, &task_handle_);
            }
        }
        return true;
    }

    bool WriteReg8(uint8_t reg, uint8_t val) {
        if (dev_ == nullptr) return false;
        uint8_t buf[2] = {reg, val};
        return i2c_master_transmit(dev_, buf, sizeof(buf), 25) == ESP_OK;
    }

    bool SetChannelPulseUs(int ch, uint16_t us) {
        if (dev_ == nullptr || ch < 0 || ch > 15) return false;
        const uint8_t reg_base = static_cast<uint8_t>(0x06 + 4 * ch);
        uint8_t buf[5] = {reg_base, 0x00, 0x00, 0x00, 0x10};  // default FULL_OFF
        if (us > 0) {
            uint32_t ticks = (static_cast<uint32_t>(us) * 4096u + 10000u) / 20000u;
            ticks = std::clamp<uint32_t>(ticks, 90u, 510u);
            buf[3] = static_cast<uint8_t>(ticks & 0xFFu);
            buf[4] = static_cast<uint8_t>((ticks >> 8) & 0x0Fu);
        }
        return i2c_master_transmit(dev_, buf, sizeof(buf), 25) == ESP_OK;
    }

    bool ConfigurePca9685For50Hz() {
        // Sleep -> PRESCALE = 121 (0x79 = 50.0 Hz) -> ALL_LED FULL_OFF -> Wake + Auto-Increment
        if (!WriteReg8(0x00, 0x10)) return false;
        if (!WriteReg8(0xFE, 0x79)) return false;
        if (!WriteReg8(0xFD, 0x10)) return false;
        if (!WriteReg8(0x00, 0x20)) return false;
        vTaskDelay(pdMS_TO_TICKS(2));
        if (!WriteReg8(0x00, 0xA0)) return false;
        pca_sleeping_ = false;
        return true;
    }

    void PutPca9685ToIdleSleep() {
        if (pca_sleeping_ || dev_ == nullptr) return;
        WriteReg8(0xFD, 0x10);  // ALL_LED_OFF_H = FULL_OFF
        WriteReg8(0x00, 0x10);  // MODE1 = SLEEP (oscillator off, zero idle power)
        pca_sleeping_ = true;
    }

    void WakePca9685IfSleeping() {
        if (!pca_sleeping_ || dev_ == nullptr) return;
        WriteReg8(0x00, 0x20);
        vTaskDelay(pdMS_TO_TICKS(2));
        WriteReg8(0x00, 0xA0);
        pca_sleeping_ = false;
    }

    void LoadCalibFromNvs() {
        nvs_handle_t h = 0;
        if (nvs_open("robi_mot", NVS_READONLY, &h) != ESP_OK) return;
        MotionCalib c = seq_.calib();
        int16_t v = 0;
        if (nvs_get_i16(h, "arm_l", &v) == ESP_OK) c.arm_left_center_us = v;
        if (nvs_get_i16(h, "arm_r", &v) == ESP_OK) c.arm_right_center_us = v;
        if (nvs_get_i16(h, "whl_l", &v) == ESP_OK) c.wheel_left_stop_us = v;
        if (nvs_get_i16(h, "whl_r", &v) == ESP_OK) c.wheel_right_stop_us = v;
        if (nvs_get_i16(h, "w_dir", &v) == ESP_OK) c.wheel_dir_sign = (v >= 0) ? 1 : -1;
        if (nvs_get_i16(h, "a_dir", &v) == ESP_OK) c.arm_dir_sign = (v >= 0) ? 1 : -1;
        uint8_t b = 1;
        if (nvs_get_u8(h, "cliff", &b) == ESP_OK) c.cliff_guard = (b != 0);
        if (nvs_get_u8(h, "autog", &b) == ESP_OK) c.auto_gestures = (b != 0);
        nvs_close(h);
        seq_.SetCalib(c);
    }

    static void SaveCalibToNvs(const MotionCalib& c) {
        nvs_handle_t h = 0;
        if (nvs_open("robi_mot", NVS_READWRITE, &h) != ESP_OK) return;
        nvs_set_i16(h, "arm_l", static_cast<int16_t>(c.arm_left_center_us));
        nvs_set_i16(h, "arm_r", static_cast<int16_t>(c.arm_right_center_us));
        nvs_set_i16(h, "whl_l", static_cast<int16_t>(c.wheel_left_stop_us));
        nvs_set_i16(h, "whl_r", static_cast<int16_t>(c.wheel_right_stop_us));
        nvs_set_i16(h, "w_dir", static_cast<int16_t>(c.wheel_dir_sign));
        nvs_set_i16(h, "a_dir", static_cast<int16_t>(c.arm_dir_sign));
        nvs_set_u8(h, "cliff", c.cliff_guard ? 1 : 0);
        nvs_set_u8(h, "autog", c.auto_gestures ? 1 : 0);
        nvs_commit(h);
        nvs_close(h);
    }

    void TaskLoop() {
        uint16_t last_ch_us[4] = {0xFFFF, 0xFFFF, 0xFFFF, 0xFFFF};
        int64_t last_us = esp_timer_get_time();
        int cliff_high_streak = 0;

        // Start silently in low-power PCA9685 sleep until first motion command
        PutPca9685ToIdleSleep();

        while (available_.load(std::memory_order_acquire)) {
            int64_t now_us = esp_timer_get_time();
            int dt_ms = static_cast<int>((now_us - last_us) / 1000LL);
            if (dt_ms <= 0) dt_ms = 35;
            last_us = now_us;

            // Sample & 2-tick debounce GPIO 18 (TCRT5000 DO: 1 = cliff/no-reflection, 0 = table)
            bool raw_cliff = (gpio_get_level(kPinCliffDo) != 0);
            cliff_raw_.store(raw_cliff, std::memory_order_relaxed);
            if (raw_cliff) {
                cliff_high_streak = std::min(10, cliff_high_streak + 1);
            } else {
                cliff_high_streak = 0;
            }
            bool debounced_cliff = (cliff_high_streak >= 2);
            cliff_debounced_.store(debounced_cliff, std::memory_order_relaxed);

            MotionPwmFrame frame;
            {
                std::lock_guard<std::mutex> lk(mutex_);
                frame = seq_.Step(dt_ms, debounced_cliff,
                                  wheels_inhibited_.load(std::memory_order_relaxed));
            }
            moving_.store(frame.active, std::memory_order_relaxed);

            if (frame.cliff_emergency_triggered) {
                pending_cliff_alert_.store(true, std::memory_order_release);
                ESP_LOGW("RobiMotion", "TCRT5000 cliff edge detected on GPIO18! Emergency reverse brake!");
            }

            if (frame.active) {
                WakePca9685IfSleeping();
                for (int ch = 0; ch < 4; ++ch) {
                    if (frame.ch_us[ch] != last_ch_us[ch]) {
                        if (SetChannelPulseUs(ch, frame.ch_us[ch])) {
                            last_ch_us[ch] = frame.ch_us[ch];
                        }
                    }
                }
            } else if (!pca_sleeping_) {
                for (int ch = 0; ch < 4; ++ch) {
                    if (last_ch_us[ch] != 0) {
                        SetChannelPulseUs(ch, 0);
                        last_ch_us[ch] = 0;
                    }
                }
                PutPca9685ToIdleSleep();
            }

            const uint32_t sleep_ms = frame.active ? 35u : 70u;
            vTaskDelay(pdMS_TO_TICKS(sleep_ms));
        }
        vTaskDelete(nullptr);
    }

    mutable std::mutex mutex_;
    MotionSequencer seq_;
    i2c_master_bus_handle_t bus_ = nullptr;
    i2c_master_dev_handle_t dev_ = nullptr;
    TaskHandle_t task_handle_ = nullptr;
    StackType_t* task_stack_ = nullptr;
    StaticTask_t* task_tcb_ = nullptr;
    bool pca_sleeping_ = false;

    std::atomic<bool> initialized_{false};
    std::atomic<bool> available_{false};
    std::atomic<bool> cliff_raw_{false};
    std::atomic<bool> cliff_debounced_{false};
    std::atomic<bool> moving_{false};
    std::atomic<bool> wheels_inhibited_{false};
    std::atomic<bool> mic_listening_{false};
    std::atomic<bool> pending_cliff_alert_{false};
    std::atomic<int64_t> last_auto_gesture_us_{0};
};

#endif  // ESP_PLATFORM

}  // namespace robi

#endif  // ROBI_MOTION_H_
