#include "robi_motion.h"
#include "robi_config.h"
#include "robi_imu.h"

#ifdef ESP_PLATFORM
#include <esp_log.h>
#include <esp_timer.h>
#include <rom/ets_sys.h>
#endif

#define TAG "RobiMotion"

namespace robi {

#ifdef ESP_PLATFORM

namespace {

constexpr uint8_t kRegMode1 = 0x00;
constexpr uint8_t kRegMode2 = 0x01;
constexpr uint8_t kRegLed0OnL = 0x06;
constexpr uint8_t kRegAllLedOffH = 0xFD;
constexpr uint8_t kRegPrescale = 0xFE;

}  // namespace

bool RobiMotionService::Initialize() {
    std::lock_guard<std::mutex> lk(mutex_);
    if (hardware_detected_) return true;
    if (init_attempted_) return false;
    init_attempted_ = true;
    return ProbeAndStartLocked();
}

bool RobiMotionService::Reprobe() {
    std::lock_guard<std::mutex> lk(mutex_);
    if (hardware_detected_) return true;
    init_attempted_ = true;
    return ProbeAndStartLocked();
}

void RobiMotionService::ApplyConfig(const RobiConfigData& cfg) {
    std::lock_guard<std::mutex> lk(mutex_);
    pending_cfg_.mode = cfg.motion_mode;
    pending_cfg_.cliff_mode = cfg.motion_cliff_mode;
    pending_cfg_.speed_pct = cfg.motion_speed;
    pending_cfg_.invert_left = cfg.motion_invert_left;
    pending_cfg_.invert_right = cfg.motion_invert_right;
    pending_cfg_.left_trim_us = cfg.motion_left_trim;
    pending_cfg_.right_trim_us = cfg.motion_right_trim;
    has_pending_cfg_ = true;

    engine_.Configure(pending_cfg_, hardware_detected_);
    if (hardware_detected_ && !engine_.GetStatus().active) {
        MotionServoFrame off_frame;
        ApplyFrameLocked(off_frame);
    }
}

bool RobiMotionService::IsHardwareDetected() const {
    std::lock_guard<std::mutex> lk(mutex_);
    return hardware_detected_;
}

bool RobiMotionService::IsActive() const {
    std::lock_guard<std::mutex> lk(mutex_);
    return engine_.GetStatus().active;
}

bool RobiMotionService::HasWheels() const {
    std::lock_guard<std::mutex> lk(mutex_);
    return engine_.GetStatus().wheels_enabled;
}

bool RobiMotionService::HasArms() const {
    std::lock_guard<std::mutex> lk(mutex_);
    return engine_.GetStatus().arms_enabled;
}

MotionStatus RobiMotionService::GetStatus() const {
    std::lock_guard<std::mutex> lk(mutex_);
    return engine_.GetStatus();
}

bool RobiMotionService::Drive(MotionDriveDir dir, int duration_ms, int speed_pct) {
    std::lock_guard<std::mutex> lk(mutex_);
    return engine_.QueueDrive(dir, duration_ms, speed_pct);
}

bool RobiMotionService::Turn(bool turn_right, int degrees, int speed_pct) {
    std::lock_guard<std::mutex> lk(mutex_);
    return engine_.QueueTurn(turn_right, degrees, speed_pct);
}

bool RobiMotionService::Emote(MotionEmote emote) {
    std::lock_guard<std::mutex> lk(mutex_);
    return engine_.QueueEmote(emote);
}

void RobiMotionService::Stop(const char* reason) {
    std::lock_guard<std::mutex> lk(mutex_);
    engine_.EmergencyStop(reason);
    if (hardware_detected_) {
        MotionServoFrame off_frame;
        ApplyFrameLocked(off_frame);
    }
}

bool RobiMotionService::ProbeAndStartLocked() {
    if (i2c_bus_ == nullptr) {
        i2c_master_bus_config_t bus_cfg = {};
        bus_cfg.i2c_port = I2C_NUM_1;  // Waveshare internal peripherals use I2C_NUM_0; I2C_NUM_1 is free on ESP32-S3
        bus_cfg.sda_io_num = kSdaPin;
        bus_cfg.scl_io_num = kSclPin;
        bus_cfg.clk_source = I2C_CLK_SRC_DEFAULT;
        bus_cfg.glitch_ignore_cnt = 7;
        bus_cfg.flags.enable_internal_pullup = true;
        if (i2c_new_master_bus(&bus_cfg, &i2c_bus_) != ESP_OK || i2c_bus_ == nullptr) {
            ESP_LOGI(TAG, "Optional motion I2C bus unavailable on GPIO16/17 (standalone mode)");
            i2c_bus_ = nullptr;
            return false;
        }
    }

    const uint8_t addrs[2] = {kPca9685AddrDefault, kPca9685AddrAlt};
    uint8_t found_addr = 0;
    for (uint8_t addr : addrs) {
        if (i2c_master_probe(i2c_bus_, addr, 30) == ESP_OK) {
            found_addr = addr;
            break;
        }
    }

    if (found_addr == 0) {
        i2c_del_master_bus(i2c_bus_);
        i2c_bus_ = nullptr;
        ESP_LOGI(TAG, "PCA9685 motion kit not detected on GPIO16/17 (standalone desktop mode)");
        return false;
    }

    i2c_device_config_t dev_cfg = {};
    dev_cfg.dev_addr_length = I2C_ADDR_BIT_LEN_7;
    dev_cfg.device_address = found_addr;
    dev_cfg.scl_speed_hz = 100 * 1000;
    if (i2c_master_bus_add_device(i2c_bus_, &dev_cfg, &pca_dev_) != ESP_OK || pca_dev_ == nullptr) {
        i2c_del_master_bus(i2c_bus_);
        i2c_bus_ = nullptr;
        pca_dev_ = nullptr;
        return false;
    }

    if (!InitPca9685DeviceLocked()) {
        i2c_master_bus_rm_device(pca_dev_);
        pca_dev_ = nullptr;
        i2c_del_master_bus(i2c_bus_);
        i2c_bus_ = nullptr;
        return false;
    }

    // Configure GPIO18 as input with internal pull-up for TCRT5000 DO (LOW=desk, HIGH=cliff/unplugged)
    gpio_config_t io_cfg = {};
    io_cfg.pin_bit_mask = (1ULL << static_cast<uint32_t>(kCliffPin));
    io_cfg.mode = GPIO_MODE_INPUT;
    io_cfg.pull_up_en = GPIO_PULLUP_ENABLE;
    io_cfg.pull_down_en = GPIO_PULLDOWN_DISABLE;
    io_cfg.intr_type = GPIO_INTR_DISABLE;
    gpio_config(&io_cfg);

    hardware_detected_ = true;
    engine_.SetPcaAddress(found_addr);
    if (has_pending_cfg_) {
        engine_.Configure(pending_cfg_, true);
    } else {
        engine_.Configure(MotionConfig{}, true);
    }

    last_frame_ = MotionServoFrame{};
    if (task_ == nullptr) {
        xTaskCreate(
            [](void* arg) { static_cast<RobiMotionService*>(arg)->MotionTaskLoop(); },
            "robi_motion", 3072, this, 2, &task_);
    }

    ESP_LOGI(TAG, "Optional Motion Kit active: PCA9685 at 0x%02X (GPIO16/17, cliff GPIO18)",
             found_addr);
    return true;
}

bool RobiMotionService::WritePcaRegLocked(uint8_t reg, uint8_t val) {
    if (pca_dev_ == nullptr) return false;
    uint8_t buf[2] = {reg, val};
    return i2c_master_transmit(pca_dev_, buf, sizeof(buf), 25) == ESP_OK;
}

bool RobiMotionService::InitPca9685DeviceLocked() {
    // Sleep -> set 50Hz prescale (25MHz / (4096 * 50) - 1 = 121) -> wake with auto-increment
    if (!WritePcaRegLocked(kRegMode1, 0x10)) return false;
    if (!WritePcaRegLocked(kRegPrescale, 121)) return false;
    if (!WritePcaRegLocked(kRegMode1, 0x20)) return false;
    ets_delay_us(600);
    if (!WritePcaRegLocked(kRegMode1, 0xA0)) return false;  // Restart + Auto-Increment
    if (!WritePcaRegLocked(kRegMode2, 0x04)) return false;  // Totem-pole outputs
    // Put all 16 channels into FULL_OFF at boot so servos never twitch or hum
    return WritePcaRegLocked(kRegAllLedOffH, 0x10);
}

bool RobiMotionService::WriteServoChannelLocked(int ch, uint16_t off_tick) {
    if (pca_dev_ == nullptr || ch < 0 || ch >= 16) return false;
    const uint8_t base = static_cast<uint8_t>(kRegLed0OnL + ch * 4);
    uint8_t buf[5] = {};
    buf[0] = base;
    if (off_tick >= kPcaFullOff) {
        buf[1] = 0x00;
        buf[2] = 0x00;
        buf[3] = 0x00;
        buf[4] = 0x10;  // FULL_OFF bit
    } else {
        const uint16_t clamped = std::clamp<uint16_t>(off_tick, 1, 4095);
        buf[1] = 0x00;
        buf[2] = 0x00;
        buf[3] = static_cast<uint8_t>(clamped & 0xFFu);
        buf[4] = static_cast<uint8_t>((clamped >> 8) & 0x0Fu);
    }
    return i2c_master_transmit(pca_dev_, buf, sizeof(buf), 25) == ESP_OK;
}

void RobiMotionService::ApplyFrameLocked(const MotionServoFrame& frame) {
    for (int ch = 0; ch < 4; ++ch) {
        if (frame.ch_off_tick[ch] != last_frame_.ch_off_tick[ch]) {
            if (WriteServoChannelLocked(ch, frame.ch_off_tick[ch])) {
                last_frame_.ch_off_tick[ch] = frame.ch_off_tick[ch];
            }
        }
    }
}

void RobiMotionService::MotionTaskLoop() {
    int64_t last_us = esp_timer_get_time();
    while (true) {
        vTaskDelay(pdMS_TO_TICKS(20));
        const int64_t now_us = esp_timer_get_time();
        const int dt_ms = static_cast<int>(std::clamp<int64_t>((now_us - last_us) / 1000LL, 1, 200));
        last_us = now_us;

        MotionSafetyInputs safety;
        safety.cliff_pin_high = (gpio_get_level(kCliffPin) != 0);
        auto& imu = RobiImuService::GetInstance();
        safety.imu_available = imu.IsAvailable();
        if (safety.imu_available) {
            safety.imu_face_down = imu.IsFaceDown();
            const ImuSample s = imu.GetLastSample();
            safety.ax = s.ax;
            safety.ay = s.ay;
            safety.az = s.az;
            safety.gz_dps = s.gz;
        }

        std::lock_guard<std::mutex> lk(mutex_);
        const MotionServoFrame next = engine_.Step(safety, dt_ms);
        ApplyFrameLocked(next);
    }
}

#endif  // ESP_PLATFORM

}  // namespace robi
