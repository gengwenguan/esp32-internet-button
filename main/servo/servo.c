#include "servo.h"
#include "driver/ledc.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

static const char *TAG = "servo";

#define SERVO_LEDC_TIMER       LEDC_TIMER_0
#define SERVO_LEDC_MODE        LEDC_LOW_SPEED_MODE
#define SERVO_LEDC_CHANNEL     LEDC_CHANNEL_0
#define SERVO_LEDC_DUTY_RES    LEDC_TIMER_13_BIT   // 13bit -> 8192
#define SERVO_PERIOD_US        (1000000 / SERVO_FREQ_HZ)  // 20000us

static bool s_inited = false;

static uint32_t angle_to_duty(int angle)
{
    if (angle < 0) angle = 0;
    if (angle > 180) angle = 180;

    // 角度 -> 脉宽 us
    int pulse_us = SERVO_MIN_PULSE_US +
                   (SERVO_MAX_PULSE_US - SERVO_MIN_PULSE_US) * angle / 180;

    // 脉宽 us -> duty (基于 13bit / 20ms)
    uint32_t max_duty = (1U << SERVO_LEDC_DUTY_RES) - 1;
    uint32_t duty = (uint32_t)((uint64_t)pulse_us * max_duty / SERVO_PERIOD_US);
    return duty;
}

esp_err_t servo_init(void)
{
    if (s_inited) {
        return ESP_OK;
    }

    ledc_timer_config_t timer_cfg = {
        .speed_mode      = SERVO_LEDC_MODE,
        .timer_num       = SERVO_LEDC_TIMER,
        .duty_resolution = SERVO_LEDC_DUTY_RES,
        .freq_hz         = SERVO_FREQ_HZ,
        .clk_cfg         = LEDC_AUTO_CLK,
    };
    esp_err_t err = ledc_timer_config(&timer_cfg);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "ledc_timer_config failed: %s", esp_err_to_name(err));
        return err;
    }

    ledc_channel_config_t ch_cfg = {
        .speed_mode = SERVO_LEDC_MODE,
        .channel    = SERVO_LEDC_CHANNEL,
        .timer_sel  = SERVO_LEDC_TIMER,
        .intr_type  = LEDC_INTR_DISABLE,
        .gpio_num   = SERVO_PWM_GPIO,
        .duty       = 0,
        .hpoint     = 0,
    };
    err = ledc_channel_config(&ch_cfg);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "ledc_channel_config failed: %s", esp_err_to_name(err));
        return err;
    }

    s_inited = true;
    ESP_LOGI(TAG, "Servo initialized on GPIO%d (50Hz PWM)", SERVO_PWM_GPIO);
    return ESP_OK;
}

esp_err_t servo_set_angle(int angle_deg)
{
    if (!s_inited) {
        ESP_LOGW(TAG, "servo not initialized");
        return ESP_ERR_INVALID_STATE;
    }

    uint32_t duty = angle_to_duty(angle_deg);
    esp_err_t err = ledc_set_duty(SERVO_LEDC_MODE, SERVO_LEDC_CHANNEL, duty);
    if (err != ESP_OK) return err;
    return ledc_update_duty(SERVO_LEDC_MODE, SERVO_LEDC_CHANNEL);
}

esp_err_t servo_click(int press_angle, int idle_angle, int hold_ms)
{
    if (!s_inited) {
        return ESP_ERR_INVALID_STATE;
    }
    if (hold_ms < 0) hold_ms = 0;

    ESP_LOGI(TAG, "Click: press=%d idle=%d hold=%dms",
             press_angle, idle_angle, hold_ms);

    // 1. 转到按下角度
    esp_err_t err = servo_set_angle(press_angle);
    if (err != ESP_OK) return err;

    // 等待舵机到位 + 保持按下时间（SG90 转 60° 大约 100~150ms）
    vTaskDelay(pdMS_TO_TICKS(150 + hold_ms));

    // 2. 复位到抬起角度
    err = servo_set_angle(idle_angle);
    if (err != ESP_OK) return err;

    vTaskDelay(pdMS_TO_TICKS(200));
    return ESP_OK;
}
