#ifndef ROBI_MOTION_H_
#define ROBI_MOTION_H_

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <mutex>
#include <string>
#include <vector>

#ifdef ESP_PLATFORM
#include <driver/gpio.h>
#include <driver/i2c_master.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#endif

struct RobiConfigData;

namespace robi {

inline constexpr uint16_t kPcaFullOff = 0x1000;
inline constexpr uint8_t kPca9685AddrDefault = 0x40;
inline constexpr uint8_t kPca9685AddrAlt = 0x41;

enum class MotionDriveDir : uint8_t {
    kStop = 0,
    kForward,
    kBackward,
    kTurnLeft,
    kTurnRight,
};

enum class MotionEmote : uint8_t {
    kNone = 0,
    kWave,
    kHappyDance,
    kCelebrate,
    kShrug,
    kWiggle,
    kArmsUp,
    kArmsDown,
};

struct MotionConfig {
    std::string mode = "auto";        // "auto" | "full" | "wheels" | "off"
    std::string cliff_mode = "auto";  // "auto" | "on" | "off"
    int speed_pct = 65;               // 25..100
    bool invert_left = false;
    bool invert_right = false;
    int left_trim_us = 0;             // -100..100
    int right_trim_us = 0;            // -100..100
};

struct MotionServoFrame {
    // Channels: 0=Left Wheel, 1=Right Wheel, 2=Left Arm, 3=Right Arm
    std::array<uint16_t, 4> ch_off_tick = {kPcaFullOff, kPcaFullOff, kPcaFullOff, kPcaFullOff};

    bool operator==(const MotionServoFrame& o) const { return ch_off_tick == o.ch_off_tick; }
    bool operator!=(const MotionServoFrame& o) const { return ch_off_tick != o.ch_off_tick; }
};

struct MotionSafetyInputs {
    bool cliff_pin_high = true;  // TCRT5000 DO on GPIO18: LOW=surface, HIGH=cliff or unplugged
    bool imu_available = false;
    bool imu_face_down = false;
    float ax = 0.0f;
    float ay = 0.0f;
    float az = 1.0f;
    float gz_dps = 0.0f;  // Yaw angular velocity (deg/s) for closed-loop degree turns
};

struct MotionStatus {
    bool hardware_detected = false;
    bool active = false;
    bool wheels_enabled = false;
    bool arms_enabled = false;
    bool busy = false;
    bool cliff_armed = false;
    bool cliff_triggered = false;
    uint8_t pca_addr = 0;
    std::string last_stop_reason;
};

inline uint16_t PulseUsToPca9685Tick(int pulse_us) {
    const int clamped = std::clamp(pulse_us, 500, 2500);
    const long tick = std::lround(static_cast<double>(clamped) * 4096.0 / 20000.0);
    return static_cast<uint16_t>(std::clamp<long>(tick, 1L, 4095L));
}

inline MotionEmote ParseEmoteName(const std::string& name) {
    if (name == "wave") return MotionEmote::kWave;
    if (name == "happy_dance" || name == "dance") return MotionEmote::kHappyDance;
    if (name == "celebrate") return MotionEmote::kCelebrate;
    if (name == "shrug") return MotionEmote::kShrug;
    if (name == "wiggle") return MotionEmote::kWiggle;
    if (name == "arms_up") return MotionEmote::kArmsUp;
    if (name == "arms_down") return MotionEmote::kArmsDown;
    return MotionEmote::kNone;
}

inline MotionDriveDir ParseDriveDirName(const std::string& name) {
    if (name == "forward") return MotionDriveDir::kForward;
    if (name == "backward" || name == "back") return MotionDriveDir::kBackward;
    if (name == "left" || name == "turn_left") return MotionDriveDir::kTurnLeft;
    if (name == "right" || name == "turn_right") return MotionDriveDir::kTurnRight;
    if (name == "stop") return MotionDriveDir::kStop;
    return MotionDriveDir::kStop;
}

// Pure, deterministic motion & safety state machine (host-testable with ASan+UBSan, zero RTOS deps).
class MotionEngine {
public:
    void Configure(const MotionConfig& cfg, bool hardware_detected) {
        cfg_.mode = (cfg.mode == "full" || cfg.mode == "wheels" || cfg.mode == "off")
                        ? cfg.mode
                        : "auto";
        cfg_.cliff_mode =
            (cfg.cliff_mode == "on" || cfg.cliff_mode == "off") ? cfg.cliff_mode : "auto";
        cfg_.speed_pct = std::clamp(cfg.speed_pct, 25, 100);
        cfg_.invert_left = cfg.invert_left;
        cfg_.invert_right = cfg.invert_right;
        cfg_.left_trim_us = std::clamp(cfg.left_trim_us, -100, 100);
        cfg_.right_trim_us = std::clamp(cfg.right_trim_us, -100, 100);
        hardware_detected_ = hardware_detected;

        if (!hardware_detected_ || cfg_.mode == "off") {
            active_ = false;
            wheels_enabled_ = false;
            arms_enabled_ = false;
            EmergencyStop("disabled");
        } else if (cfg_.mode == "wheels") {
            active_ = true;
            wheels_enabled_ = true;
            arms_enabled_ = false;
            ClearEmoteState();
        } else {
            active_ = true;
            wheels_enabled_ = true;
            arms_enabled_ = true;
        }

        if (cfg_.cliff_mode == "on") {
            cliff_armed_ = true;
        } else if (cfg_.cliff_mode == "off") {
            cliff_armed_ = false;
            cliff_triggered_ = false;
            cliff_high_ms_ = 0;
            cliff_low_ms_ = 0;
        }
    }

    void SetPcaAddress(uint8_t addr) { pca_addr_ = addr; }

    bool QueueDrive(MotionDriveDir dir, int duration_ms, int speed_pct = 0) {
        if (!active_ || !wheels_enabled_) return false;
        if (dir == MotionDriveDir::kStop) {
            EmergencyStop("user_stop");
            return true;
        }
        if (dir == MotionDriveDir::kForward && cliff_triggered_) {
            last_stop_reason_ = "cliff_edge";
            return false;
        }
        ClearEmoteState();
        retreat_ms_ = 0;
        turn_active_ = false;
        drive_dir_ = dir;
        drive_remaining_ms_ = std::clamp(duration_ms, 150, 2500);
        drive_speed_pct_ = (speed_pct > 0) ? std::clamp(speed_pct, 25, 100) : cfg_.speed_pct;
        last_stop_reason_.clear();
        return true;
    }

    bool QueueTurn(bool turn_right, int degrees, int speed_pct = 0) {
        if (!active_ || !wheels_enabled_) return false;
        const int deg = std::clamp(degrees, 15, 360);
        const int spd = (speed_pct > 0) ? std::clamp(speed_pct, 25, 100) : cfg_.speed_pct;
        ClearEmoteState();
        retreat_ms_ = 0;
        drive_dir_ = turn_right ? MotionDriveDir::kTurnRight : MotionDriveDir::kTurnLeft;
        drive_speed_pct_ = spd;
        turn_active_ = true;
        turn_target_deg_ = static_cast<float>(deg);
        turn_accum_deg_ = 0.0f;
        // Speed-adjusted open-loop backstop (~9ms/deg at 65% speed)
        const int scaled_ms = static_cast<int>(std::lround(deg * 9.0 * (65.0 / spd)));
        drive_remaining_ms_ = std::clamp(scaled_ms, 220, 2600);
        last_stop_reason_.clear();
        return true;
    }

    bool QueueEmote(MotionEmote emote) {
        if (!active_ || emote == MotionEmote::kNone) return false;
        if (!arms_enabled_ && !wheels_enabled_) return false;
        retreat_ms_ = 0;
        drive_dir_ = MotionDriveDir::kStop;
        drive_remaining_ms_ = 0;
        turn_active_ = false;
        emote_steps_.clear();
        emote_idx_ = 0;
        emote_step_elapsed_ms_ = 0;
        last_stop_reason_.clear();

        if (!arms_enabled_) {
            // Wheels-only graceful fallback for emotes
            if (emote == MotionEmote::kArmsUp || emote == MotionEmote::kArmsDown) {
                return false;
            }
            emote_steps_ = {
                {0.0f, 0.0f, MotionDriveDir::kTurnLeft, 45, 140},
                {0.0f, 0.0f, MotionDriveDir::kTurnRight, 45, 140},
                {0.0f, 0.0f, MotionDriveDir::kTurnLeft, 45, 120},
                {0.0f, 0.0f, MotionDriveDir::kStop, 0, 120},
            };
            emote_active_ = true;
            return true;
        }

        switch (emote) {
            case MotionEmote::kWave:
                emote_steps_ = {
                    {0.0f, 92.0f, MotionDriveDir::kStop, 0, 260},
                    {0.0f, 62.0f, MotionDriveDir::kStop, 0, 180},
                    {0.0f, 95.0f, MotionDriveDir::kStop, 0, 180},
                    {0.0f, 62.0f, MotionDriveDir::kStop, 0, 180},
                    {0.0f, 95.0f, MotionDriveDir::kStop, 0, 180},
                    {0.0f, 0.0f, MotionDriveDir::kStop, 0, 260},
                };
                break;
            case MotionEmote::kHappyDance:
                emote_steps_ = {
                    {85.0f, 20.0f, MotionDriveDir::kTurnLeft, 45, 220},
                    {20.0f, 85.0f, MotionDriveDir::kTurnRight, 45, 220},
                    {85.0f, 20.0f, MotionDriveDir::kTurnLeft, 45, 220},
                    {20.0f, 85.0f, MotionDriveDir::kTurnRight, 45, 220},
                    {0.0f, 0.0f, MotionDriveDir::kStop, 0, 240},
                };
                break;
            case MotionEmote::kCelebrate:
                emote_steps_ = {
                    {95.0f, 95.0f, MotionDriveDir::kTurnRight, 55, 240},
                    {75.0f, 75.0f, MotionDriveDir::kTurnLeft, 55, 240},
                    {98.0f, 98.0f, MotionDriveDir::kStop, 0, 260},
                    {0.0f, 0.0f, MotionDriveDir::kStop, 0, 260},
                };
                break;
            case MotionEmote::kShrug:
                emote_steps_ = {
                    {55.0f, 55.0f, MotionDriveDir::kStop, 0, 420},
                    {0.0f, 0.0f, MotionDriveDir::kStop, 0, 260},
                };
                break;
            case MotionEmote::kWiggle:
                emote_steps_ = {
                    {25.0f, 25.0f, MotionDriveDir::kTurnLeft, 45, 160},
                    {25.0f, 25.0f, MotionDriveDir::kTurnRight, 45, 160},
                    {25.0f, 25.0f, MotionDriveDir::kTurnLeft, 45, 160},
                    {0.0f, 0.0f, MotionDriveDir::kStop, 0, 200},
                };
                break;
            case MotionEmote::kArmsUp:
                emote_steps_ = {
                    {92.0f, 92.0f, MotionDriveDir::kStop, 0, 320},
                };
                break;
            case MotionEmote::kArmsDown:
                emote_steps_ = {
                    {0.0f, 0.0f, MotionDriveDir::kStop, 0, 320},
                };
                break;
            default:
                return false;
        }
        emote_active_ = true;
        return true;
    }

    void EmergencyStop(const char* reason = "user_stop") {
        drive_dir_ = MotionDriveDir::kStop;
        drive_remaining_ms_ = 0;
        turn_active_ = false;
        retreat_ms_ = 0;
        ClearEmoteState();
        arm_hold_remaining_ms_ = 0;
        if (reason != nullptr && reason[0] != '\0') {
            last_stop_reason_ = reason;
        }
    }

    MotionServoFrame Step(const MotionSafetyInputs& in, int dt_ms) {
        MotionServoFrame out;
        if (dt_ms <= 0) return out;
        dt_ms = std::clamp(dt_ms, 1, 200);

        UpdateCliffState(in.cliff_pin_high, dt_ms);

        if (!active_) {
            return out;
        }

        // Track resting upright gravity reference whenever wheels are idle and board is steady
        const float accel_mag = std::sqrt(in.ax * in.ax + in.ay * in.ay + in.az * in.az);
        const bool wheels_idle_now =
            (drive_dir_ == MotionDriveDir::kStop && retreat_ms_ == 0 && !emote_active_);
        if (in.imu_available && wheels_idle_now && !in.imu_face_down &&
            accel_mag >= 0.80f && accel_mag <= 1.22f && std::fabs(in.gz_dps) < 25.0f) {
            const float inv = 1.0f / accel_mag;
            if (!upright_seeded_) {
                up_x_ = in.ax * inv;
                up_y_ = in.ay * inv;
                up_z_ = in.az * inv;
                upright_seeded_ = true;
            } else {
                // Slow EMA so normal resting angle adapts gently
                up_x_ = up_x_ * 0.96f + (in.ax * inv) * 0.04f;
                up_y_ = up_y_ * 0.96f + (in.ay * inv) * 0.04f;
                up_z_ = up_z_ * 0.96f + (in.az * inv) * 0.04f;
                const float umag = std::sqrt(up_x_ * up_x_ + up_y_ * up_y_ + up_z_ * up_z_);
                if (umag > 0.1f) {
                    up_x_ /= umag;
                    up_y_ /= umag;
                    up_z_ /= umag;
                }
            }
        }

        // Determine requested wheel command for this tick
        MotionDriveDir req_dir = MotionDriveDir::kStop;
        int req_speed = 0;

        if (retreat_ms_ > 0) {
            retreat_ms_ = std::max(0, retreat_ms_ - dt_ms);
            req_dir = MotionDriveDir::kBackward;
            req_speed = 45;
        } else if (emote_active_ && emote_idx_ < emote_steps_.size()) {
            const auto& st = emote_steps_[emote_idx_];
            if (wheels_enabled_ && st.wheel_dir != MotionDriveDir::kStop) {
                req_dir = st.wheel_dir;
                req_speed = st.wheel_speed_pct;
            }
        } else if (drive_dir_ != MotionDriveDir::kStop && drive_remaining_ms_ > 0) {
            if (turn_active_ && in.imu_available && std::fabs(in.gz_dps) > 6.0f) {
                turn_accum_deg_ += std::fabs(in.gz_dps) * (static_cast<float>(dt_ms) / 1000.0f);
            }
            if (turn_active_ && turn_accum_deg_ >= turn_target_deg_) {
                drive_dir_ = MotionDriveDir::kStop;
                drive_remaining_ms_ = 0;
                turn_active_ = false;
                last_stop_reason_ = "completed";
            } else {
                req_dir = drive_dir_;
                req_speed = drive_speed_pct_;
                drive_remaining_ms_ = std::max(0, drive_remaining_ms_ - dt_ms);
                if (drive_remaining_ms_ == 0) {
                    drive_dir_ = MotionDriveDir::kStop;
                    turn_active_ = false;
                    last_stop_reason_ = "completed";
                }
            }
        }

        // Safety #1: TCRT5000 cliff edge check while driving forward
        if (req_dir == MotionDriveDir::kForward && cliff_triggered_) {
            drive_dir_ = MotionDriveDir::kStop;
            drive_remaining_ms_ = 0;
            turn_active_ = false;
            ClearEmoteState();
            retreat_ms_ = 140;
            req_dir = MotionDriveDir::kBackward;
            req_speed = 45;
            last_stop_reason_ = "cliff_edge";
        }

        // Safety #2: QMI8658 pickup / tip-over guard while wheels are moving
        if (req_dir != MotionDriveDir::kStop && in.imu_available) {
            bool abnormal_pose = in.imu_face_down;
            if (!abnormal_pose) {
                if (accel_mag < 0.55f || accel_mag > 1.75f) {
                    abnormal_pose = true;
                } else if (upright_seeded_ && accel_mag >= 0.70f && accel_mag <= 1.35f) {
                    const float up_dot = in.ax * up_x_ + in.ay * up_y_ + in.az * up_z_;
                    if (up_dot < 0.62f) {
                        abnormal_pose = true;
                    }
                }
            }
            if (abnormal_pose) {
                if (in.imu_face_down) {
                    tilt_hold_ms_ = 120;
                } else {
                    tilt_hold_ms_ += dt_ms;
                }
                if (tilt_hold_ms_ >= 120) {
                    EmergencyStop("picked_up");
                    req_dir = MotionDriveDir::kStop;
                    req_speed = 0;
                    tilt_hold_ms_ = 0;
                }
            } else {
                tilt_hold_ms_ = 0;
            }
        } else {
            tilt_hold_ms_ = 0;
        }

        // Compute wheel PWM ticks (0=Left, 1=Right; FULL_OFF when stopped for zero creep)
        if (wheels_enabled_ && req_dir != MotionDriveDir::kStop) {
            int l_sign = 0;
            int r_sign = 0;
            switch (req_dir) {
                case MotionDriveDir::kForward:
                    l_sign = 1;
                    r_sign = -1;  // Mirrored right servo spins opposite for forward motion
                    break;
                case MotionDriveDir::kBackward:
                    l_sign = -1;
                    r_sign = 1;
                    break;
                case MotionDriveDir::kTurnLeft:
                    l_sign = -1;
                    r_sign = -1;
                    break;
                case MotionDriveDir::kTurnRight:
                    l_sign = 1;
                    r_sign = 1;
                    break;
                default:
                    break;
            }
            if (cfg_.invert_left) l_sign = -l_sign;
            if (cfg_.invert_right) r_sign = -r_sign;
            const int delta_us = (std::clamp(req_speed, 25, 100) * 320) / 100;
            const int l_pulse = 1500 + l_sign * delta_us + cfg_.left_trim_us;
            const int r_pulse = 1500 + r_sign * delta_us + cfg_.right_trim_us;
            out.ch_off_tick[0] = PulseUsToPca9685Tick(l_pulse);
            out.ch_off_tick[1] = PulseUsToPca9685Tick(r_pulse);
        }

        // Compute arm PWM ticks (2=Left Arm, 3=Right Arm) with smooth slewing & idle detach
        if (arms_enabled_) {
            if (emote_active_ && emote_idx_ < emote_steps_.size()) {
                const auto& st = emote_steps_[emote_idx_];
                arm_target_l_ = std::clamp(st.left_arm_pct, 0.0f, 100.0f);
                arm_target_r_ = std::clamp(st.right_arm_pct, 0.0f, 100.0f);
                arm_hold_remaining_ms_ = 500;
                emote_step_elapsed_ms_ += dt_ms;
                if (emote_step_elapsed_ms_ >= st.duration_ms) {
                    emote_step_elapsed_ms_ = 0;
                    ++emote_idx_;
                    if (emote_idx_ >= emote_steps_.size()) {
                        emote_active_ = false;
                        last_stop_reason_ = "completed";
                    }
                }
            }

            if (emote_active_ || arm_hold_remaining_ms_ > 0) {
                if (!emote_active_) {
                    arm_hold_remaining_ms_ = std::max(0, arm_hold_remaining_ms_ - dt_ms);
                }
                const float max_step = 280.0f * (static_cast<float>(dt_ms) / 1000.0f);
                arm_cur_l_ = MoveToward(arm_cur_l_, arm_target_l_, max_step);
                arm_cur_r_ = MoveToward(arm_cur_r_, arm_target_r_, max_step);
                // Safe GH-S37D pulse window [1050..1950] us (well inside 950..2050 us)
                const int l_pulse = 1950 - static_cast<int>(std::lround(arm_cur_l_ * 9.0f));
                const int r_pulse = 1050 + static_cast<int>(std::lround(arm_cur_r_ * 9.0f));
                out.ch_off_tick[2] = PulseUsToPca9685Tick(l_pulse);
                out.ch_off_tick[3] = PulseUsToPca9685Tick(r_pulse);
            }
        }

        return out;
    }

    MotionStatus GetStatus() const {
        MotionStatus st;
        st.hardware_detected = hardware_detected_;
        st.active = active_;
        st.wheels_enabled = wheels_enabled_;
        st.arms_enabled = arms_enabled_;
        st.busy = (drive_dir_ != MotionDriveDir::kStop) || (retreat_ms_ > 0) || emote_active_;
        st.cliff_armed = cliff_armed_;
        st.cliff_triggered = cliff_triggered_;
        st.pca_addr = pca_addr_;
        st.last_stop_reason = last_stop_reason_;
        return st;
    }

private:
    struct EmoteStep {
        float left_arm_pct = 0.0f;
        float right_arm_pct = 0.0f;
        MotionDriveDir wheel_dir = MotionDriveDir::kStop;
        int wheel_speed_pct = 0;
        int duration_ms = 200;
    };

    static float MoveToward(float cur, float target, float max_delta) {
        if (cur < target) return std::min(cur + max_delta, target);
        if (cur > target) return std::max(cur - max_delta, target);
        return cur;
    }

    void ClearEmoteState() {
        emote_active_ = false;
        emote_steps_.clear();
        emote_idx_ = 0;
        emote_step_elapsed_ms_ = 0;
    }

    void UpdateCliffState(bool cliff_pin_high, int dt_ms) {
        if (cfg_.cliff_mode == "off") {
            cliff_armed_ = false;
            cliff_triggered_ = false;
            cliff_high_ms_ = 0;
            cliff_low_ms_ = 0;
            return;
        }
        if (cfg_.cliff_mode == "auto" && !cliff_armed_) {
            if (!cliff_pin_high) {
                cliff_low_ms_ += dt_ms;
                if (cliff_low_ms_ >= 100) {
                    cliff_armed_ = true;
                    cliff_low_ms_ = 0;
                    cliff_high_ms_ = 0;
                }
            } else {
                cliff_low_ms_ = 0;
            }
            return;
        }

        // Armed: debounce cliff transitions (40ms HIGH triggers, 80ms LOW clears)
        if (cliff_pin_high) {
            cliff_high_ms_ += dt_ms;
            cliff_low_ms_ = 0;
            if (cliff_high_ms_ >= 40) {
                cliff_triggered_ = true;
            }
        } else {
            cliff_low_ms_ += dt_ms;
            cliff_high_ms_ = 0;
            if (cliff_low_ms_ >= 80) {
                cliff_triggered_ = false;
            }
        }
    }

    MotionConfig cfg_;
    bool hardware_detected_ = false;
    bool active_ = false;
    bool wheels_enabled_ = false;
    bool arms_enabled_ = false;
    uint8_t pca_addr_ = 0;

    bool cliff_armed_ = false;
    bool cliff_triggered_ = false;
    int cliff_high_ms_ = 0;
    int cliff_low_ms_ = 0;

    MotionDriveDir drive_dir_ = MotionDriveDir::kStop;
    int drive_remaining_ms_ = 0;
    int drive_speed_pct_ = 65;
    bool turn_active_ = false;
    float turn_target_deg_ = 0.0f;
    float turn_accum_deg_ = 0.0f;
    int retreat_ms_ = 0;

    bool upright_seeded_ = false;
    float up_x_ = 0.0f;
    float up_y_ = 0.0f;
    float up_z_ = 1.0f;
    int tilt_hold_ms_ = 0;

    bool emote_active_ = false;
    std::vector<EmoteStep> emote_steps_;
    size_t emote_idx_ = 0;
    int emote_step_elapsed_ms_ = 0;
    float arm_cur_l_ = 0.0f;
    float arm_cur_r_ = 0.0f;
    float arm_target_l_ = 0.0f;
    float arm_target_r_ = 0.0f;
    int arm_hold_remaining_ms_ = 0;

    std::string last_stop_reason_;
};

#ifdef ESP_PLATFORM

// Optional PCA9685 + TCRT5000 motion service on Waveshare 8-pin header (GPIO16=SDA, GPIO17=SCL, GPIO18=Cliff).
// If no PCA9685 is connected at boot, releases the I2C bus immediately and spawns zero background tasks.
class RobiMotionService {
public:
    static constexpr gpio_num_t kSdaPin = GPIO_NUM_16;
    static constexpr gpio_num_t kSclPin = GPIO_NUM_17;
    static constexpr gpio_num_t kCliffPin = GPIO_NUM_18;

    static RobiMotionService& GetInstance() {
        static RobiMotionService instance;
        return instance;
    }

    bool Initialize();
    bool Reprobe();
    void ApplyConfig(const RobiConfigData& cfg);

    bool IsHardwareDetected() const;
    bool IsActive() const;
    bool HasWheels() const;
    bool HasArms() const;
    MotionStatus GetStatus() const;

    bool Drive(MotionDriveDir dir, int duration_ms, int speed_pct = 0);
    bool Turn(bool turn_right, int degrees, int speed_pct = 0);
    bool Emote(MotionEmote emote);
    void Stop(const char* reason = "user_stop");

private:
    RobiMotionService() = default;

    bool ProbeAndStartLocked();
    bool InitPca9685DeviceLocked();
    bool WritePcaRegLocked(uint8_t reg, uint8_t val);
    bool WriteServoChannelLocked(int ch, uint16_t off_tick);
    void ApplyFrameLocked(const MotionServoFrame& frame);
    void MotionTaskLoop();

    mutable std::mutex mutex_;
    MotionEngine engine_;
    MotionConfig pending_cfg_;
    bool has_pending_cfg_ = false;
    bool init_attempted_ = false;
    bool hardware_detected_ = false;
    MotionServoFrame last_frame_;

    i2c_master_bus_handle_t i2c_bus_ = nullptr;
    i2c_master_dev_handle_t pca_dev_ = nullptr;
    TaskHandle_t task_ = nullptr;
};

#endif  // ESP_PLATFORM

}  // namespace robi

#endif  // ROBI_MOTION_H_
