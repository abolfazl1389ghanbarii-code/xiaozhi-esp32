#ifndef MX1508_MOTOR_H
#define MX1508_MOTOR_H

#include "motor_controller.h"

#include <driver/gpio.h>
#include <esp_timer.h>
#include <freertos/FreeRTOS.h>
#include <freertos/semphr.h>

class Mx1508MotorController final : public MotorController {
public:
    Mx1508MotorController(gpio_num_t ain1, gpio_num_t ain2,
                          gpio_num_t bin1, gpio_num_t bin2);
    ~Mx1508MotorController() override;

    bool Move(const std::string& direction, int speed_percent, int duration_ms) override;
    void Stop() override;

private:
    gpio_num_t ain1_, ain2_, bin1_, bin2_;
    esp_timer_handle_t stop_timer_ = nullptr;
    SemaphoreHandle_t mutex_ = nullptr;
    int64_t deadline_us_ = 0;
    bool initialized_ = false;

    bool Initialize();
    void SetMotorOutputs(bool a_forward, bool b_forward, uint32_t duty);
    void StopHardware();
    static void StopTimerCallback(void* arg);
};

#endif  // MX1508_MOTOR_H
