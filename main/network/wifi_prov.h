#ifndef WIFI_PROV_H
#define WIFI_PROV_H

#include "esp_err.h"
#include <stdbool.h>

// SoftAP 配置
#define EXAMPLE_ESP_WIFI_SSID      "ESP32-Button-Prov"
#define EXAMPLE_ESP_WIFI_PASS      ""
#define EXAMPLE_MAX_STA_CONN       4

void wifi_prov_init(void);

typedef struct {
    char mode[16];
    char ssid[33];
    char ip[16];
    char gateway[16];
    bool web_available;
} wifi_prov_status_t;

void wifi_prov_get_status(wifi_prov_status_t *out);

#endif // WIFI_PROV_H
