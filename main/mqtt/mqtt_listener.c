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

#include <string.h>
#include <stdlib.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "mqtt_client.h"

static const char *TAG = "mqtt_listener";

/* MQTT QoS 0 即可：触发开门是"宁可漏一次也别多触发"的语义，
 * 公共 broker 也不承诺持久化，QoS 1/2 没有意义。 */
#define MQTT_CLICK_QOS     0

/* 去重窗口：避免极端情况下同一动作被重复触发（例如上层 publisher 重发）。
 * 5 秒既能兜住短抖动，又远短于人按按钮的合理间隔。 */
#define DEDUP_WINDOW_MS    5000

/* 配置轮询间隔：每秒检查一次 app_config，若 broker uri / topic 列表
 * 变化则重启 mqtt 客户端连接。MQTT 自身的连接管理由 esp-mqtt 后台维护。 */
#define CONFIG_POLL_MS     1000

/* 订阅条目总上限：所有舵机的所有动作。 */
#define MAX_TOPICS         (APP_CONFIG_MAX_SERVOS * APP_CONFIG_MAX_ACTIONS)

/* 一条订阅 = 一个动作：topic + 它属于哪个舵机通道 + 目标/静止角度 + 保持时长。
 * 触发所需参数全部内联在此，避免触发热路径再去拷贝庞大的 app_config_t。 */
typedef struct {
    char     topic[APP_CONFIG_MQTT_TOPIC_MAX_LEN];
    int      servo_ch;     /* 所属舵机的通道索引（= servo 数组下标） */
    uint16_t angle;        /* 该动作目标角度 */
    uint16_t idle_angle;   /* 所属舵机的静止角度（回位用） */
    uint16_t hold_ms;
} topic_entry_t;

/* 按舵机通道各自一份去重时间戳：同一舵机短时间内只点一次；
 * 不同舵机互不影响。 */
static int64_t s_last_click_us[APP_CONFIG_MAX_SERVOS] = {0};
static esp_mqtt_client_handle_t s_client = NULL;

/* 当前已生效的 broker 快照，用于和最新 app_config 比较是否变更 */
static char s_active_uri[APP_CONFIG_MQTT_URI_MAX_LEN] = {0};
/* 当前已生效的订阅表（每个 enabled 动作一条），用于订阅与路由。 */
static topic_entry_t s_topics[MAX_TOPICS];
static int s_topic_count = 0;

/* 触发指定舵机的一次动作（带按舵机去重）。
 * 不需要互斥锁——舵机操作内部已是阻塞调用，FreeRTOS 任务调度
 * 保证 click 期间不会被另一任务"插入"另一个 click。
 * 参数全部由调用方从订阅表内联传入，避免在此拷贝庞大的 app_config_t
 * （约 5KB）到栈上——那是之前 main/mqtt 任务栈溢出的根因。 */
static void trigger_action(int servo_ch, uint16_t angle, uint16_t idle_angle,
                           uint16_t hold_ms, const char *src)
{
    if (servo_ch < 0 || servo_ch >= APP_CONFIG_MAX_SERVOS) return;

    int64_t now = esp_timer_get_time();
    if (now - s_last_click_us[servo_ch] < (int64_t)DEDUP_WINDOW_MS * 1000) {
        ESP_LOGI(TAG, "[%s] servo%d duplicate within %dms, skip",
                 src, servo_ch, DEDUP_WINDOW_MS);
        return;
    }
    s_last_click_us[servo_ch] = now;

    ESP_LOGI(TAG, "[%s] servo%d -> angle=%u hold=%u", src, servo_ch, angle, hold_ms);
    /* 转到动作角度，保持 hold_ms，再回该舵机的 idle 角。 */
    servo_click(servo_ch, angle, idle_angle, hold_ms);
}

/* 根据消息 topic 找到对应订阅条目；找不到返回 NULL。 */
static const topic_entry_t *entry_for_topic(const char *topic, int topic_len)
{
    for (int i = 0; i < s_topic_count; i++) {
        if ((int)strlen(s_topics[i].topic) == topic_len &&
            strncmp(s_topics[i].topic, topic, topic_len) == 0) {
            return &s_topics[i];
        }
    }
    return NULL;
}

static void mqtt_event_handler(void *handler_args, esp_event_base_t base,
                               int32_t event_id, void *event_data)
{
    esp_mqtt_event_handle_t event = (esp_mqtt_event_handle_t)event_data;
    esp_mqtt_client_handle_t client = event->client;

    switch ((esp_mqtt_event_id_t)event_id) {
    case MQTT_EVENT_CONNECTED:
        ESP_LOGI(TAG, "Connected to %s", s_active_uri);
        /* 每次重连都要重新订阅所有动作的 topic：MQTT 连接断开后
         * broker 不保留订阅状态（默认 clean_session=true）。 */
        for (int i = 0; i < s_topic_count; i++) {
            esp_mqtt_client_subscribe(client, s_topics[i].topic, MQTT_CLICK_QOS);
        }
        break;

    case MQTT_EVENT_DISCONNECTED:
        ESP_LOGW(TAG, "Disconnected; esp-mqtt will auto-reconnect");
        break;

    case MQTT_EVENT_SUBSCRIBED:
        ESP_LOGI(TAG, "Subscribed (msg_id=%d)", event->msg_id);
        break;

    case MQTT_EVENT_DATA: {
        /* payload 内容不重要——任意一条到达某 topic 的消息都视作触发该动作。 */
        const topic_entry_t *e = entry_for_topic(event->topic, event->topic_len);
        ESP_LOGI(TAG, "Got message: topic=%.*s payload_len=%d -> servo%d",
                 event->topic_len, event->topic, event->data_len,
                 e ? e->servo_ch : -1);
        if (e) {
            trigger_action(e->servo_ch, e->angle, e->idle_angle, e->hold_ms, "mqtt");
        }
        break;
    }

    case MQTT_EVENT_ERROR:
        ESP_LOGW(TAG, "MQTT error event");
        break;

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

/* 用最新配置启动一个 MQTT 客户端，替换旧实例（如果存在）。 */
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
    build_topic_table(cfg, s_topics, &s_topic_count);

    ESP_LOGI(TAG, "Starting MQTT client uri=%s (%d topics)",
             s_active_uri, s_topic_count);
    for (int i = 0; i < s_topic_count; i++) {
        ESP_LOGI(TAG, "  servo%d angle=%u topic=%s",
                 s_topics[i].servo_ch, s_topics[i].angle, s_topics[i].topic);
    }
    return esp_mqtt_client_start(s_client);
}

/* 比较一张已构建好的订阅表与当前生效快照是否一致。 */
static bool table_differs(const topic_entry_t *tbl, int n)
{
    if (n != s_topic_count) return true;
    for (int i = 0; i < n; i++) {
        if (tbl[i].servo_ch   != s_topics[i].servo_ch ||
            tbl[i].angle      != s_topics[i].angle ||
            tbl[i].idle_angle != s_topics[i].idle_angle ||
            tbl[i].hold_ms    != s_topics[i].hold_ms ||
            strcmp(tbl[i].topic, s_topics[i].topic) != 0) {
            return true;
        }
    }
    return false;
}

/* 监控配置变化的轻量级任务：每秒看看 broker uri / 订阅表 / enabled
 * 是否变化，变化则重启 / 停止客户端。
 *
 * cfg（约 5KB）与候选订阅表（约 4KB）都放堆上：本任务栈仅 4096，
 * 放栈上会溢出（多舵机×多动作重构后 app_config_t 显著变大）。 */
static void mqtt_supervisor_task(void *arg)
{
    (void)arg;
    app_config_t *cfg = malloc(sizeof(app_config_t));
    topic_entry_t *cand = malloc(sizeof(topic_entry_t) * MAX_TOPICS);
    if (!cfg || !cand) {
        ESP_LOGE(TAG, "supervisor: out of memory");
        free(cfg);
        free(cand);
        vTaskDelete(NULL);
        return;
    }

    for (;;) {
        app_config_get(cfg);
        int cand_n = 0;
        build_topic_table(cfg, cand, &cand_n);

        bool want_running = cfg->mqtt_enabled &&
                            cfg->mqtt_broker_uri[0] != '\0' &&
                            cand_n > 0;

        bool config_changed =
            strcmp(cfg->mqtt_broker_uri, s_active_uri) != 0 ||
            table_differs(cand, cand_n);

        if (!want_running) {
            if (s_client) {
                ESP_LOGI(TAG, "MQTT disabled, stopping client");
                esp_mqtt_client_stop(s_client);
                esp_mqtt_client_destroy(s_client);
                s_client = NULL;
                s_active_uri[0] = '\0';
                s_topic_count = 0;
            }
        } else if (!s_client || config_changed) {
            ESP_LOGI(TAG, "MQTT (re)config: uri=%s", cfg->mqtt_broker_uri);
            restart_client(cfg);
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
