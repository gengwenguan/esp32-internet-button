/*
 * mqtt_listener: 通过配置的 MQTT broker 接收触发消息。
 *
 * 设计动机：CMCC ↔ ntfy.sh (Hetzner) 的国际链路被运营商出口 DPI
 * 整形（参见 ntfy_poller.c 注释），单条 idle TCP 长连接的下行小包
 * 经常出现 180~270s 的批量延迟。而 EMQX broker.emqx.io 在国内访问
 * 实测延迟 ~270ms 且行为稳定，因此用 MQTT 作为主路径。ntfy 代码保留
 * 在仓库中作为冗余备份方案，默认 main 不再启动。
 *
 * Broker URI 与 topic 通过 app_config 持久化，运行时可通过 Web 配置页
 * 修改；启动时若发现配置变化会自动重连。
 */
#include "mqtt_listener.h"
#include "app_config.h"
#include "servo.h"

#include <string.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "mqtt_client.h"

static const char *TAG = "mqtt_listener";

/* MQTT QoS 0 即可：触发开门是"宁可漏一次也别多触发"的语义，
 * 公共 broker 也不承诺持久化，QoS 1/2 没有意义。 */
#define MQTT_CLICK_QOS     0

/* 去重窗口：避免极端情况下同一动作被重复触发（例如 ntfy 路径同时启用时，
 * 或者上层 publisher 重发）。5 秒既能兜住短抖动，又远短于人按按钮的合理间隔。 */
#define DEDUP_WINDOW_MS    5000

/* 配置轮询间隔：每秒检查一次 app_config，若 broker uri / topic 变化
 * 则重启 mqtt 客户端连接。MQTT 自身的连接管理由 esp-mqtt 后台维护。 */
#define CONFIG_POLL_MS     1000

static int64_t s_last_click_us = 0;
static esp_mqtt_client_handle_t s_client = NULL;
/* 当前已生效的 broker / topic 快照，用于和最新 app_config 比较是否变更 */
static char s_active_uri[APP_CONFIG_MQTT_URI_MAX_LEN]   = {0};
static char s_active_topic[APP_CONFIG_MQTT_TOPIC_MAX_LEN] = {0};

/* 与备份 ntfy 路径共用 servo_click 时仅靠时间窗去重；
 * 不需要互斥锁——舵机操作内部已是阻塞调用，FreeRTOS 任务调度
 * 保证 click 期间不会被另一任务"插入"另一个 click。 */
static void try_trigger_click(const char *src)
{
    int64_t now = esp_timer_get_time();
    if (now - s_last_click_us < (int64_t)DEDUP_WINDOW_MS * 1000) {
        ESP_LOGI(TAG, "[%s] duplicate within %dms, skip",
                 src, DEDUP_WINDOW_MS);
        return;
    }
    s_last_click_us = now;

    app_config_t cfg;
    app_config_get(&cfg);
    ESP_LOGI(TAG, "[%s] trigger click", src);
    servo_click(cfg.servo_press_angle,
                cfg.servo_idle_angle,
                cfg.servo_hold_ms);
}

/* 公开给 ntfy_poller 复用的"统一触发入口"。
 * 这里不放头文件里——只在 ntfy_poller.c 内部 extern 声明使用，
 * 避免在 .h 里暴露内部细节。 */
void mqtt_listener_external_trigger(const char *src)
{
    try_trigger_click(src);
}

static void mqtt_event_handler(void *handler_args, esp_event_base_t base,
                               int32_t event_id, void *event_data)
{
    esp_mqtt_event_handle_t event = (esp_mqtt_event_handle_t)event_data;
    esp_mqtt_client_handle_t client = event->client;

    switch ((esp_mqtt_event_id_t)event_id) {
    case MQTT_EVENT_CONNECTED:
        ESP_LOGI(TAG, "Connected to %s", s_active_uri);
        /* 每次重连都要重新订阅：MQTT 连接断开后 broker 不保留订阅状态
         * （除非 clean_session=false，但默认就是 true）。 */
        if (s_active_topic[0]) {
            esp_mqtt_client_subscribe(client, s_active_topic, MQTT_CLICK_QOS);
        }
        break;

    case MQTT_EVENT_DISCONNECTED:
        ESP_LOGW(TAG, "Disconnected; esp-mqtt will auto-reconnect");
        break;

    case MQTT_EVENT_SUBSCRIBED:
        ESP_LOGI(TAG, "Subscribed: topic=%s qos=%d",
                 s_active_topic, MQTT_CLICK_QOS);
        break;

    case MQTT_EVENT_DATA:
        /* payload 内容不重要——任意一条到达 topic 的消息都视作"按一下"。
         * 这样发送端可以只 publish 一个空字节 / "1" / 时间戳，都能工作。 */
        ESP_LOGI(TAG, "Got message: topic=%.*s payload_len=%d",
                 event->topic_len, event->topic, event->data_len);
        try_trigger_click("mqtt");
        break;

    case MQTT_EVENT_ERROR:
        ESP_LOGW(TAG, "MQTT error event");
        break;

    default:
        break;
    }
}

/* 用最新配置启动一个 MQTT 客户端，替换旧实例（如果存在）。
 * 调用者保证 cfg 有效（uri / topic 非空）。 */
static esp_err_t restart_client(const app_config_t *cfg)
{
    if (s_client) {
        esp_mqtt_client_stop(s_client);
        esp_mqtt_client_destroy(s_client);
        s_client = NULL;
    }

    esp_mqtt_client_config_t mc = {
        .broker.address.uri = cfg->mqtt_broker_uri,
        /* keepalive 默认 120s，对国内 broker 足够；CMCC NAT 会话
         * 表项一般 5min 以上不会清理，保持默认即可。 */
    };

    s_client = esp_mqtt_client_init(&mc);
    if (!s_client) {
        ESP_LOGE(TAG, "esp_mqtt_client_init failed");
        return ESP_FAIL;
    }

    esp_err_t err = esp_mqtt_client_register_event(
        s_client, ESP_EVENT_ANY_ID, mqtt_event_handler, NULL);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "register_event failed: %s", esp_err_to_name(err));
        return err;
    }

    strlcpy(s_active_uri, cfg->mqtt_broker_uri, sizeof(s_active_uri));
    strlcpy(s_active_topic, cfg->mqtt_topic, sizeof(s_active_topic));

    ESP_LOGI(TAG, "Starting MQTT client uri=%s topic=%s",
             s_active_uri, s_active_topic);
    return esp_mqtt_client_start(s_client);
}

/* 监控配置变化的轻量级任务：每秒看看 broker uri / topic / enabled
 * 是否变化，变化则重启 / 停止客户端。 */
static void mqtt_supervisor_task(void *arg)
{
    (void)arg;
    for (;;) {
        app_config_t cfg;
        app_config_get(&cfg);

        bool want_running = cfg.mqtt_enabled &&
                            cfg.mqtt_broker_uri[0] != '\0' &&
                            cfg.mqtt_topic[0]      != '\0';

        bool config_changed =
            strcmp(cfg.mqtt_broker_uri, s_active_uri)   != 0 ||
            strcmp(cfg.mqtt_topic,      s_active_topic) != 0;

        if (!want_running) {
            if (s_client) {
                ESP_LOGI(TAG, "MQTT disabled, stopping client");
                esp_mqtt_client_stop(s_client);
                esp_mqtt_client_destroy(s_client);
                s_client = NULL;
                s_active_uri[0] = '\0';
                s_active_topic[0] = '\0';
            }
        } else if (!s_client || config_changed) {
            ESP_LOGI(TAG, "MQTT (re)config: uri=%s topic=%s",
                     cfg.mqtt_broker_uri, cfg.mqtt_topic);
            restart_client(&cfg);
        }

        vTaskDelay(pdMS_TO_TICKS(CONFIG_POLL_MS));
    }
}

esp_err_t mqtt_listener_start(void)
{
    /* esp-mqtt 自身有后台任务管理连接 / 重连 / 心跳，
     * 这里再起一个轻量 supervisor 用来响应 Web 配置变化即可。 */
    BaseType_t ok = xTaskCreate(mqtt_supervisor_task, "mqtt_sup",
                                4096, NULL, 4, NULL);
    return ok == pdPASS ? ESP_OK : ESP_FAIL;
}
