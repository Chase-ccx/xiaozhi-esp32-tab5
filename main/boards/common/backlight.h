#pragma once

#include <cstdint>
#include <functional>

#include <driver/gpio.h>
#include <esp_timer.h>


class Backlight {
public:
    Backlight();
    ~Backlight();

    void RestoreBrightness();
    void SetBrightness(uint8_t brightness, bool permanent = false);
    inline uint8_t brightness() const { return brightness_; }

protected:
    void OnTransitionTimer();
    virtual void SetBrightnessImpl(uint8_t brightness) = 0;

    esp_timer_handle_t transition_timer_ = nullptr;
    uint8_t brightness_ = 0;
    uint8_t target_brightness_ = 0;
    uint8_t step_ = 1;
};


class PwmBacklight : public Backlight {
public:
    // gamma: 亮度百分比 -> PWM 占空比的伽马。默认 1.0 保持各板原有线性行为；
    // 面板 LED 驱动在 60% 以上会饱和的板子传 2.x，让 0~100% 在肉眼上分布均匀。
    PwmBacklight(gpio_num_t pin, bool output_invert = false, uint32_t freq_hz = 25000,
                 float gamma = 1.0f);
    ~PwmBacklight();

    void SetBrightnessImpl(uint8_t brightness) override;

private:
    float gamma_ = 1.0f;
};
