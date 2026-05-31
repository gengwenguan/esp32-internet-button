#ifndef APP_CONFIG_H
#define APP_CONFIG_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "esp_err.h"

#define APP_CONFIG_NTFY_URL_MAX_LEN     256
#define APP_CONFIG_MQTT_URI_MAX_LEN     128
#define APP_CONFIG_MQTT_TOPIC_MAX_LEN   128

#define APP_CONFIG_POLL_INTERVAL_MIN_S  1
#define APP_CONFIG_POLL_INTERVAL_MAX_S  3600

#define APP_CONFIG_SERVO_ANGLE_MIN      0
#define APP_CONFIG_SERVO_ANGLE_MAX      180
#define APP_CONFIG_SERVO_HOLD_MIN_MS    0
#define APP_CONFIG_SERVO_HOLD_MAX_MS    5000

typedef struct {
    /* ntfy 长连接订阅（备份方案，默认不启用，main 中也未启动 task） */
    bool     ntfy_enabled;
    char     ntfy_url[APP_CONFIG_NTFY_URL_MAX_LEN];
    uint32_t poll_interval_s;
    /* MQTT 主路径配置 */
    bool     mqtt_enabled;
    char     mqtt_broker_uri[APP_CONFIG_MQTT_URI_MAX_LEN];
    char     mqtt_topic[APP_CONFIG_MQTT_TOPIC_MAX_LEN];
    /* 舵机参数 */
    uint16_t servo_idle_angle;
    uint16_t servo_press_angle;
    uint16_t servo_hold_ms;
} app_config_t;

typedef struct {
    bool has_ntfy_enabled;
    bool ntfy_enabled;
    bool has_ntfy_url;
    char ntfy_url[APP_CONFIG_NTFY_URL_MAX_LEN];
    bool has_poll_interval_s;
    uint32_t poll_interval_s;

    bool has_mqtt_enabled;
    bool mqtt_enabled;
    bool has_mqtt_broker_uri;
    char mqtt_broker_uri[APP_CONFIG_MQTT_URI_MAX_LEN];
    bool has_mqtt_topic;
    char mqtt_topic[APP_CONFIG_MQTT_TOPIC_MAX_LEN];

    bool has_servo_idle_angle;
    uint16_t servo_idle_angle;
    bool has_servo_press_angle;
    uint16_t servo_press_angle;
    bool has_servo_hold_ms;
    uint16_t servo_hold_ms;
} app_config_patch_t;

esp_err_t app_config_init(void);
void      app_config_get(app_config_t *out);
esp_err_t app_config_update(const app_config_patch_t *patch);

#endif // APP_CONFIG_H
