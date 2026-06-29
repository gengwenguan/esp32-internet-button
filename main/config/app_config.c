#include "app_config.h"
#include <string.h>
#include <stdlib.h>
#include "esp_log.h"
#include "nvs.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"

static const char *TAG = "app_config";

#define APP_CONFIG_NS         "app_cfg"
#define KEY_MQTT_ENABLED      "mqtt_en"
#define KEY_MQTT_BROKER       "mqtt_uri"
#define KEY_SERVO_COUNT       "sv_cnt"
#define KEY_SERVO_BLOB        "sv_blob"   /* servo_cfg_t[servo_count] */

/* MQTT 默认值：连 EMQX 公共 broker，topic 后缀建议改成自己生成的随机串。
 * 公共 broker 没有鉴权，topic 名就是事实上的"密码"，越长越好。 */
#define DEFAULT_MQTT_URI      "mqtt://broker.emqx.io:1883"
#define DEFAULT_ACT_TOPIC     "geng-door-open-d8f3a1c9b7/click"
#define DEFAULT_SERVO_GPIO    13
#define DEFAULT_SERVO_IDLE    90
#define DEFAULT_ACT_ANGLE     60
#define DEFAULT_ACT_HOLD      150

static app_config_t s_config = {
    .mqtt_enabled      = true,
    .mqtt_broker_uri   = DEFAULT_MQTT_URI,
    .servo_count       = 1,
    .servos = {
        {
            .enabled      = true,
            .gpio         = DEFAULT_SERVO_GPIO,
            .idle_angle   = DEFAULT_SERVO_IDLE,
            .action_count = 1,
            .actions = {
                {
                    .enabled    = true,
                    .angle      = DEFAULT_ACT_ANGLE,
                    .hold_ms    = DEFAULT_ACT_HOLD,
                    .mqtt_topic = DEFAULT_ACT_TOPIC,
                },
            },
        },
    },
};
static SemaphoreHandle_t s_mutex;

static uint16_t clamp_u16(uint16_t v, uint16_t lo, uint16_t hi)
{
    if (v < lo) return lo;
    if (v > hi) return hi;
    return v;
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

/* 夹紧单个舵机内所有动作的数值字段（角度 / 保持时长）。 */
static void clamp_servo(servo_cfg_t *s)
{
    s->idle_angle = clamp_u16(s->idle_angle, APP_CONFIG_SERVO_ANGLE_MIN,
                              APP_CONFIG_SERVO_ANGLE_MAX);
    if (s->action_count > APP_CONFIG_MAX_ACTIONS) {
        s->action_count = APP_CONFIG_MAX_ACTIONS;
    }
    for (uint8_t a = 0; a < s->action_count; a++) {
        s->actions[a].angle   = clamp_u16(s->actions[a].angle,
                                          APP_CONFIG_SERVO_ANGLE_MIN,
                                          APP_CONFIG_SERVO_ANGLE_MAX);
        s->actions[a].hold_ms = clamp_u16(s->actions[a].hold_ms,
                                          APP_CONFIG_SERVO_HOLD_MIN_MS,
                                          APP_CONFIG_SERVO_HOLD_MAX_MS);
    }
}

/* 校验整组舵机：
 *  - 数量上限
 *  - 每个 enabled 舵机的 GPIO 在白名单内
 *  - enabled 舵机间 GPIO 不可重复（同引脚不能驱动两路舵机）
 *  - 每个 enabled 舵机至少 1 个动作，动作数不超上限
 *  - 所有 enabled 舵机的 enabled 动作 topic 合法，且全局唯一
 *    （否则一条消息无法确定路由到哪个动作）
 * 注意：同一舵机内不同动作允许角度相同/不同——这正是"开/关到不同角度"的需求。 */
static bool validate_servos(const servo_cfg_t *servos, uint8_t count)
{
    if (count > APP_CONFIG_MAX_SERVOS) return false;

    for (uint8_t i = 0; i < count; i++) {
        const servo_cfg_t *s = &servos[i];
        if (!s->enabled) continue;

        if (!servo_gpio_is_allowed(s->gpio)) {
            ESP_LOGW(TAG, "servo[%u] gpio %u not allowed", i, s->gpio);
            return false;
        }
        if (s->action_count == 0 || s->action_count > APP_CONFIG_MAX_ACTIONS) {
            ESP_LOGW(TAG, "servo[%u] bad action_count %u", i, s->action_count);
            return false;
        }
        /* 舵机间 GPIO 去重 */
        for (uint8_t j = i + 1; j < count; j++) {
            if (servos[j].enabled && servos[j].gpio == s->gpio) {
                ESP_LOGW(TAG, "servo[%u] and [%u] share gpio %u", i, j, s->gpio);
                return false;
            }
        }
        /* 每个 enabled 动作的 topic 合法 */
        for (uint8_t a = 0; a < s->action_count; a++) {
            if (!s->actions[a].enabled) continue;
            if (!is_valid_mqtt_topic(s->actions[a].mqtt_topic)) {
                ESP_LOGW(TAG, "servo[%u] action[%u] invalid topic", i, a);
                return false;
            }
        }
    }

    /* 跨舵机/跨动作的 topic 全局唯一性校验：两个动作不能共用同一 topic，
     * 否则收到消息时无法确定该触发哪个。 */
    for (uint8_t i = 0; i < count; i++) {
        if (!servos[i].enabled) continue;
        for (uint8_t a = 0; a < servos[i].action_count; a++) {
            if (!servos[i].actions[a].enabled) continue;
            const char *ta = servos[i].actions[a].mqtt_topic;
            for (uint8_t j = i; j < count; j++) {
                if (!servos[j].enabled) continue;
                for (uint8_t b = (j == i ? a + 1 : 0); b < servos[j].action_count; b++) {
                    if (!servos[j].actions[b].enabled) continue;
                    if (strcmp(ta, servos[j].actions[b].mqtt_topic) == 0) {
                        ESP_LOGW(TAG, "duplicate topic '%s' across actions", ta);
                        return false;
                    }
                }
            }
        }
    }
    return true;
}

static esp_err_t save_locked(const app_config_t *cfg)
{
    nvs_handle_t handle;
    esp_err_t err = nvs_open(APP_CONFIG_NS, NVS_READWRITE, &handle);
    if (err != ESP_OK) return err;

    err = nvs_set_u8(handle, KEY_MQTT_ENABLED, cfg->mqtt_enabled ? 1 : 0);
    if (err == ESP_OK) err = nvs_set_str(handle, KEY_MQTT_BROKER, cfg->mqtt_broker_uri);
    if (err == ESP_OK) err = nvs_set_u8(handle, KEY_SERVO_COUNT, cfg->servo_count);
    if (err == ESP_OK) err = nvs_set_blob(handle, KEY_SERVO_BLOB, cfg->servos,
                                          sizeof(servo_cfg_t) * cfg->servo_count);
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
        if (nvs_get_u8(handle, KEY_MQTT_ENABLED, &u8) == ESP_OK) {
            s_config.mqtt_enabled = u8 != 0;
        }

        size_t mqtt_uri_len = sizeof(s_config.mqtt_broker_uri);
        if (nvs_get_str(handle, KEY_MQTT_BROKER, s_config.mqtt_broker_uri, &mqtt_uri_len) != ESP_OK ||
            !is_valid_mqtt_uri(s_config.mqtt_broker_uri)) {
            strlcpy(s_config.mqtt_broker_uri, DEFAULT_MQTT_URI, sizeof(s_config.mqtt_broker_uri));
        }

        /* 读取舵机列表（blob）。任何一步失败或校验不过都保留内置默认值。
         * svs 数组较大（servos[8]≈4.6KB），放堆上：本函数在 main 任务
         * （栈仅 3584）执行，放栈上会溢出。 */
        uint8_t sv_cnt = 0;
        servo_cfg_t *svs = malloc(sizeof(servo_cfg_t) * APP_CONFIG_MAX_SERVOS);
        if (svs) {
            size_t blob_len = sizeof(servo_cfg_t) * APP_CONFIG_MAX_SERVOS;
            if (nvs_get_u8(handle, KEY_SERVO_COUNT, &sv_cnt) == ESP_OK &&
                sv_cnt > 0 && sv_cnt <= APP_CONFIG_MAX_SERVOS &&
                nvs_get_blob(handle, KEY_SERVO_BLOB, svs, &blob_len) == ESP_OK &&
                blob_len == sizeof(servo_cfg_t) * sv_cnt) {
                for (uint8_t i = 0; i < sv_cnt; i++) clamp_servo(&svs[i]);
                if (validate_servos(svs, sv_cnt)) {
                    s_config.servo_count = sv_cnt;
                    memcpy(s_config.servos, svs, sizeof(servo_cfg_t) * sv_cnt);
                }
            }
            free(svs);
        }
        nvs_close(handle);
    } else if (err != ESP_ERR_NVS_NOT_FOUND) {
        ESP_LOGW(TAG, "Failed to open config NVS: %s", esp_err_to_name(err));
    }

    save_locked(&s_config);
    xSemaphoreGive(s_mutex);

    ESP_LOGI(TAG, "Config loaded: mqtt_en=%d uri=%s | servos=%u",
             s_config.mqtt_enabled, s_config.mqtt_broker_uri,
             (unsigned)s_config.servo_count);
    for (uint8_t i = 0; i < s_config.servo_count; i++) {
        const servo_cfg_t *s = &s_config.servos[i];
        ESP_LOGI(TAG, "  servo[%u]: en=%d gpio=%u idle=%u actions=%u",
                 i, s->enabled, s->gpio, s->idle_angle, s->action_count);
        for (uint8_t a = 0; a < s->action_count; a++) {
            ESP_LOGI(TAG, "    action[%u]: en=%d angle=%u hold=%u topic=%s",
                     a, s->actions[a].enabled, s->actions[a].angle,
                     s->actions[a].hold_ms, s->actions[a].mqtt_topic);
        }
    }

    return ESP_OK;
}

void app_config_get(app_config_t *out)
{
    if (!out) return;
    if (s_mutex) xSemaphoreTake(s_mutex, portMAX_DELAY);
    *out = s_config;
    if (s_mutex) xSemaphoreGive(s_mutex);
}

void app_config_apply_servo(void)
{
    /* app_config_t 现在较大（servos[8]×actions[4]，约 4~5KB），不能放栈上：
     * 本函数会被 main 任务（栈仅 3584）和 web handler 调用，栈拷贝会溢出。
     * 故堆分配。 */
    app_config_t *cfg = malloc(sizeof(app_config_t));
    if (!cfg) {
        ESP_LOGE(TAG, "apply_servo: out of memory");
        return;
    }
    app_config_get(cfg);

    for (int ch = 0; ch < APP_CONFIG_MAX_SERVOS; ch++) {
        bool want = ch < cfg->servo_count && cfg->servos[ch].enabled;
        if (want) {
            if (servo_attach(ch, cfg->servos[ch].gpio) == ESP_OK) {
                servo_set_angle(ch, cfg->servos[ch].idle_angle);
            }
        } else {
            servo_detach(ch);
        }
    }
    free(cfg);
}

esp_err_t app_config_update(const app_config_patch_t *patch)
{
    if (!patch) return ESP_ERR_INVALID_ARG;
    if (!s_mutex) return ESP_ERR_INVALID_STATE;

    /* next 是完整 app_config_t（约 5KB），放堆上：本函数在 httpd
     * 任务里被调用，叠加其它局部放栈上有溢出风险。 */
    app_config_t *next = malloc(sizeof(app_config_t));
    if (!next) return ESP_ERR_NO_MEM;

    xSemaphoreTake(s_mutex, portMAX_DELAY);
    *next = s_config;
    esp_err_t err = ESP_ERR_INVALID_ARG;

    if (patch->has_mqtt_enabled) {
        next->mqtt_enabled = patch->mqtt_enabled;
    }
    if (patch->has_mqtt_broker_uri) {
        if (!is_valid_mqtt_uri(patch->mqtt_broker_uri)) goto fail;
        strlcpy(next->mqtt_broker_uri, patch->mqtt_broker_uri, sizeof(next->mqtt_broker_uri));
    }
    if (patch->has_servos) {
        if (patch->servo_count == 0 || patch->servo_count > APP_CONFIG_MAX_SERVOS) {
            goto fail;
        }
        /* 直接在 next->servos 里 clamp + 校验，省去额外的大栈数组。 */
        next->servo_count = patch->servo_count;
        memset(next->servos, 0, sizeof(next->servos));
        memcpy(next->servos, patch->servos, sizeof(servo_cfg_t) * patch->servo_count);
        for (uint8_t i = 0; i < patch->servo_count; i++) clamp_servo(&next->servos[i]);
        if (!validate_servos(next->servos, patch->servo_count)) {
            goto fail;
        }
    }

    err = save_locked(next);
    if (err == ESP_OK) {
        s_config = *next;
    }
    xSemaphoreGive(s_mutex);
    free(next);
    return err;

fail:
    xSemaphoreGive(s_mutex);
    free(next);
    return ESP_ERR_INVALID_ARG;
}
