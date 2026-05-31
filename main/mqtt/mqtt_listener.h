#ifndef MQTT_LISTENER_H
#define MQTT_LISTENER_H

#include "esp_err.h"

/**
 * 启动 MQTT 订阅监听：
 *   连接公共 broker，订阅指定 topic，收到任意消息即触发舵机点击。
 *   与 ntfy_poller 并行运行：哪条路径先送达消息，就由哪条触发；
 *   两路同时到达时通过短时间窗去重，避免连续两次点击。
 *
 * 当前 broker / topic 在 mqtt_listener.c 顶部以宏形式硬编码，
 * 后续若要走配网页可改成 app_config 字段。
 */
esp_err_t mqtt_listener_start(void);

#endif // MQTT_LISTENER_H
