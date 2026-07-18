#include "servo.h"
#include "driver/ledc.h"
#include "driver/gpio.h"
#include "soc/soc_caps.h"
#include "sdkconfig.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"

static const char *TAG = "servo";

#define SERVO_LEDC_TIMER       LEDC_TIMER_0
#define SERVO_LEDC_MODE        LEDC_LOW_SPEED_MODE
#define SERVO_LEDC_DUTY_RES    LEDC_TIMER_13_BIT   // 13bit -> 8192
#define SERVO_PERIOD_US        (1000000 / SERVO_FREQ_HZ)  // 20000us
#define SERVO_ACTION_QUEUE_LEN 8
#define SERVO_WORKER_STACK     3584

/* 每个逻辑通道映射到一个 LEDC channel：通道 i -> LEDC_CHANNEL_i。
 * 4 路舵机共用 SERVO_LEDC_TIMER（同为 50Hz），互不影响。 */
typedef struct {
    bool attached;
    int  gpio;
} servo_ch_t;

typedef struct {
    int press_angle;
    int idle_angle;
    int hold_ms;
    uint32_t generation;
} servo_action_t;

static servo_ch_t s_channels[SERVO_MAX_CHANNELS];
static uint32_t s_channel_generations[SERVO_MAX_CHANNELS];
static SemaphoreHandle_t s_channel_mutexes[SERVO_MAX_CHANNELS];
static QueueHandle_t s_action_queues[SERVO_MAX_CHANNELS];
static TaskHandle_t s_worker_tasks[SERVO_MAX_CHANNELS];
static bool s_inited = false;

static void servo_worker_task(void *arg)
{
    int ch = (int)(intptr_t)arg;
    servo_action_t action;

    for (;;) {
        if (xQueueReceive(s_action_queues[ch], &action, portMAX_DELAY) != pdTRUE) {
            continue;
        }

        xSemaphoreTakeRecursive(s_channel_mutexes[ch], portMAX_DELAY);
        if (action.generation != s_channel_generations[ch]) {
            xSemaphoreGiveRecursive(s_channel_mutexes[ch]);
            ESP_LOGI(TAG, "Discard stale action for ch%d", ch);
            continue;
        }
        esp_err_t err = servo_click(ch, action.press_angle,
                                    action.idle_angle, action.hold_ms);
        xSemaphoreGiveRecursive(s_channel_mutexes[ch]);
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "Async click ch%d failed: %s", ch, esp_err_to_name(err));
        }
    }
}

static void destroy_action_workers(void)
{
    for (int ch = 0; ch < SERVO_MAX_CHANNELS; ch++) {
        if (s_worker_tasks[ch]) {
            vTaskDelete(s_worker_tasks[ch]);
            s_worker_tasks[ch] = NULL;
        }
        if (s_action_queues[ch]) {
            vQueueDelete(s_action_queues[ch]);
            s_action_queues[ch] = NULL;
        }
        if (s_channel_mutexes[ch]) {
            vSemaphoreDelete(s_channel_mutexes[ch]);
            s_channel_mutexes[ch] = NULL;
        }
    }
}

/* 被 SPI Flash / PSRAM 占用、不可挪作他用的引脚（按当前编译目标启用一组）。
 * 项目每次只为一个芯片编译，故用 CONFIG_IDF_TARGET_* 选择对应表即可，
 * 比维护全芯片白名单更精确、可随 IDF 演进。GPIO_IS_VALID_OUTPUT_GPIO()
 * 已经排除了 input-only 引脚，这里只补充「物理可输出但被占用」的引脚。 */
static bool gpio_is_reserved(int gpio)
{
#if CONFIG_IDF_TARGET_ESP32
    /* GPIO6-11 接 SPI Flash；带 PSRAM 的模组还会占用 16/17，
     * 但 16/17 在无 PSRAM 的常见模组上可用，故不在此硬排除。 */
    if (gpio >= 6 && gpio <= 11) return true;
#elif CONFIG_IDF_TARGET_ESP32S2
    if (gpio >= 26 && gpio <= 32) return true;   /* SPI Flash/PSRAM */
#elif CONFIG_IDF_TARGET_ESP32S3
    if (gpio >= 26 && gpio <= 32) return true;   /* SPI Flash/PSRAM */
    if (gpio >= 33 && gpio <= 37) return true;   /* octal Flash/PSRAM 模组占用 */
#elif CONFIG_IDF_TARGET_ESP32C3
    if (gpio >= 12 && gpio <= 17) return true;   /* SPI Flash */
#elif defined(CONFIG_IDF_TARGET_ESP32C6) || defined(CONFIG_IDF_TARGET_ESP32H2)
    if (gpio >= 24 && gpio <= 30) return true;   /* SPI Flash */
#endif
    return false;
}

/* strapping 引脚（启动电平敏感）。按当前编译目标启用对应表。
 * 不屏蔽，仅用于 Web 警告。 */
bool servo_gpio_is_strapping(int gpio)
{
#if CONFIG_IDF_TARGET_ESP32
    return gpio == 0 || gpio == 2 || gpio == 5 || gpio == 12 || gpio == 15;
#elif CONFIG_IDF_TARGET_ESP32S2
    return gpio == 0 || gpio == 45 || gpio == 46;
#elif CONFIG_IDF_TARGET_ESP32S3
    return gpio == 0 || gpio == 3 || gpio == 45 || gpio == 46;
#elif CONFIG_IDF_TARGET_ESP32C3
    return gpio == 2 || gpio == 8 || gpio == 9;
#elif defined(CONFIG_IDF_TARGET_ESP32C6) || defined(CONFIG_IDF_TARGET_ESP32H2)
    return gpio == 8 || gpio == 9 || gpio == 15;
#else
    return false;
#endif
}

int servo_gpio_pin_count(void)
{
    return SOC_GPIO_PIN_COUNT;
}

bool servo_gpio_is_allowed(int gpio)
{
    /* 芯片级有效性（自适应当前 target，自动排除 input-only / 不存在的引脚） */
    if (!GPIO_IS_VALID_OUTPUT_GPIO(gpio)) return false;
    /* 叠加排除 Flash/PSRAM 占用引脚 */
    if (gpio_is_reserved(gpio)) return false;
    return true;
}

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

    for (int ch = 0; ch < SERVO_MAX_CHANNELS; ch++) {
        s_channel_mutexes[ch] = xSemaphoreCreateRecursiveMutex();
        s_action_queues[ch] = xQueueCreate(SERVO_ACTION_QUEUE_LEN,
                                            sizeof(servo_action_t));
        if (!s_channel_mutexes[ch] || !s_action_queues[ch]) {
            destroy_action_workers();
            return ESP_ERR_NO_MEM;
        }
    }
    for (int ch = 0; ch < SERVO_MAX_CHANNELS; ch++) {
        BaseType_t ok = xTaskCreate(servo_worker_task, "servo_worker",
                                    SERVO_WORKER_STACK, (void *)(intptr_t)ch,
                                    4, &s_worker_tasks[ch]);
        if (ok != pdPASS) {
            destroy_action_workers();
            return ESP_ERR_NO_MEM;
        }
    }

    s_inited = true;
    ESP_LOGI(TAG, "Servo subsystem initialized (50Hz timer, %d async channels)",
             SERVO_MAX_CHANNELS);
    return ESP_OK;
}

esp_err_t servo_attach(int ch, int gpio)
{
    if (!s_inited) return ESP_ERR_INVALID_STATE;
    if (ch < 0 || ch >= SERVO_MAX_CHANNELS) return ESP_ERR_INVALID_ARG;
    if (!servo_gpio_is_allowed(gpio)) {
        ESP_LOGW(TAG, "GPIO%d not allowed for PWM output", gpio);
        return ESP_ERR_INVALID_ARG;
    }

    xSemaphoreTakeRecursive(s_channel_mutexes[ch], portMAX_DELAY);

    // 已绑定到相同 GPIO：幂等返回
    if (s_channels[ch].attached && s_channels[ch].gpio == gpio) {
        s_channel_generations[ch]++;
        xQueueReset(s_action_queues[ch]);
        xSemaphoreGiveRecursive(s_channel_mutexes[ch]);
        return ESP_OK;
    }
    if (s_channels[ch].attached) {
        ledc_stop(SERVO_LEDC_MODE, (ledc_channel_t)ch, 0);
        xQueueReset(s_action_queues[ch]);
    }

    ledc_channel_config_t ch_cfg = {
        .speed_mode = SERVO_LEDC_MODE,
        .channel    = (ledc_channel_t)ch,
        .timer_sel  = SERVO_LEDC_TIMER,
        .intr_type  = LEDC_INTR_DISABLE,
        .gpio_num   = gpio,
        .duty       = 0,
        .hpoint     = 0,
    };
    esp_err_t err = ledc_channel_config(&ch_cfg);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "ledc_channel_config(ch=%d gpio=%d) failed: %s",
                 ch, gpio, esp_err_to_name(err));
        xSemaphoreGiveRecursive(s_channel_mutexes[ch]);
        return err;
    }

    s_channels[ch].attached = true;
    s_channels[ch].gpio     = gpio;
    s_channel_generations[ch]++;
    xSemaphoreGiveRecursive(s_channel_mutexes[ch]);
    ESP_LOGI(TAG, "Servo ch%d attached to GPIO%d", ch, gpio);
    return ESP_OK;
}

esp_err_t servo_detach(int ch)
{
    if (!s_inited) return ESP_ERR_INVALID_STATE;
    if (ch < 0 || ch >= SERVO_MAX_CHANNELS) return ESP_ERR_INVALID_ARG;
    xSemaphoreTakeRecursive(s_channel_mutexes[ch], portMAX_DELAY);
    if (!s_channels[ch].attached) {
        xSemaphoreGiveRecursive(s_channel_mutexes[ch]);
        return ESP_OK;
    }

    // 停止 PWM 输出，电平拉低
    ledc_stop(SERVO_LEDC_MODE, (ledc_channel_t)ch, 0);
    xQueueReset(s_action_queues[ch]);
    s_channels[ch].attached = false;
    s_channels[ch].gpio     = -1;
    s_channel_generations[ch]++;
    xSemaphoreGiveRecursive(s_channel_mutexes[ch]);
    ESP_LOGI(TAG, "Servo ch%d detached", ch);
    return ESP_OK;
}

esp_err_t servo_set_angle(int ch, int angle_deg)
{
    if (!s_inited) {
        ESP_LOGW(TAG, "servo not initialized");
        return ESP_ERR_INVALID_STATE;
    }
    if (ch < 0 || ch >= SERVO_MAX_CHANNELS) {
        return ESP_ERR_INVALID_ARG;
    }

    xSemaphoreTakeRecursive(s_channel_mutexes[ch], portMAX_DELAY);
    if (!s_channels[ch].attached) {
        xSemaphoreGiveRecursive(s_channel_mutexes[ch]);
        return ESP_ERR_INVALID_STATE;
    }

    uint32_t duty = angle_to_duty(angle_deg);
    esp_err_t err = ledc_set_duty(SERVO_LEDC_MODE, (ledc_channel_t)ch, duty);
    if (err == ESP_OK) {
        err = ledc_update_duty(SERVO_LEDC_MODE, (ledc_channel_t)ch);
    }
    xSemaphoreGiveRecursive(s_channel_mutexes[ch]);
    return err;
}

esp_err_t servo_click(int ch, int press_angle, int idle_angle, int hold_ms)
{
    if (!s_inited) {
        return ESP_ERR_INVALID_STATE;
    }
    if (ch < 0 || ch >= SERVO_MAX_CHANNELS) {
        return ESP_ERR_INVALID_ARG;
    }
    if (hold_ms < 0) hold_ms = 0;

    xSemaphoreTakeRecursive(s_channel_mutexes[ch], portMAX_DELAY);
    if (!s_channels[ch].attached) {
        xSemaphoreGiveRecursive(s_channel_mutexes[ch]);
        return ESP_ERR_INVALID_STATE;
    }

    ESP_LOGI(TAG, "Click ch%d: press=%d idle=%d hold=%dms",
             ch, press_angle, idle_angle, hold_ms);

    // 1. 转到按下角度
    esp_err_t err = servo_set_angle(ch, press_angle);
    if (err != ESP_OK) goto done;

    // 等待舵机到位 + 保持按下时间（SG90 转 60° 大约 100~150ms）
    vTaskDelay(pdMS_TO_TICKS(150 + hold_ms));

    // 2. 复位到抬起角度
    err = servo_set_angle(ch, idle_angle);
    if (err != ESP_OK) goto done;

    vTaskDelay(pdMS_TO_TICKS(200));

done:
    xSemaphoreGiveRecursive(s_channel_mutexes[ch]);
    return err;
}

esp_err_t servo_click_async(int ch, int press_angle, int idle_angle, int hold_ms)
{
    if (!s_inited) return ESP_ERR_INVALID_STATE;
    if (ch < 0 || ch >= SERVO_MAX_CHANNELS) return ESP_ERR_INVALID_ARG;

    servo_action_t action = {
        .press_angle = press_angle,
        .idle_angle = idle_angle,
        .hold_ms = hold_ms,
    };

    xSemaphoreTakeRecursive(s_channel_mutexes[ch], portMAX_DELAY);
    if (!s_channels[ch].attached) {
        xSemaphoreGiveRecursive(s_channel_mutexes[ch]);
        return ESP_ERR_INVALID_STATE;
    }
    action.generation = s_channel_generations[ch];
    BaseType_t ok = xQueueSend(s_action_queues[ch], &action, 0);
    xSemaphoreGiveRecursive(s_channel_mutexes[ch]);

    if (ok != pdTRUE) {
        ESP_LOGW(TAG, "Action queue full for ch%d", ch);
        return ESP_ERR_TIMEOUT;
    }
    return ESP_OK;
}
