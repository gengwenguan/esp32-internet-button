/*
 * mqtt_listener: 通过配置的 MQTT broker 接收触发消息。
 *
 * 用 EMQX broker.emqx.io 作为消息通道：国内访问实测延迟 ~270ms 且稳定。
 *
 * 舵机+动作模型：broker 全局共用；每个舵机可挂载多个动作，每个动作有
 * 独立 topic 和目标角度（如同一舵机左转开灯、右转关灯）。收到消息时按
 * topic 路由到 (舵机, 动作)，转到该动作角度保持 hold_ms 再回舵机 idle 角。
 * 配置通过 app_config 持久化，supervisor 任务发现变化会自动重连/重订阅。
 */
#include "mqtt_listener.h"
#include "app_config.h"
#include "servo.h"
#include "wifi_prov.h"

#include <string.h>
#include <stdlib.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"
#include "esp_log.h"
#include "esp_heap_caps.h"
#include "mqtt_client.h"

static const char *TAG = "mqtt_listener";

/* QoS 1 让已建立连接上的命令得到 Broker/客户端确认。客户端仍使用 clean
 * session，避免设备长时间离线后补执行已经过期的物理按键动作。 */
#define MQTT_CLICK_QOS     1

/* 配置轮询间隔：每秒检查一次 app_config，若 broker uri / topic 列表
 * 变化则重启 mqtt 客户端连接。MQTT 自身的连接管理由 esp-mqtt 后台维护。 */
#define CONFIG_POLL_MS     1000
#define MQTT_RETRY_BACKOFF_MS 10000
#define MQTT_CLIENT_TASK_STACK 4096

/* 订阅条目总上限：所有舵机的所有动作。 */
#define MAX_TOPICS         (APP_CONFIG_MAX_SERVOS * APP_CONFIG_MAX_ACTIONS)
#define RECENT_MSG_ID_COUNT 8
/* MQTT SUBSCRIBE 每个过滤器需要 2 字节长度、topic、1 字节 QoS，
 * 再预留固定头空间。默认 1KB 不足以容纳 32 个最长 topic。 */
#define MQTT_SUBSCRIBE_OUT_BUFFER \
    (32 + MAX_TOPICS * (APP_CONFIG_MQTT_TOPIC_MAX_LEN + 3))

/* 一条订阅 = 一个动作：topic + 它属于哪个舵机通道 + 目标/静止角度 + 保持时长。
 * 触发所需参数全部内联在此，避免触发热路径再去拷贝庞大的 app_config_t。 */
typedef struct {
    char     topic[APP_CONFIG_MQTT_TOPIC_MAX_LEN];
    int      servo_ch;     /* 所属舵机的通道索引（= servo 数组下标） */
    uint16_t angle;        /* 该动作目标角度 */
    uint16_t idle_angle;   /* 所属舵机的静止角度（回位用） */
    uint16_t hold_ms;
    uint16_t recent_msg_ids[RECENT_MSG_ID_COUNT];
    uint8_t  recent_msg_count;
    uint8_t  recent_msg_next;
} topic_entry_t;

static esp_mqtt_client_handle_t s_client = NULL;
static bool s_client_started = false;
static int s_subscribe_msg_id = -1;
static TaskHandle_t s_supervisor_task = NULL;

/* 当前已生效的 broker 快照，用于和最新 app_config 比较是否变更 */
static char s_active_uri[APP_CONFIG_MQTT_URI_MAX_LEN] = {0};
/* 当前已生效的订阅表（每个 enabled 动作一条），用于订阅与路由。 */
static topic_entry_t s_topics[MAX_TOPICS];
static int s_topic_count = 0;

static SemaphoreHandle_t s_status_mutex;
static mqtt_listener_status_t s_status = {
    .state = MQTT_LISTENER_STOPPED,
};

static void status_set_context(bool network_ready, int configured_topics)
{
    if (s_status_mutex) xSemaphoreTake(s_status_mutex, portMAX_DELAY);
    s_status.configured_topics = configured_topics;
    s_status.network_ready = network_ready;
    if (s_status_mutex) xSemaphoreGive(s_status_mutex);
}

static void status_set_state(mqtt_listener_state_t state, esp_err_t last_error,
                             int subscribed_topics)
{
    if (s_status_mutex) xSemaphoreTake(s_status_mutex, portMAX_DELAY);
    s_status.state = state;
    if (last_error != ESP_OK ||
        state == MQTT_LISTENER_READY ||
        state == MQTT_LISTENER_STOPPED) {
        s_status.last_error = last_error;
    }
    s_status.subscribed_topics = subscribed_topics;
    if (s_status_mutex) xSemaphoreGive(s_status_mutex);
}

static bool status_is_ready(void)
{
    bool ready;
    if (s_status_mutex) xSemaphoreTake(s_status_mutex, portMAX_DELAY);
    ready = s_status.state == MQTT_LISTENER_READY;
    if (s_status_mutex) xSemaphoreGive(s_status_mutex);
    return ready;
}

static mqtt_listener_state_t status_get_state(void)
{
    mqtt_listener_state_t state;
    if (s_status_mutex) xSemaphoreTake(s_status_mutex, portMAX_DELAY);
    state = s_status.state;
    if (s_status_mutex) xSemaphoreGive(s_status_mutex);
    return state;
}

void mqtt_listener_get_status(mqtt_listener_status_t *out)
{
    if (!out) return;
    if (s_status_mutex) xSemaphoreTake(s_status_mutex, portMAX_DELAY);
    *out = s_status;
    if (s_status_mutex) xSemaphoreGive(s_status_mutex);
}

const char *mqtt_listener_state_name(mqtt_listener_state_t state)
{
    switch (state) {
    case MQTT_LISTENER_STOPPED:      return "stopped";
    case MQTT_LISTENER_WAIT_NETWORK: return "wait_network";
    case MQTT_LISTENER_CONNECTING:   return "connecting";
    case MQTT_LISTENER_SUBSCRIBING:  return "subscribing";
    case MQTT_LISTENER_READY:        return "ready";
    case MQTT_LISTENER_ERROR:        return "error";
    default:                         return "unknown";
    }
}

void mqtt_listener_notify_config_changed(void)
{
    if (!s_supervisor_task) return;
    status_set_state(MQTT_LISTENER_CONNECTING, ESP_OK, 0);
    xTaskNotifyGive(s_supervisor_task);
}

/* 网络回调里只入队，舵机等待由每通道独立 worker 执行。 */
static void trigger_action(int servo_ch, uint16_t angle, uint16_t idle_angle,
                           uint16_t hold_ms, const char *src)
{
    ESP_LOGI(TAG, "[%s] servo%d -> angle=%u hold=%u", src, servo_ch, angle, hold_ms);
    esp_err_t err = servo_click_async(servo_ch, angle, idle_angle, hold_ms);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "[%s] enqueue servo%d failed: %s",
                 src, servo_ch, esp_err_to_name(err));
    }
}

/* 根据消息 topic 找到对应订阅条目；找不到返回 NULL。 */
static topic_entry_t *entry_for_topic(const char *topic, int topic_len)
{
    if (!topic || topic_len <= 0) return NULL;
    for (int i = 0; i < s_topic_count; i++) {
        if ((int)strlen(s_topics[i].topic) == topic_len &&
            strncmp(s_topics[i].topic, topic, topic_len) == 0) {
            return &s_topics[i];
        }
    }
    return NULL;
}

static bool entry_has_msg_id(const topic_entry_t *entry, uint16_t msg_id)
{
    for (uint8_t i = 0; i < entry->recent_msg_count; i++) {
        if (entry->recent_msg_ids[i] == msg_id) return true;
    }
    return false;
}

static void entry_remember_msg_id(topic_entry_t *entry, uint16_t msg_id)
{
    entry->recent_msg_ids[entry->recent_msg_next] = msg_id;
    entry->recent_msg_next =
        (uint8_t)((entry->recent_msg_next + 1) % RECENT_MSG_ID_COUNT);
    if (entry->recent_msg_count < RECENT_MSG_ID_COUNT) {
        entry->recent_msg_count++;
    }
}

static void mqtt_event_handler(void *handler_args, esp_event_base_t base,
                               int32_t event_id, void *event_data)
{
    esp_mqtt_event_handle_t event = (esp_mqtt_event_handle_t)event_data;
    esp_mqtt_client_handle_t client = event->client;

    switch ((esp_mqtt_event_id_t)event_id) {
    case MQTT_EVENT_CONNECTED: {
        ESP_LOGI(TAG, "Connected to %s", s_active_uri);
        status_set_state(MQTT_LISTENER_SUBSCRIBING, ESP_OK, 0);

        esp_mqtt_topic_t topics[MAX_TOPICS];
        for (int i = 0; i < s_topic_count; i++) {
            topics[i].filter = s_topics[i].topic;
            topics[i].qos = MQTT_CLICK_QOS;
        }
        s_subscribe_msg_id =
            esp_mqtt_client_subscribe_multiple(client, topics, s_topic_count);
        if (s_subscribe_msg_id < 0) {
            ESP_LOGE(TAG, "Subscribe request failed: %d", s_subscribe_msg_id);
            status_set_state(MQTT_LISTENER_ERROR, ESP_FAIL, 0);
            esp_mqtt_client_disconnect(client);
        }
        break;
    }

    case MQTT_EVENT_DISCONNECTED:
        ESP_LOGW(TAG, "Disconnected; esp-mqtt will auto-reconnect");
        if (status_get_state() != MQTT_LISTENER_ERROR) {
            status_set_state(wifi_prov_sta_has_ip()
                                 ? MQTT_LISTENER_CONNECTING
                                 : MQTT_LISTENER_WAIT_NETWORK,
                             ESP_OK, 0);
        }
        break;

    case MQTT_EVENT_SUBSCRIBED: {
        bool accepted = event->msg_id == s_subscribe_msg_id &&
                        event->data_len == s_topic_count &&
                        event->error_handle &&
                        event->error_handle->error_type == MQTT_ERROR_TYPE_NONE;
        for (int i = 0; accepted && i < event->data_len; i++) {
            if ((uint8_t)event->data[i] >= 0x80) accepted = false;
        }

        if (!accepted) {
            ESP_LOGE(TAG, "SUBACK rejected: msg_id=%d expected=%d topics=%d/%d",
                     event->msg_id, s_subscribe_msg_id,
                     event->data_len, s_topic_count);
            status_set_state(MQTT_LISTENER_ERROR, ESP_FAIL, 0);
            esp_mqtt_client_disconnect(client);
            break;
        }

        ESP_LOGI(TAG, "All %d topics subscribed (msg_id=%d)",
                 s_topic_count, event->msg_id);
        status_set_state(MQTT_LISTENER_READY, ESP_OK, s_topic_count);
        break;
    }

    case MQTT_EVENT_DATA: {
        /* 大 payload 会产生多个 DATA 事件，只有首片包含 topic。 */
        if (event->current_data_offset != 0 || !status_is_ready()) break;

        topic_entry_t *e = entry_for_topic(event->topic, event->topic_len);
        ESP_LOGI(TAG, "Got message: topic=%.*s payload_len=%d -> servo%d",
                 event->topic_len, event->topic, event->data_len,
                 e ? e->servo_ch : -1);
        if (!e) break;

        /* retained 命令可能在数小时后重连时被执行，不适合物理按键语义。 */
        if (event->retain) {
            ESP_LOGW(TAG, "Ignore retained command on topic=%.*s",
                     event->topic_len, event->topic);
            break;
        }

        /* 只过滤 MQTT 明确标记的 QoS 重传，不再按时间窗误杀正常连续动作。 */
        if (event->qos > 0 && event->dup &&
            entry_has_msg_id(e, (uint16_t)event->msg_id)) {
            ESP_LOGI(TAG, "Ignore MQTT duplicate msg_id=%d topic=%.*s",
                     event->msg_id, event->topic_len, event->topic);
            break;
        }
        if (event->qos > 0) {
            entry_remember_msg_id(e, (uint16_t)event->msg_id);
        }

        trigger_action(e->servo_ch, e->angle, e->idle_angle, e->hold_ms, "mqtt");
        break;
    }

    case MQTT_EVENT_ERROR: {
        esp_err_t err = ESP_FAIL;
        if (event->error_handle) {
            if (event->error_handle->esp_tls_last_esp_err != ESP_OK) {
                err = event->error_handle->esp_tls_last_esp_err;
            }
            ESP_LOGE(TAG,
                     "MQTT error type=%d tls=%s stack=0x%x verify=0x%x "
                     "connack=%d sock_errno=%d",
                     event->error_handle->error_type,
                     esp_err_to_name(event->error_handle->esp_tls_last_esp_err),
                     (unsigned int)event->error_handle->esp_tls_stack_err,
                     (unsigned int)event->error_handle->esp_tls_cert_verify_flags,
                     event->error_handle->connect_return_code,
                     event->error_handle->esp_transport_sock_errno);
        } else {
            ESP_LOGE(TAG, "MQTT error event without details");
        }
        status_set_state(MQTT_LISTENER_ERROR, err, 0);
        break;
    }

    default:
        break;
    }
}

/* 把当前配置里所有 enabled 舵机的 enabled 动作展开成扁平订阅表。 */
static void build_topic_table(const app_config_t *cfg, topic_entry_t *out, int *out_count)
{
    int n = 0;
    for (int i = 0; i < cfg->servo_count && i < APP_CONFIG_MAX_SERVOS; i++) {
        const servo_cfg_t *s = &cfg->servos[i];
        if (!s->enabled) continue;
        for (int a = 0; a < s->action_count && n < MAX_TOPICS; a++) {
            const action_cfg_t *act = &s->actions[a];
            if (!act->enabled || act->mqtt_topic[0] == '\0') continue;
            memset(&out[n], 0, sizeof(out[n]));
            strlcpy(out[n].topic, act->mqtt_topic, sizeof(out[n].topic));
            out[n].servo_ch   = i;
            out[n].angle      = act->angle;
            out[n].idle_angle = s->idle_angle;
            out[n].hold_ms    = act->hold_ms;
            n++;
        }
    }
    *out_count = n;
}

static void clear_active_config(void)
{
    s_active_uri[0] = '\0';
    s_topic_count = 0;
    s_subscribe_msg_id = -1;
}

static esp_err_t stop_and_destroy_client(void)
{
    if (!s_client) return ESP_OK;

    if (s_client_started) {
        esp_err_t err = esp_mqtt_client_stop(s_client);
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "esp_mqtt_client_stop failed: %s", esp_err_to_name(err));
            return err;
        }
        s_client_started = false;
    }

    esp_err_t err = esp_mqtt_client_destroy(s_client);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "esp_mqtt_client_destroy failed: %s", esp_err_to_name(err));
        return err;
    }
    s_client = NULL;
    clear_active_config();
    return ESP_OK;
}

/* 用最新配置启动一个 MQTT 客户端，替换旧实例（如果存在）。 */
static esp_err_t restart_client(const app_config_t *cfg)
{
    esp_err_t err = stop_and_destroy_client();
    if (err != ESP_OK) {
        status_set_state(MQTT_LISTENER_ERROR, err, 0);
        return err;
    }

    esp_mqtt_client_config_t mc = {
        .broker.address.uri = cfg->mqtt_broker_uri,
        .session.keepalive = 30,
        .network.reconnect_timeout_ms = 2000,
        .buffer.out_size = MQTT_SUBSCRIBE_OUT_BUFFER,
        .task.stack_size = MQTT_CLIENT_TASK_STACK,
    };

    esp_mqtt_client_handle_t client = esp_mqtt_client_init(&mc);
    if (!client) {
        ESP_LOGE(TAG, "esp_mqtt_client_init failed");
        status_set_state(MQTT_LISTENER_ERROR, ESP_ERR_NO_MEM, 0);
        return ESP_FAIL;
    }

    err = esp_mqtt_client_register_event(
        client, ESP_EVENT_ANY_ID, mqtt_event_handler, NULL);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "register_event failed: %s", esp_err_to_name(err));
        esp_mqtt_client_destroy(client);
        status_set_state(MQTT_LISTENER_ERROR, err, 0);
        return err;
    }

    strlcpy(s_active_uri, cfg->mqtt_broker_uri, sizeof(s_active_uri));
    build_topic_table(cfg, s_topics, &s_topic_count);
    s_subscribe_msg_id = -1;
    s_client = client;

    ESP_LOGI(TAG, "Starting MQTT client uri=%s (%d topics)",
             s_active_uri, s_topic_count);
    for (int i = 0; i < s_topic_count; i++) {
        ESP_LOGI(TAG, "  servo%d angle=%u topic=%s",
                 s_topics[i].servo_ch, s_topics[i].angle, s_topics[i].topic);
    }

    status_set_state(MQTT_LISTENER_CONNECTING, ESP_OK, 0);
    // #region debug-point C:heap-before-mqtt-task
    ESP_LOGI(TAG, "[DEBUG] MQTT task start: internal_free=%u largest=%u stack=%u",
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT),
             (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT),
             (unsigned)MQTT_CLIENT_TASK_STACK);
    // #endregion
    err = esp_mqtt_client_start(s_client);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "esp_mqtt_client_start failed: %s", esp_err_to_name(err));
        esp_mqtt_client_destroy(s_client); /* start 失败时 MQTT task 尚未运行 */
        s_client = NULL;
        s_client_started = false;
        clear_active_config();
        status_set_state(MQTT_LISTENER_ERROR, err, 0);
        return err;
    }
    s_client_started = true;
    return ESP_OK;
}

/* 直接比较 app_config 与当前订阅快照，避免常驻一份 MAX_TOPICS 候选表。 */
static bool config_topics_differ(const app_config_t *cfg, int *configured_count)
{
    int n = 0;
    bool differs = false;
    for (int i = 0; i < cfg->servo_count && i < APP_CONFIG_MAX_SERVOS; i++) {
        const servo_cfg_t *servo = &cfg->servos[i];
        if (!servo->enabled) continue;
        for (int a = 0; a < servo->action_count && n < MAX_TOPICS; a++) {
            const action_cfg_t *action = &servo->actions[a];
            if (!action->enabled || action->mqtt_topic[0] == '\0') continue;

            if (n >= s_topic_count) {
                differs = true;
            } else {
                const topic_entry_t *active = &s_topics[n];
                if (active->servo_ch != i ||
                    active->angle != action->angle ||
                    active->idle_angle != servo->idle_angle ||
                    active->hold_ms != action->hold_ms ||
                    strcmp(active->topic, action->mqtt_topic) != 0) {
                    differs = true;
                }
            }
            n++;
        }
    }
    *configured_count = n;
    return differs || n != s_topic_count;
}

/* 监控配置变化的轻量级任务：每秒看看 broker uri / 订阅表 / enabled
 * 是否变化，变化则重启 / 停止客户端。
 *
 * cfg 放堆上；订阅差异直接与 s_topics 比较，避免再分配候选表。 */
static void mqtt_supervisor_task(void *arg)
{
    (void)arg;
    app_config_t *cfg = malloc(sizeof(app_config_t));
    if (!cfg) {
        ESP_LOGE(TAG, "supervisor: out of memory");
        status_set_state(MQTT_LISTENER_ERROR, ESP_ERR_NO_MEM, 0);
        free(cfg);
        s_supervisor_task = NULL;
        vTaskDelete(NULL);
        return;
    }

    bool previous_network_ready = false;
    for (;;) {
        uint32_t wait_ms = CONFIG_POLL_MS;
        app_config_get(cfg);
        int cand_n = 0;
        bool topics_changed = config_topics_differ(cfg, &cand_n);
        bool network_ready = wifi_prov_sta_has_ip();
        status_set_context(network_ready, cand_n);

        bool want_running = cfg->mqtt_enabled &&
                            cfg->mqtt_broker_uri[0] != '\0' &&
                            cand_n > 0;

        bool config_changed =
            strcmp(cfg->mqtt_broker_uri, s_active_uri) != 0 ||
            topics_changed;

        if (!want_running) {
            if (s_client) {
                ESP_LOGI(TAG, "MQTT disabled, stopping client");
                esp_err_t err = stop_and_destroy_client();
                if (err != ESP_OK) {
                    status_set_state(MQTT_LISTENER_ERROR, err, 0);
                }
            }
            if (!s_client) {
                status_set_state(MQTT_LISTENER_STOPPED, ESP_OK, 0);
            }
        } else if (!network_ready) {
            status_set_state(MQTT_LISTENER_WAIT_NETWORK, ESP_OK, 0);
        } else if (!s_client || config_changed) {
            ESP_LOGI(TAG, "MQTT (re)config: uri=%s", cfg->mqtt_broker_uri);
            if (restart_client(cfg) != ESP_OK) {
                wait_ms = MQTT_RETRY_BACKOFF_MS;
            }
        } else if (!previous_network_ready) {
            /* Wi-Fi 恢复后跳过 esp-mqtt 默认重连等待，立即尝试恢复。 */
            if (esp_mqtt_client_reconnect(s_client) == ESP_OK) {
                ESP_LOGI(TAG, "Wi-Fi recovered, requested immediate MQTT reconnect");
                status_set_state(MQTT_LISTENER_CONNECTING, ESP_OK, 0);
            }
        }

        previous_network_ready = network_ready;
        ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(wait_ms));
    }
}

esp_err_t mqtt_listener_start(void)
{
    if (s_status_mutex) return ESP_ERR_INVALID_STATE;
    s_status_mutex = xSemaphoreCreateMutex();
    if (!s_status_mutex) return ESP_ERR_NO_MEM;

    /* esp-mqtt 自身有后台任务管理连接 / 重连 / 心跳，
     * 这里再起一个轻量 supervisor 用来响应 Web 配置变化即可。 */
    BaseType_t ok = xTaskCreate(mqtt_supervisor_task, "mqtt_sup",
                                3072, NULL, 4, &s_supervisor_task);
    if (ok != pdPASS) {
        s_supervisor_task = NULL;
        vSemaphoreDelete(s_status_mutex);
        s_status_mutex = NULL;
        return ESP_FAIL;
    }
    return ESP_OK;
}
