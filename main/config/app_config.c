#include "app_config.h"
#include <string.h>
#include "esp_log.h"
#include "nvs.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"

static const char *TAG = "app_config";

#define APP_CONFIG_NS         "app_cfg"
#define KEY_NTFY_ENABLED      "ntfy_en"
#define KEY_NTFY_URL          "ntfy_url"
#define KEY_POLL_INTERVAL     "poll_int"
#define KEY_MQTT_ENABLED      "mqtt_en"
#define KEY_MQTT_BROKER       "mqtt_uri"
#define KEY_MQTT_TOPIC        "mqtt_top"
#define KEY_SERVO_IDLE        "sv_idle"
#define KEY_SERVO_PRESS       "sv_press"
#define KEY_SERVO_HOLD        "sv_hold"

#define DEFAULT_NTFY_URL      "http://ntfy.sh/my-device-topic/json?poll=1"
#define DEFAULT_POLL_INTERVAL 2
/* MQTT 默认值：连 EMQX 公共 broker，topic 后缀建议改成自己生成的随机串。
 * 公共 broker 没有鉴权，topic 名就是事实上的"密码"，越长越好。 */
#define DEFAULT_MQTT_URI      "mqtt://broker.emqx.io:1883"
#define DEFAULT_MQTT_TOPIC    "geng-door-open-d8f3a1c9b7/click"
#define DEFAULT_SERVO_IDLE    90
#define DEFAULT_SERVO_PRESS   60
#define DEFAULT_SERVO_HOLD    150

static app_config_t s_config = {
    .ntfy_enabled      = false,
    .ntfy_url          = DEFAULT_NTFY_URL,
    .poll_interval_s   = DEFAULT_POLL_INTERVAL,
    .mqtt_enabled      = true,
    .mqtt_broker_uri   = DEFAULT_MQTT_URI,
    .mqtt_topic        = DEFAULT_MQTT_TOPIC,
    .servo_idle_angle  = DEFAULT_SERVO_IDLE,
    .servo_press_angle = DEFAULT_SERVO_PRESS,
    .servo_hold_ms     = DEFAULT_SERVO_HOLD,
};
static SemaphoreHandle_t s_mutex;

static uint32_t clamp_u32(uint32_t v, uint32_t lo, uint32_t hi)
{
    if (v < lo) return lo;
    if (v > hi) return hi;
    return v;
}

static uint16_t clamp_u16(uint16_t v, uint16_t lo, uint16_t hi)
{
    if (v < lo) return lo;
    if (v > hi) return hi;
    return v;
}

static bool is_valid_ntfy_url(const char *url)
{
    if (!url) return false;
    size_t len = strlen(url);
    if (len == 0) return true;
    if (len >= APP_CONFIG_NTFY_URL_MAX_LEN) return false;
    return strncmp(url, "http://", 7) == 0 || strncmp(url, "https://", 8) == 0;
}

static bool is_valid_mqtt_uri(const char *uri)
{
    if (!uri) return false;
    size_t len = strlen(uri);
    if (len == 0) return false;
    if (len >= APP_CONFIG_MQTT_URI_MAX_LEN) return false;
    /* 接受 mqtt:// mqtts:// ws:// wss:// 四种 esp-mqtt 支持的 scheme */
    return strncmp(uri, "mqtt://",  7) == 0 ||
           strncmp(uri, "mqtts://", 8) == 0 ||
           strncmp(uri, "ws://",    5) == 0 ||
           strncmp(uri, "wss://",   6) == 0;
}

static bool is_valid_mqtt_topic(const char *topic)
{
    if (!topic) return false;
    size_t len = strlen(topic);
    if (len == 0) return false;
    if (len >= APP_CONFIG_MQTT_TOPIC_MAX_LEN) return false;
    /* MQTT topic 不允许 +、# 通配符出现在订阅之外的位置；这里订阅端可用，
     * 但为了避免误填，禁掉通配符。 */
    return strchr(topic, '+') == NULL && strchr(topic, '#') == NULL;
}

static esp_err_t save_locked(const app_config_t *cfg)
{
    nvs_handle_t handle;
    esp_err_t err = nvs_open(APP_CONFIG_NS, NVS_READWRITE, &handle);
    if (err != ESP_OK) return err;

    err = nvs_set_u8(handle, KEY_NTFY_ENABLED, cfg->ntfy_enabled ? 1 : 0);
    if (err == ESP_OK) err = nvs_set_str(handle, KEY_NTFY_URL, cfg->ntfy_url);
    if (err == ESP_OK) err = nvs_set_u32(handle, KEY_POLL_INTERVAL, cfg->poll_interval_s);
    if (err == ESP_OK) err = nvs_set_u8(handle, KEY_MQTT_ENABLED, cfg->mqtt_enabled ? 1 : 0);
    if (err == ESP_OK) err = nvs_set_str(handle, KEY_MQTT_BROKER, cfg->mqtt_broker_uri);
    if (err == ESP_OK) err = nvs_set_str(handle, KEY_MQTT_TOPIC, cfg->mqtt_topic);
    if (err == ESP_OK) err = nvs_set_u16(handle, KEY_SERVO_IDLE, cfg->servo_idle_angle);
    if (err == ESP_OK) err = nvs_set_u16(handle, KEY_SERVO_PRESS, cfg->servo_press_angle);
    if (err == ESP_OK) err = nvs_set_u16(handle, KEY_SERVO_HOLD, cfg->servo_hold_ms);
    if (err == ESP_OK) err = nvs_commit(handle);

    nvs_close(handle);
    return err;
}

esp_err_t app_config_init(void)
{
    if (s_mutex == NULL) {
        s_mutex = xSemaphoreCreateMutex();
        if (!s_mutex) return ESP_ERR_NO_MEM;
    }

    xSemaphoreTake(s_mutex, portMAX_DELAY);

    nvs_handle_t handle;
    esp_err_t err = nvs_open(APP_CONFIG_NS, NVS_READONLY, &handle);
    if (err == ESP_OK) {
        uint8_t u8;
        if (nvs_get_u8(handle, KEY_NTFY_ENABLED, &u8) == ESP_OK) {
            s_config.ntfy_enabled = u8 != 0;
        }

        size_t url_len = sizeof(s_config.ntfy_url);
        if (nvs_get_str(handle, KEY_NTFY_URL, s_config.ntfy_url, &url_len) != ESP_OK ||
            !is_valid_ntfy_url(s_config.ntfy_url)) {
            strlcpy(s_config.ntfy_url, DEFAULT_NTFY_URL, sizeof(s_config.ntfy_url));
        }

        uint32_t interval = 0;
        if (nvs_get_u32(handle, KEY_POLL_INTERVAL, &interval) == ESP_OK) {
            s_config.poll_interval_s = clamp_u32(interval,
                                                 APP_CONFIG_POLL_INTERVAL_MIN_S,
                                                 APP_CONFIG_POLL_INTERVAL_MAX_S);
        }

        if (nvs_get_u8(handle, KEY_MQTT_ENABLED, &u8) == ESP_OK) {
            s_config.mqtt_enabled = u8 != 0;
        }

        size_t mqtt_uri_len = sizeof(s_config.mqtt_broker_uri);
        if (nvs_get_str(handle, KEY_MQTT_BROKER, s_config.mqtt_broker_uri, &mqtt_uri_len) != ESP_OK ||
            !is_valid_mqtt_uri(s_config.mqtt_broker_uri)) {
            strlcpy(s_config.mqtt_broker_uri, DEFAULT_MQTT_URI, sizeof(s_config.mqtt_broker_uri));
        }

        size_t mqtt_topic_len = sizeof(s_config.mqtt_topic);
        if (nvs_get_str(handle, KEY_MQTT_TOPIC, s_config.mqtt_topic, &mqtt_topic_len) != ESP_OK ||
            !is_valid_mqtt_topic(s_config.mqtt_topic)) {
            strlcpy(s_config.mqtt_topic, DEFAULT_MQTT_TOPIC, sizeof(s_config.mqtt_topic));
        }

        uint16_t u16;
        if (nvs_get_u16(handle, KEY_SERVO_IDLE, &u16) == ESP_OK) {
            s_config.servo_idle_angle = clamp_u16(u16,
                                                  APP_CONFIG_SERVO_ANGLE_MIN,
                                                  APP_CONFIG_SERVO_ANGLE_MAX);
        }
        if (nvs_get_u16(handle, KEY_SERVO_PRESS, &u16) == ESP_OK) {
            s_config.servo_press_angle = clamp_u16(u16,
                                                   APP_CONFIG_SERVO_ANGLE_MIN,
                                                   APP_CONFIG_SERVO_ANGLE_MAX);
        }
        if (nvs_get_u16(handle, KEY_SERVO_HOLD, &u16) == ESP_OK) {
            s_config.servo_hold_ms = clamp_u16(u16,
                                               APP_CONFIG_SERVO_HOLD_MIN_MS,
                                               APP_CONFIG_SERVO_HOLD_MAX_MS);
        }
        nvs_close(handle);
    } else if (err != ESP_ERR_NVS_NOT_FOUND) {
        ESP_LOGW(TAG, "Failed to open config NVS: %s", esp_err_to_name(err));
    }

    save_locked(&s_config);
    xSemaphoreGive(s_mutex);

    ESP_LOGI(TAG, "Config loaded: mqtt_en=%d uri=%s topic=%s | ntfy_en=%d url=%s | "
                  "idle=%u press=%u hold=%ums",
             s_config.mqtt_enabled, s_config.mqtt_broker_uri, s_config.mqtt_topic,
             s_config.ntfy_enabled, s_config.ntfy_url,
             (unsigned)s_config.servo_idle_angle,
             (unsigned)s_config.servo_press_angle,
             (unsigned)s_config.servo_hold_ms);

    return ESP_OK;
}

void app_config_get(app_config_t *out)
{
    if (!out) return;
    if (s_mutex) xSemaphoreTake(s_mutex, portMAX_DELAY);
    *out = s_config;
    if (s_mutex) xSemaphoreGive(s_mutex);
}

esp_err_t app_config_update(const app_config_patch_t *patch)
{
    if (!patch) return ESP_ERR_INVALID_ARG;
    if (!s_mutex) return ESP_ERR_INVALID_STATE;

    xSemaphoreTake(s_mutex, portMAX_DELAY);
    app_config_t next = s_config;

    if (patch->has_ntfy_enabled) {
        next.ntfy_enabled = patch->ntfy_enabled;
    }
    if (patch->has_ntfy_url) {
        if (!is_valid_ntfy_url(patch->ntfy_url)) {
            xSemaphoreGive(s_mutex);
            return ESP_ERR_INVALID_ARG;
        }
        strlcpy(next.ntfy_url, patch->ntfy_url, sizeof(next.ntfy_url));
    }
    if (patch->has_poll_interval_s) {
        next.poll_interval_s = clamp_u32(patch->poll_interval_s,
                                         APP_CONFIG_POLL_INTERVAL_MIN_S,
                                         APP_CONFIG_POLL_INTERVAL_MAX_S);
    }
    if (patch->has_mqtt_enabled) {
        next.mqtt_enabled = patch->mqtt_enabled;
    }
    if (patch->has_mqtt_broker_uri) {
        if (!is_valid_mqtt_uri(patch->mqtt_broker_uri)) {
            xSemaphoreGive(s_mutex);
            return ESP_ERR_INVALID_ARG;
        }
        strlcpy(next.mqtt_broker_uri, patch->mqtt_broker_uri, sizeof(next.mqtt_broker_uri));
    }
    if (patch->has_mqtt_topic) {
        if (!is_valid_mqtt_topic(patch->mqtt_topic)) {
            xSemaphoreGive(s_mutex);
            return ESP_ERR_INVALID_ARG;
        }
        strlcpy(next.mqtt_topic, patch->mqtt_topic, sizeof(next.mqtt_topic));
    }
    if (patch->has_servo_idle_angle) {
        next.servo_idle_angle = clamp_u16(patch->servo_idle_angle,
                                          APP_CONFIG_SERVO_ANGLE_MIN,
                                          APP_CONFIG_SERVO_ANGLE_MAX);
    }
    if (patch->has_servo_press_angle) {
        next.servo_press_angle = clamp_u16(patch->servo_press_angle,
                                           APP_CONFIG_SERVO_ANGLE_MIN,
                                           APP_CONFIG_SERVO_ANGLE_MAX);
    }
    if (patch->has_servo_hold_ms) {
        next.servo_hold_ms = clamp_u16(patch->servo_hold_ms,
                                       APP_CONFIG_SERVO_HOLD_MIN_MS,
                                       APP_CONFIG_SERVO_HOLD_MAX_MS);
    }

    esp_err_t err = save_locked(&next);
    if (err == ESP_OK) {
        s_config = next;
    }
    xSemaphoreGive(s_mutex);
    return err;
}
