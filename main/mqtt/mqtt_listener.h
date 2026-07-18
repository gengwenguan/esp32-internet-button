#ifndef MQTT_LISTENER_H
#define MQTT_LISTENER_H

#include <stdbool.h>
#include "esp_err.h"

typedef enum {
    MQTT_LISTENER_STOPPED = 0,
    MQTT_LISTENER_WAIT_NETWORK,
    MQTT_LISTENER_CONNECTING,
    MQTT_LISTENER_SUBSCRIBING,
    MQTT_LISTENER_READY,
    MQTT_LISTENER_ERROR,
} mqtt_listener_state_t;

typedef struct {
    mqtt_listener_state_t state;
    bool network_ready;
    int configured_topics;
    int subscribed_topics;
    esp_err_t last_error;
} mqtt_listener_status_t;

/**
 * 启动 MQTT 订阅监听：
 *   连接配置的 broker，订阅各舵机动作的 topic，收到消息即触发对应动作。
 *   broker / topic / 角度等均由 app_config 持久化，可通过 Web 配置页修改，
 *   后台 supervisor 任务发现变化会自动重连并重新订阅。
 */
esp_err_t mqtt_listener_start(void);

/* 配置保存后唤醒 supervisor，立即重建连接/订阅，不等待轮询周期。 */
void mqtt_listener_notify_config_changed(void);
void mqtt_listener_get_status(mqtt_listener_status_t *out);
const char *mqtt_listener_state_name(mqtt_listener_state_t state);

#endif // MQTT_LISTENER_H
