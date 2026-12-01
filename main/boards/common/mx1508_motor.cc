#include "mx1508_motor.h"

#include <driver/ledc.h>
#include <esp_err.h>
#include <esp_log.h>
#include <algorithm>

#define TAG "Mx1508Motor"
#define MOTOR_PWM_FREQUENCY_HZ 20000
#define MOTOR_PWM_RESOLUTION LEDC_TIMER_8_BIT
#define MOTOR_PWM_MAX_DUTY 255
#define MOTOR_MAX_SPEED_PERCENT 40
#define MOTOR_MAX_DURATION_MS 1500

namespace {
constexpr ledc_mode_t kPwmMode = LEDC_LOW_SPEED_MODE;
constexpr ledc_timer_t kPwmTimer = LEDC_TIMER_0;
constexpr ledc_channel_t kAForwardChannel = LEDC_CHANNEL_4;
constexpr ledc_channel_t kAReverseChannel = LEDC_CHANNEL_5;
constexpr ledc_channel_t kBForwardChannel = LEDC_CHANNEL_6;
constexpr ledc_channel_t kBReverseChannel = LEDC_CHANNEL_7;

void SetDuty(ledc_channel_t channel, uint32_t duty) {
    ledc_set_duty(kPwmMode, channel, duty);
    ledc_update_duty(kPwmMode, channel);
}
}  // namespace

Mx1508MotorController::Mx1508MotorController(
    gpio_num_t ain1, gpio_num_t ain2, gpio_num_t bin1, gpio_num_t bin2)
    : ain1_(ain1), ain2_(ain2), bin1_(bin1), bin2_(bin2) {
    mutex_ = xSemaphoreCreateMutex();
    initialized_ = Initialize();
    if (!initialized_) {
        ESP_LOGE(TAG, "MX1508 initialization failed; motor outputs remain disabled");
    }
}

Mx1508MotorController::~Mx1508MotorController() {
    Stop();
    if (stop_timer_ != nullptr) {
        esp_timer_delete(stop_timer_);
        stop_timer_ = nullptr;
    }
    if (mutex_ != nullptr) {
        vSemaphoreDelete(mutex_);
        mutex_ = nullptr;
    }
}

bool Mx1508MotorController::Initialize() {
    if (mutex_ == nullptr) {
        return false;
    }

    // Keep all four H-bridge inputs low while configuring PWM.
    gpio_config_t safe_outputs = {};
    safe_outputs.pin_bit_mask =
        (1ULL << ain1_) | (1ULL << ain2_) | (1ULL << bin1_) | (1ULL << bin2_);
    safe_outputs.mode = GPIO_MODE_OUTPUT;
    safe_outputs.pull_up_en = GPIO_PULLUP_DISABLE;
    safe_outputs.pull_down_en = GPIO_PULLDOWN_ENABLE;
    safe_outputs.intr_type = GPIO_INTR_DISABLE;
    if (gpio_config(&safe_outputs) != ESP_OK) {
        return false;
    }
    gpio_set_level(ain1_, 0);
    gpio_set_level(ain2_, 0);
    gpio_set_level(bin1_, 0);
    gpio_set_level(bin2_, 0);

    ledc_timer_config_t timer = {};
    timer.speed_mode = kPwmMode;
    timer.duty_resolution = MOTOR_PWM_RESOLUTION;
    timer.timer_num = kPwmTimer;
    timer.freq_hz = MOTOR_PWM_FREQUENCY_HZ;
    timer.clk_cfg = LEDC_AUTO_CLK;
    if (ledc_timer_config(&timer) != ESP_OK) {
        return false;
    }

    const gpio_num_t pins[] = {ain1_, ain2_, bin1_, bin2_};
    const ledc_channel_t channels[] = {
        kAForwardChannel, kAReverseChannel, kBForwardChannel, kBReverseChannel
    };
    for (size_t i = 0; i < 4; ++i) {
        ledc_channel_config_t channel = {};
        channel.gpio_num = pins[i];
        channel.speed_mode = kPwmMode;
        channel.channel = channels[i];
        channel.intr_type = LEDC_INTR_DISABLE;
        channel.timer_sel = kPwmTimer;
        channel.duty = 0;
        channel.hpoint = 0;
        if (ledc_channel_config(&channel) != ESP_OK) {
            return false;
        }
    }

    esp_timer_create_args_t timer_args = {};
    timer_args.callback = &Mx1508MotorController::StopTimerCallback;
    timer_args.arg = this;
    timer_args.dispatch_method = ESP_TIMER_TASK;
    timer_args.name = "mx1508_stop";
    if (esp_timer_create(&timer_args, &stop_timer_) != ESP_OK) {
        return false;
    }
    return true;
}

void Mx1508MotorController::SetMotorOutputs(
    bool a_forward, bool b_forward, uint32_t duty) {
    // MX1508 has two logic/PWM inputs per motor. Never drive both inputs
    // high at the same time: one side receives PWM and the other stays low.
    SetDuty(kAForwardChannel, a_forward ? duty : 0);
    SetDuty(kAReverseChannel, a_forward ? 0 : duty);
    SetDuty(kBForwardChannel, b_forward ? duty : 0);
    SetDuty(kBReverseChannel, b_forward ? 0 : duty);
}

void Mx1508MotorController::StopHardware() {
    SetDuty(kAForwardChannel, 0);
    SetDuty(kAReverseChannel, 0);
    SetDuty(kBForwardChannel, 0);
    SetDuty(kBReverseChannel, 0);
    deadline_us_ = 0;
}

void Mx1508MotorController::StopTimerCallback(void* arg) {
    auto* self = static_cast<Mx1508MotorController*>(arg);
    if (self == nullptr || self->mutex_ == nullptr) {
        return;
    }
    if (xSemaphoreTake(self->mutex_, portMAX_DELAY) != pdTRUE) {
        return;
    }

    const int64_t remaining = self->deadline_us_ - esp_timer_get_time();
    if (remaining <= 0) {
        self->StopHardware();
    } else if (self->stop_timer_ != nullptr) {
        esp_timer_start_once(self->stop_timer_, remaining);
    }
    xSemaphoreGive(self->mutex_);
}

bool Mx1508MotorController::Move(
    const std::string& direction, int speed_percent, int duration_ms) {
    if (!initialized_ || mutex_ == nullptr || stop_timer_ == nullptr) {
        return false;
    }
    if (speed_percent < 1 || speed_percent > MOTOR_MAX_SPEED_PERCENT ||
        duration_ms < 100 || duration_ms > MOTOR_MAX_DURATION_MS) {
        ESP_LOGW(TAG, "Rejected unsafe movement parameters");
        return false;
    }

    bool a_forward = true;
    bool b_forward = true;
    if (direction == "forward") {
        a_forward = true; b_forward = true;
    } else if (direction == "backward") {
        a_forward = false; b_forward = false;
    } else if (direction == "left") {
        a_forward = false; b_forward = true;
    } else if (direction == "right") {
        a_forward = true; b_forward = false;
    } else {
        ESP_LOGW(TAG, "Rejected unknown direction: %s", direction.c_str());
        return false;
    }

    if (xSemaphoreTake(mutex_, portMAX_DELAY) != pdTRUE) {
        return false;
    }
    if (esp_timer_is_active(stop_timer_)) {
        esp_timer_stop(stop_timer_);
    }

    const int bounded = std::clamp(speed_percent, 0, MOTOR_MAX_SPEED_PERCENT);
    const uint32_t duty = static_cast<uint32_t>(
        bounded * MOTOR_PWM_MAX_DUTY / 100);
    SetMotorOutputs(a_forward, b_forward, duty);

    deadline_us_ = esp_timer_get_time() +
        static_cast<int64_t>(duration_ms) * 1000;
    const esp_err_t timer_result = esp_timer_start_once(
        stop_timer_, static_cast<uint64_t>(duration_ms) * 1000);
    if (timer_result != ESP_OK) {
        StopHardware();
        xSemaphoreGive(mutex_);
        ESP_LOGE(TAG, "Could not arm movement timeout: %s",
                 esp_err_to_name(timer_result));
        return false;
    }

    xSemaphoreGive(mutex_);
    ESP_LOGI(TAG, "Movement started: %s, speed=%d%%, duration=%dms",
             direction.c_str(), speed_percent, duration_ms);
    return true;
}

void Mx1508MotorController::Stop() {
    if (!initialized_ || mutex_ == nullptr) {
        return;
    }
    if (xSemaphoreTake(mutex_, portMAX_DELAY) != pdTRUE) {
        return;
    }
    if (stop_timer_ != nullptr && esp_timer_is_active(stop_timer_)) {
        esp_timer_stop(stop_timer_);
    }
    StopHardware();
    xSemaphoreGive(mutex_);
}
