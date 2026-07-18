#ifndef WIFI_PROV_H
#define WIFI_PROV_H

#include "esp_err.h"
#include <stdbool.h>

// SoftAP 配置
#define EXAMPLE_ESP_WIFI_SSID      "ESP32-Button-Prov"
#define EXAMPLE_ESP_WIFI_PASS      ""
#define EXAMPLE_MAX_STA_CONN       4

void wifi_prov_init(void);

/* Web 配网页提交新凭据后调用：标记已存在凭据，使后台重连任务开始节流重试。 */
void wifi_prov_notify_credentials_set(void);

typedef struct {
    char mode[16];
    char ssid[33];
    char ip[16];
    char gateway[16];
    char ipv6[46];        /* STA 全球/ULA IPv6 地址（无则为空串） */
    bool web_available;
} wifi_prov_status_t;

void wifi_prov_get_status(wifi_prov_status_t *out);

/* STA 已获取可用 IPv4 地址，可供 MQTT 等上层网络客户端启动。 */
bool wifi_prov_sta_has_ip(void);

#endif // WIFI_PROV_H
