#include <string.h>
#include <ctype.h>
#include <stdlib.h>
#include <stdbool.h>
#include <stdio.h>

#include "esp_http_server.h"
#include "web_server.h"
#include "esp_log.h"
#include "esp_wifi.h"
#include "esp_system.h"

#include "pages.h"
#include "wifi_prov.h"
#include "app_config.h"
#include "servo.h"

static const char *TAG = "web_server";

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
    httpd_resp_send(req, index_html, HTTPD_RESP_USE_STRLEN);
    return ESP_OK;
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
    esp_wifi_disconnect();
    ESP_ERROR_CHECK(esp_wifi_connect());

    httpd_resp_send(req, success_html, HTTPD_RESP_USE_STRLEN);
    return ESP_OK;
}

/* GET /api/config -> 返回当前配置 JSON */
static esp_err_t api_config_get(httpd_req_t *req)
{
    app_config_t cfg;
    app_config_get(&cfg);

    char body[APP_CONFIG_NTFY_URL_MAX_LEN
              + APP_CONFIG_MQTT_URI_MAX_LEN
              + APP_CONFIG_MQTT_TOPIC_MAX_LEN
              + 384];
    snprintf(body, sizeof(body),
             "{\"ntfy_enabled\":%s,\"ntfy_url\":\"%s\","
             "\"poll_interval_s\":%u,"
             "\"mqtt_enabled\":%s,\"mqtt_broker_uri\":\"%s\",\"mqtt_topic\":\"%s\","
             "\"servo_idle_angle\":%u,\"servo_press_angle\":%u,\"servo_hold_ms\":%u}",
             cfg.ntfy_enabled ? "true" : "false",
             cfg.ntfy_url,
             (unsigned)cfg.poll_interval_s,
             cfg.mqtt_enabled ? "true" : "false",
             cfg.mqtt_broker_uri,
             cfg.mqtt_topic,
             (unsigned)cfg.servo_idle_angle,
             (unsigned)cfg.servo_press_angle,
             (unsigned)cfg.servo_hold_ms);

    httpd_resp_set_type(req, "application/json");
    httpd_resp_send(req, body, HTTPD_RESP_USE_STRLEN);
    return ESP_OK;
}

/* POST /api/config -> form-urlencoded patch */
static esp_err_t api_config_post(httpd_req_t *req)
{
    char buf[APP_CONFIG_NTFY_URL_MAX_LEN + 384];
    if (recv_body(req, buf, sizeof(buf)) != ESP_OK) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "body too large or empty");
        return ESP_FAIL;
    }

    app_config_patch_t patch = {0};
    char tmp[APP_CONFIG_NTFY_URL_MAX_LEN];

    if (form_get(buf, "ntfy_enabled", tmp, sizeof(tmp))) {
        patch.has_ntfy_enabled = true;
        patch.ntfy_enabled = (tmp[0] == '1' || tmp[0] == 't' || tmp[0] == 'T');
    }
    if (form_get(buf, "ntfy_url", tmp, sizeof(tmp))) {
        patch.has_ntfy_url = true;
        strlcpy(patch.ntfy_url, tmp, sizeof(patch.ntfy_url));
    }
    if (form_get(buf, "poll_interval_s", tmp, sizeof(tmp))) {
        patch.has_poll_interval_s = true;
        patch.poll_interval_s = (uint32_t)atoi(tmp);
    }
    if (form_get(buf, "mqtt_enabled", tmp, sizeof(tmp))) {
        patch.has_mqtt_enabled = true;
        patch.mqtt_enabled = (tmp[0] == '1' || tmp[0] == 't' || tmp[0] == 'T');
    }
    if (form_get(buf, "mqtt_broker_uri", tmp, sizeof(tmp))) {
        patch.has_mqtt_broker_uri = true;
        strlcpy(patch.mqtt_broker_uri, tmp, sizeof(patch.mqtt_broker_uri));
    }
    if (form_get(buf, "mqtt_topic", tmp, sizeof(tmp))) {
        patch.has_mqtt_topic = true;
        strlcpy(patch.mqtt_topic, tmp, sizeof(patch.mqtt_topic));
    }
    if (form_get(buf, "servo_idle_angle", tmp, sizeof(tmp))) {
        patch.has_servo_idle_angle = true;
        patch.servo_idle_angle = (uint16_t)atoi(tmp);
    }
    if (form_get(buf, "servo_press_angle", tmp, sizeof(tmp))) {
        patch.has_servo_press_angle = true;
        patch.servo_press_angle = (uint16_t)atoi(tmp);
    }
    if (form_get(buf, "servo_hold_ms", tmp, sizeof(tmp))) {
        patch.has_servo_hold_ms = true;
        patch.servo_hold_ms = (uint16_t)atoi(tmp);
    }

    esp_err_t err = app_config_update(&patch);
    if (err != ESP_OK) {
        httpd_resp_set_type(req, "application/json");
        httpd_resp_send(req, "{\"error\":\"invalid config\"}", HTTPD_RESP_USE_STRLEN);
        return ESP_FAIL;
    }

    // 让舵机马上回到新的 idle 角度，便于现场对位
    if (patch.has_servo_idle_angle) {
        app_config_t cfg;
        app_config_get(&cfg);
        servo_set_angle(cfg.servo_idle_angle);
    }

    httpd_resp_set_type(req, "application/json");
    httpd_resp_send(req, "{\"ok\":true}", HTTPD_RESP_USE_STRLEN);
    return ESP_OK;
}

/* POST /api/click -> 立即触发一次模拟点击 */
static esp_err_t api_click_post(httpd_req_t *req)
{
    app_config_t cfg;
    app_config_get(&cfg);
    servo_click(cfg.servo_press_angle, cfg.servo_idle_angle, cfg.servo_hold_ms);
    httpd_resp_set_type(req, "application/json");
    httpd_resp_send(req, "{\"ok\":true}", HTTPD_RESP_USE_STRLEN);
    return ESP_OK;
}

/* GET /api/status -> 设备状态 JSON */
static esp_err_t api_status_get(httpd_req_t *req)
{
    wifi_prov_status_t st;
    wifi_prov_get_status(&st);
    app_config_t cfg;
    app_config_get(&cfg);

    char body[384];
    snprintf(body, sizeof(body),
             "{\"mode\":\"%s\",\"ssid\":\"%s\",\"ip\":\"%s\",\"gateway\":\"%s\","
             "\"ntfy_enabled\":%s,\"mqtt_enabled\":%s}",
             st.mode, st.ssid, st.ip, st.gateway,
             cfg.ntfy_enabled ? "true" : "false",
             cfg.mqtt_enabled ? "true" : "false");
    httpd_resp_set_type(req, "application/json");
    httpd_resp_send(req, body, HTTPD_RESP_USE_STRLEN);
    return ESP_OK;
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
    URI("/api/click",   HTTP_POST, api_click_post),
    URI("/api/status",  HTTP_GET,  api_status_get),
};

httpd_handle_t start_webserver(void)
{
    httpd_handle_t server = NULL;
    httpd_config_t config = HTTPD_DEFAULT_CONFIG();
    config.lru_purge_enable = true;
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
