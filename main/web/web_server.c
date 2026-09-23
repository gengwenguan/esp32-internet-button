#include <string.h>
#include <ctype.h>
#include <stdlib.h>
#include <stdbool.h>
#include <stdio.h>
#include <errno.h>
#include <limits.h>

#include "esp_http_server.h"
#include "web_server.h"
#include "esp_log.h"
#include "esp_heap_caps.h"
#include "esp_wifi.h"
#include "esp_system.h"

#include "pages.h"
#include "wifi_prov.h"
#include "app_config.h"
#include "servo.h"
#include "mqtt_listener.h"
#include "web_log.h"

static const char *TAG = "web_server";

static esp_err_t send_text_chunked(httpd_req_t *req, const char *text)
{
    const size_t chunk_size = 1024;
    size_t len = strlen(text);
    for (size_t off = 0; off < len; off += chunk_size) {
        size_t n = len - off;
        if (n > chunk_size) n = chunk_size;
        esp_err_t err = httpd_resp_send_chunk(req, text + off, n);
        if (err != ESP_OK) return err;
    }
    return httpd_resp_send_chunk(req, NULL, 0);
}

/* ---------- url decode ---------- */
static void url_decode(char *dst, const char *src, size_t max_len)
{
    if (dst == NULL || src == NULL || max_len == 0) return;

    char a, b;
    size_t len = 0;
    while (*src && len + 1 < max_len) {
        if ((*src == '%') &&
            ((a = src[1]) && (b = src[2])) &&
            (isxdigit((int)a) && isxdigit((int)b))) {
            if (a >= 'a') a -= 'a' - 'A';
            if (a >= 'A') a -= ('A' - 10);
            else a -= '0';
            if (b >= 'a') b -= 'a' - 'A';
            if (b >= 'A') b -= ('A' - 10);
            else b -= '0';
            *dst++ = 16 * a + b;
            src += 3;
        } else if (*src == '+') {
            *dst++ = ' ';
            src++;
        } else {
            *dst++ = *src++;
        }
        len++;
    }
    *dst = '\0';
}

/* 在 form-urlencoded 字符串里查找 key=value，把 value 解码到 out */
static bool form_get(const char *body, const char *key, char *out, size_t out_len)
{
    if (!body || !key || !out || out_len == 0) return false;
    size_t key_len = strlen(key);

    const char *p = body;
    while (p && *p) {
        const char *eq = strchr(p, '=');
        if (!eq) break;
        size_t kl = eq - p;
        const char *amp = strchr(eq + 1, '&');
        size_t vl = amp ? (size_t)(amp - eq - 1) : strlen(eq + 1);

        if (kl == key_len && strncmp(p, key, key_len) == 0) {
            char tmp[512];
            if (vl >= sizeof(tmp)) vl = sizeof(tmp) - 1;
            memcpy(tmp, eq + 1, vl);
            tmp[vl] = '\0';
            url_decode(out, tmp, out_len);
            return true;
        }
        if (!amp) break;
        p = amp + 1;
    }
    return false;
}

/* ---------- request body ---------- */
static esp_err_t recv_body(httpd_req_t *req, char *buf, size_t buf_len)
{
    int remaining = req->content_len;
    if (remaining <= 0 || (size_t)remaining >= buf_len) return ESP_ERR_INVALID_SIZE;
    int total = 0;
    while (total < remaining) {
        int r = httpd_req_recv(req, buf + total, remaining - total);
        if (r <= 0) return ESP_FAIL;
        total += r;
    }
    buf[total] = '\0';
    return ESP_OK;
}

/* ---------- handlers ---------- */
static esp_err_t root_get_handler(httpd_req_t *req)
{
    httpd_resp_set_type(req, "text/html");
    return send_text_chunked(req, index_html);
}

static esp_err_t connect_post_handler(httpd_req_t *req)
{
    char buf[256];
    if (recv_body(req, buf, sizeof(buf)) != ESP_OK) {
        httpd_resp_send_500(req);
        return ESP_FAIL;
    }

    char ssid[33] = {0};
    char password[64] = {0};
    form_get(buf, "ssid", ssid, sizeof(ssid));
    form_get(buf, "password", password, sizeof(password));

    ESP_LOGI(TAG, "Received SSID: %s (pwd len=%u)", ssid, (unsigned)strlen(password));

    if (ssid[0] == '\0') {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "SSID is required");
        return ESP_FAIL;
    }

    wifi_config_t wifi_config = {0};
    strlcpy((char *)wifi_config.sta.ssid, ssid, sizeof(wifi_config.sta.ssid));
    strlcpy((char *)wifi_config.sta.password, password, sizeof(wifi_config.sta.password));

    ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_STA, &wifi_config));
    wifi_prov_notify_credentials_set();
    esp_wifi_disconnect();
    ESP_ERROR_CHECK(esp_wifi_connect());

    httpd_resp_set_type(req, "text/html");
    return send_text_chunked(req, success_html);
}

/* GET /api/config -> 返回当前配置 JSON（含舵机/动作嵌套数组与芯片可用 GPIO 列表） */
static esp_err_t api_config_get(httpd_req_t *req)
{
    app_config_t *cfg = malloc(sizeof(app_config_t));
    if (!cfg) {
        httpd_resp_send_500(req);
        return ESP_FAIL;
    }
    app_config_get(cfg);

    /* 按实际配置计容量，避免按全部舵机和动作上限申请内存。 */
    size_t body_cap = APP_CONFIG_MQTT_URI_MAX_LEN
                    + SOC_GPIO_PIN_COUNT * 18 + 256;
    for (uint8_t i = 0; i < cfg->servo_count; i++) {
        body_cap += 100;
        body_cap += (APP_CONFIG_MQTT_TOPIC_MAX_LEN + 80) *
                    cfg->servos[i].action_count;
    }
    char *body = malloc(body_cap);
    if (!body) {
        free(cfg);
        httpd_resp_send_500(req);
        return ESP_FAIL;
    }
    int n = snprintf(body, body_cap,
             "{\"mqtt_enabled\":%s,\"mqtt_broker_uri\":\"%s\","
             "\"max_servos\":%d,\"max_actions\":%d,\"servos\":[",
             cfg->mqtt_enabled ? "true" : "false",
             cfg->mqtt_broker_uri,
             APP_CONFIG_MAX_SERVOS, APP_CONFIG_MAX_ACTIONS);

    for (uint8_t i = 0; i < cfg->servo_count && n < (int)body_cap; i++) {
        const servo_cfg_t *s = &cfg->servos[i];
        n += snprintf(body + n, body_cap - n,
                 "%s{\"enabled\":%s,\"gpio\":%u,\"idle_angle\":%u,\"actions\":[",
                 i ? "," : "",
                 s->enabled ? "true" : "false", s->gpio, s->idle_angle);
        for (uint8_t a = 0; a < s->action_count && n < (int)body_cap; a++) {
            const action_cfg_t *act = &s->actions[a];
            n += snprintf(body + n, body_cap - n,
                     "%s{\"enabled\":%s,\"angle\":%u,\"hold_ms\":%u,\"mqtt_topic\":\"%s\"}",
                     a ? "," : "",
                     act->enabled ? "true" : "false",
                     act->angle, act->hold_ms, act->mqtt_topic);
        }
        n += snprintf(body + n, body_cap - n, "]}");
    }

    /* 当前芯片可用 GPIO 列表：{n:编号, w:是否 strapping 警告}。 */
    n += snprintf(body + n, body_cap - n, "],\"gpios\":[");
    int pin_count = servo_gpio_pin_count();
    bool first = true;
    for (int g = 0; g < pin_count && n < (int)body_cap; g++) {
        if (!servo_gpio_is_allowed(g)) continue;
        n += snprintf(body + n, body_cap - n,
                 "%s{\"n\":%d,\"w\":%d}",
                 first ? "" : ",", g, servo_gpio_is_strapping(g) ? 1 : 0);
        first = false;
    }
    snprintf(body + n, body_cap - n, "]}");

    httpd_resp_set_type(req, "application/json");
    httpd_resp_send(req, body, HTTPD_RESP_USE_STRLEN);
    free(body);
    free(cfg);
    return ESP_OK;
}

/* POST /api/config -> form-urlencoded patch
 *
 * 全局字段：mqtt_enabled / mqtt_broker_uri
 * 舵机列表：存在 sv_count 即视为整组替换：
 *   sv_count=N
 *   sv{i}_enabled / sv{i}_gpio / sv{i}_idle / sv{i}_acount   (i=0..N-1)
 *   sv{i}_a{j}_enabled / sv{i}_a{j}_angle / sv{i}_a{j}_hold /
 *   sv{i}_a{j}_topic                                          (j=0..acount-1)
 */
static esp_err_t api_config_post(httpd_req_t *req)
{
    /* 只按实际请求长度分配，计算出的上限仅用于拒绝异常大请求。 */
    const size_t max_body_len = APP_CONFIG_MQTT_URI_MAX_LEN
              + (APP_CONFIG_MQTT_TOPIC_MAX_LEN + 48) *
                APP_CONFIG_MAX_SERVOS * APP_CONFIG_MAX_ACTIONS
              + 64 * APP_CONFIG_MAX_SERVOS
              + 512;
    if (req->content_len <= 0 || (size_t)req->content_len >= max_body_len) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "body too large or empty");
        return ESP_FAIL;
    }

    // #region debug-point D:config-save-heap
    ESP_LOGI(TAG, "[DEBUG] config POST begin: len=%u free=%u largest=%u",
             (unsigned)req->content_len,
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT),
             (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT));
    // #endregion

    const size_t buf_cap = (size_t)req->content_len + 1;
    char *buf = malloc(buf_cap);
    app_config_patch_t *patch = calloc(1, sizeof(app_config_patch_t));
    char tmp[APP_CONFIG_MQTT_TOPIC_MAX_LEN];
    bool apply_servos = false;
    esp_err_t ret = ESP_FAIL;

    if (!buf || !patch) {
        free(buf);
        free(patch);
        httpd_resp_send_500(req);
        return ESP_FAIL;
    }

    if (recv_body(req, buf, buf_cap) != ESP_OK) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "body too large or empty");
        goto done;
    }

    if (form_get(buf, "mqtt_enabled", tmp, sizeof(tmp))) {
        patch->has_mqtt_enabled = true;
        patch->mqtt_enabled = (tmp[0] == '1' || tmp[0] == 't' || tmp[0] == 'T');
    }
    if (form_get(buf, "mqtt_broker_uri", tmp, sizeof(tmp))) {
        patch->has_mqtt_broker_uri = true;
        strlcpy(patch->mqtt_broker_uri, tmp, sizeof(patch->mqtt_broker_uri));
    }

    /* 舵机列表整组替换 */
    if (form_get(buf, "sv_count", tmp, sizeof(tmp))) {
        int count = atoi(tmp);
        if (count < 1 || count > APP_CONFIG_MAX_SERVOS) {
            httpd_resp_set_status(req, "400 Bad Request");
            httpd_resp_set_type(req, "application/json");
            httpd_resp_send(req, "{\"error\":\"invalid servo count\"}", HTTPD_RESP_USE_STRLEN);
            goto done;
        }
        patch->has_servos = true;
        patch->servo_count = (uint8_t)count;
        for (int i = 0; i < count; i++) {
            servo_cfg_t *s = &patch->servos[i];
            char key[48];

            snprintf(key, sizeof(key), "sv%d_enabled", i);
            if (form_get(buf, key, tmp, sizeof(tmp))) {
                s->enabled = (tmp[0] == '1' || tmp[0] == 't' || tmp[0] == 'T');
            }
            snprintf(key, sizeof(key), "sv%d_gpio", i);
            if (form_get(buf, key, tmp, sizeof(tmp))) s->gpio = (uint8_t)atoi(tmp);
            snprintf(key, sizeof(key), "sv%d_idle", i);
            if (form_get(buf, key, tmp, sizeof(tmp))) s->idle_angle = (uint16_t)atoi(tmp);

            int acount = 0;
            snprintf(key, sizeof(key), "sv%d_acount", i);
            if (form_get(buf, key, tmp, sizeof(tmp))) acount = atoi(tmp);
            if (acount < 1) acount = 1;
            if (acount > APP_CONFIG_MAX_ACTIONS) acount = APP_CONFIG_MAX_ACTIONS;
            s->action_count = (uint8_t)acount;

            for (int j = 0; j < acount; j++) {
                action_cfg_t *act = &s->actions[j];
                snprintf(key, sizeof(key), "sv%d_a%d_enabled", i, j);
                if (form_get(buf, key, tmp, sizeof(tmp))) {
                    act->enabled = (tmp[0] == '1' || tmp[0] == 't' || tmp[0] == 'T');
                }
                snprintf(key, sizeof(key), "sv%d_a%d_angle", i, j);
                if (form_get(buf, key, tmp, sizeof(tmp))) act->angle = (uint16_t)atoi(tmp);
                snprintf(key, sizeof(key), "sv%d_a%d_hold", i, j);
                if (form_get(buf, key, tmp, sizeof(tmp))) act->hold_ms = (uint16_t)atoi(tmp);
                snprintf(key, sizeof(key), "sv%d_a%d_topic", i, j);
                if (form_get(buf, key, tmp, sizeof(tmp))) {
                    strlcpy(act->mqtt_topic, tmp, sizeof(act->mqtt_topic));
                }
            }
        }
    }

    /* 解析完成后立即释放请求体，避免与配置更新的完整快照重叠。 */
    free(buf);
    buf = NULL;
    apply_servos = patch->has_servos;
    // #region debug-point D:config-save-heap
    ESP_LOGI(TAG, "[DEBUG] config POST parsed: free=%u largest=%u",
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT),
             (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT));
    // #endregion

    esp_err_t update_err = app_config_update(patch);
    if (update_err != ESP_OK) {
        free(patch);
        patch = NULL;
        if (update_err == ESP_ERR_INVALID_ARG) {
            httpd_resp_set_status(req, "400 Bad Request");
            httpd_resp_set_type(req, "application/json");
            httpd_resp_send(req, "{\"error\":\"invalid config\"}",
                            HTTPD_RESP_USE_STRLEN);
        } else {
            httpd_resp_send_500(req);
        }
        goto done;
    }

    /* 响应发送前释放大 patch，为 TCP 发送缓冲留出连续内存。 */
    free(patch);
    patch = NULL;
    // #region debug-point D:config-save-heap
    ESP_LOGI(TAG, "[DEBUG] config POST persisted: free=%u largest=%u",
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT),
             (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT));
    // #endregion

    httpd_resp_set_type(req, "application/json");
    ret = httpd_resp_send(req, "{\"ok\":true}", HTTPD_RESP_USE_STRLEN);

    /* 配置已经持久化；响应发出后再触发运行时重载，避免阻塞浏览器。 */
    mqtt_listener_notify_config_changed();
    if (apply_servos) {
        app_config_apply_servo();
    }

done:
    free(buf);
    free(patch);
    return ret;
}

/* 从 query string 取整型参数（如 /api/click?id=2）；缺失或非法返回 false。 */
static bool query_get_int(httpd_req_t *req, const char *key, int *out)
{
    char query[64];
    char val[16];
    if (httpd_req_get_url_query_str(req, query, sizeof(query)) != ESP_OK) {
        return false;
    }
    if (httpd_query_key_value(query, key, val, sizeof(val)) != ESP_OK) {
        return false;
    }

    char *end = NULL;
    errno = 0;
    long parsed = strtol(val, &end, 10);
    if (errno != 0 || end == val || *end != '\0' || parsed < INT_MIN || parsed > INT_MAX) {
        return false;
    }
    *out = (int)parsed;
    return true;
}

/* GET/POST /api/click?sv=I&act=J -> 立即触发舵机 I 的动作 J。 */
static esp_err_t api_click_handler(httpd_req_t *req)
{
    int sv = -1;
    int act = -1;
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");

    if (!query_get_int(req, "sv", &sv) || !query_get_int(req, "act", &act)) {
        httpd_resp_set_status(req, "400 Bad Request");
        httpd_resp_set_type(req, "application/json");
        httpd_resp_send(req, "{\"error\":\"missing or invalid sv/act\"}",
                        HTTPD_RESP_USE_STRLEN);
        return ESP_OK;
    }

    app_config_t *cfg = malloc(sizeof(app_config_t));
    if (!cfg) {
        httpd_resp_send_500(req);
        return ESP_FAIL;
    }
    app_config_get(cfg);

    esp_err_t ret = ESP_OK;
    const char *err_msg = NULL;
    const char *err_status = NULL;

    if (sv < 0 || sv >= cfg->servo_count || !cfg->servos[sv].enabled) {
        err_status = "400 Bad Request";
        err_msg = "{\"error\":\"invalid or disabled servo\"}";
        ret = ESP_FAIL;
        goto done;
    }
    const servo_cfg_t *s = &cfg->servos[sv];
    if (act < 0 || act >= s->action_count) {
        err_status = "400 Bad Request";
        err_msg = "{\"error\":\"invalid action\"}";
        ret = ESP_FAIL;
        goto done;
    }

    const action_cfg_t *a = &s->actions[act];
    if (!a->enabled) {
        err_status = "409 Conflict";
        err_msg = "{\"error\":\"disabled action\"}";
        ret = ESP_FAIL;
        goto done;
    }
    esp_err_t err = servo_click_async(sv, a->angle, s->idle_angle, a->hold_ms);
    if (err != ESP_OK) {
        err_status = "503 Service Unavailable";
        err_msg = "{\"error\":\"servo queue unavailable\"}";
        ret = ESP_FAIL;
        goto done;
    }

    httpd_resp_set_type(req, "application/json");
    httpd_resp_send(req, "{\"ok\":true,\"queued\":true}", HTTPD_RESP_USE_STRLEN);

done:
    if (err_msg) {
        httpd_resp_set_status(req, err_status);
        httpd_resp_set_type(req, "application/json");
        httpd_resp_send(req, err_msg, HTTPD_RESP_USE_STRLEN);
    }
    free(cfg);
    return ret;
}

/* 返回当前芯片型号字符串（编译期常量，IDF 已定义 CONFIG_IDF_TARGET）。 */
static const char *chip_model_str(void)
{
#if defined(CONFIG_IDF_TARGET_ESP32)
    return "ESP32";
#elif defined(CONFIG_IDF_TARGET_ESP32S2)
    return "ESP32-S2";
#elif defined(CONFIG_IDF_TARGET_ESP32S3)
    return "ESP32-S3";
#elif defined(CONFIG_IDF_TARGET_ESP32C3)
    return "ESP32-C3";
#elif defined(CONFIG_IDF_TARGET_ESP32C6)
    return "ESP32-C6";
#elif defined(CONFIG_IDF_TARGET_ESP32H2)
    return "ESP32-H2";
#else
    return "ESP32-family";
#endif
}

/* GET /api/status -> 设备状态 JSON */
static esp_err_t api_status_get(httpd_req_t *req)
{
    wifi_prov_status_t st;
    wifi_prov_get_status(&st);
    app_config_t *cfg = malloc(sizeof(app_config_t));
    if (!cfg) {
        httpd_resp_send_500(req);
        return ESP_FAIL;
    }
    app_config_get(cfg);
    mqtt_listener_status_t mqtt;
    mqtt_listener_get_status(&mqtt);

    char body[640];
    snprintf(body, sizeof(body),
             "{\"mode\":\"%s\",\"ssid\":\"%s\",\"ip\":\"%s\",\"gateway\":\"%s\","
             "\"ipv6\":\"%s\",\"chip\":\"%s\",\"max_servos\":%d,\"max_actions\":%d,"
             "\"mqtt_enabled\":%s,\"mqtt_state\":\"%s\",\"mqtt_ready\":%s,"
             "\"mqtt_network_ready\":%s,\"mqtt_topics\":%d,"
             "\"mqtt_subscribed\":%d,\"mqtt_last_error\":%d}",
             st.mode, st.ssid, st.ip, st.gateway,
             st.ipv6, chip_model_str(), APP_CONFIG_MAX_SERVOS, APP_CONFIG_MAX_ACTIONS,
             cfg->mqtt_enabled ? "true" : "false",
             mqtt_listener_state_name(mqtt.state),
             mqtt.state == MQTT_LISTENER_READY ? "true" : "false",
             mqtt.network_ready ? "true" : "false",
             mqtt.configured_topics, mqtt.subscribed_topics,
             (int)mqtt.last_error);
    free(cfg);
    httpd_resp_set_type(req, "application/json");
    httpd_resp_send(req, body, HTTPD_RESP_USE_STRLEN);
    return ESP_OK;
}

/* GET /api/logs?since=N -> 返回 N 之后的增量日志。 */
static esp_err_t api_logs_get(httpd_req_t *req)
{
    uint64_t since = 0;
    char query[64];
    char value[24];

    if (httpd_req_get_url_query_str(req, query, sizeof(query)) == ESP_OK &&
        httpd_query_key_value(query, "since", value, sizeof(value)) == ESP_OK) {
        char *end = NULL;
        errno = 0;
        unsigned long long parsed = strtoull(value, &end, 10);
        if (errno != 0 || end == value || *end != '\0') {
            httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "invalid log cursor");
            return ESP_FAIL;
        }
        since = (uint64_t)parsed;
    }

    char *body = NULL;
    size_t body_len = 0;
    uint64_t next_cursor = since;
    bool dropped = false;
    esp_err_t err =
        web_log_snapshot(since, &body, &body_len, &next_cursor, &dropped);
    if (err != ESP_OK) {
        httpd_resp_send_500(req);
        return err;
    }

    char cursor_header[24];
    snprintf(cursor_header, sizeof(cursor_header), "%llu",
             (unsigned long long)next_cursor);
    httpd_resp_set_type(req, "text/plain; charset=utf-8");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    httpd_resp_set_hdr(req, "X-Log-Cursor", cursor_header);
    httpd_resp_set_hdr(req, "X-Log-Dropped", dropped ? "1" : "0");
    err = httpd_resp_send(req, body, body_len);
    free(body);
    return err;
}

/* 404 -> 重定向 / （Captive Portal） */
static esp_err_t http_404_error_handler(httpd_req_t *req, httpd_err_code_t err)
{
    httpd_resp_set_status(req, "302 Found");
    httpd_resp_set_hdr(req, "Location", "/");
    httpd_resp_send(req, NULL, 0);
    return ESP_OK;
}

#define URI(P, M, H)  { .uri = (P), .method = (M), .handler = (H), .user_ctx = NULL }
static const httpd_uri_t uris[] = {
    URI("/",            HTTP_GET,  root_get_handler),
    URI("/connect",     HTTP_POST, connect_post_handler),
    URI("/api/config",  HTTP_GET,  api_config_get),
    URI("/api/config",  HTTP_POST, api_config_post),
    URI("/api/click",   HTTP_GET,  api_click_handler),
    URI("/api/click",   HTTP_POST, api_click_handler),
    URI("/api/status",  HTTP_GET,  api_status_get),
    URI("/api/logs",    HTTP_GET,  api_logs_get),
};

httpd_handle_t start_webserver(void)
{
    ESP_ERROR_CHECK_WITHOUT_ABORT(web_log_init());

    httpd_handle_t server = NULL;
    httpd_config_t config = HTTPD_DEFAULT_CONFIG();
    config.lru_purge_enable = true;
    config.recv_wait_timeout = 10;
    config.send_wait_timeout = 10;
    /* 大配置和响应体均已改为堆分配，6KB 足够处理约 1KB 的状态响应。 */
    config.stack_size = 6144;
    config.max_uri_handlers = 16;

    ESP_LOGI(TAG, "Starting server on port: '%d'", config.server_port);
    if (httpd_start(&server, &config) == ESP_OK) {
        for (size_t i = 0; i < sizeof(uris) / sizeof(uris[0]); ++i) {
            httpd_register_uri_handler(server, &uris[i]);
        }
        httpd_register_err_handler(server, HTTPD_404_NOT_FOUND, http_404_error_handler);
        return server;
    }

    ESP_LOGE(TAG, "Error starting server!");
    return NULL;
}
