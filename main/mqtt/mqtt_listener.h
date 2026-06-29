#ifndef MQTT_LISTENER_H
#define MQTT_LISTENER_H

#include "esp_err.h"

/**
 * 启动 MQTT 订阅监听：
 *   连接配置的 broker，订阅各舵机动作的 topic，收到消息即触发对应动作。
 *   broker / topic / 角度等均由 app_config 持久化，可通过 Web 配置页修改，
 *   后台 supervisor 任务发现变化会自动重连并重新订阅。
 */
esp_err_t mqtt_listener_start(void);

#endif // MQTT_LISTENER_H
