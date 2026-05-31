#include <string.h>
#include <ctype.h>
#include <stdlib.h>
#include "wifi_prov.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"
#include "esp_system.h"
#include "esp_mac.h"
#include "esp_wifi.h"
#include "esp_event.h"
#include "esp_log.h"
#include "nvs_flash.h"
#include "esp_netif.h"
#include "lwip/err.h"
#include "lwip/sys.h"
#include "lwip/sockets.h"
#include "dns_server.h"
#include "web_server.h"

static const char *TAG = "wifi_prov";
static SemaphoreHandle_t s_status_mutex;
static wifi_prov_status_t s_status = {
    .mode = "idle",
    .ssid = "",
    .ip = "",
    .gateway = "",
    .web_available = false,
};

static void update_status(const char *mode, const char *ssid, const char *ip, const char *gateway)
{
    if (s_status_mutex) xSemaphoreTake(s_status_mutex, portMAX_DELAY);
    if (mode) strlcpy(s_status.mode, mode, sizeof(s_status.mode));
    if (ssid) strlcpy(s_status.ssid, ssid, sizeof(s_status.ssid));
    if (ip) strlcpy(s_status.ip, ip, sizeof(s_status.ip));
    if (gateway) strlcpy(s_status.gateway, gateway, sizeof(s_status.gateway));
    if (s_status_mutex) xSemaphoreGive(s_status_mutex);
}

static void update_web_available(bool available)
{
    if (s_status_mutex) xSemaphoreTake(s_status_mutex, portMAX_DELAY);
    s_status.web_available = available;
    if (s_status_mutex) xSemaphoreGive(s_status_mutex);
}

void wifi_prov_get_status(wifi_prov_status_t *out)
{
    if (!out) return;
    if (s_status_mutex) xSemaphoreTake(s_status_mutex, portMAX_DELAY);
    *out = s_status;
    if (s_status_mutex) xSemaphoreGive(s_status_mutex);
}

static esp_err_t configure_softap(void)
{
    wifi_config_t ap_config = {
        .ap = {
            .ssid = EXAMPLE_ESP_WIFI_SSID,
            .ssid_len = strlen(EXAMPLE_ESP_WIFI_SSID),
            .channel = 1,
            .password = EXAMPLE_ESP_WIFI_PASS,
            .max_connection = EXAMPLE_MAX_STA_CONN,
            .authmode = WIFI_AUTH_OPEN,
            .pmf_cfg = {
                .required = false,
            },
        },
    };

    if (strlen(EXAMPLE_ESP_WIFI_PASS) > 0) {
        ap_config.ap.authmode = WIFI_AUTH_WPA_WPA2_PSK;
    }

    return esp_wifi_set_config(WIFI_IF_AP, &ap_config);
}

/* WiFi/IP 事件处理 */
static void wifi_event_handler(void* arg, esp_event_base_t event_base,
                               int32_t event_id, void* event_data)
{
    if (event_base == WIFI_EVENT && event_id == WIFI_EVENT_AP_STACONNECTED) {
        wifi_event_ap_staconnected_t* event = (wifi_event_ap_staconnected_t*) event_data;
        ESP_LOGI(TAG, "Station "MACSTR" joined, AID=%d",
                 MAC2STR(event->mac), event->aid);
    } else if (event_base == WIFI_EVENT && event_id == WIFI_EVENT_AP_STADISCONNECTED) {
        wifi_event_ap_stadisconnected_t* event = (wifi_event_ap_stadisconnected_t*) event_data;
        ESP_LOGI(TAG, "Station "MACSTR" left, AID=%d",
                 MAC2STR(event->mac), event->aid);
    } else if (event_base == WIFI_EVENT && event_id == WIFI_EVENT_STA_START) {
        ESP_LOGI(TAG, "Station started");
    } else if (event_base == WIFI_EVENT && event_id == WIFI_EVENT_STA_CONNECTED) {
        /* 连上 AP 立即触发 IPv6 链路本地地址生成；
         * 之后会自动收到 RA 并通过 SLAAC 获得全球 IPv6 地址。 */
        esp_netif_t *sta_netif = esp_netif_get_handle_from_ifkey("WIFI_STA_DEF");
        if (sta_netif) {
            esp_err_t err = esp_netif_create_ip6_linklocal(sta_netif);
            if (err != ESP_OK) {
                ESP_LOGW(TAG, "create_ip6_linklocal failed: %s", esp_err_to_name(err));
            }
        }
    } else if (event_base == IP_EVENT && event_id == IP_EVENT_STA_GOT_IP) {
        ip_event_got_ip_t* event = (ip_event_got_ip_t*) event_data;
        ESP_LOGI(TAG, "Got IP:" IPSTR, IP2STR(&event->ip_info.ip));

        wifi_config_t conf;
        esp_wifi_get_config(WIFI_IF_STA, &conf);

        char ip_str[16];
        char gw_str[16];
        snprintf(ip_str, sizeof(ip_str), IPSTR, IP2STR(&event->ip_info.ip));
        snprintf(gw_str, sizeof(gw_str), IPSTR, IP2STR(&event->ip_info.gw));
        update_status("sta", (char *)conf.sta.ssid, ip_str, gw_str);

        // 切回 STA 模式，关闭 SoftAP，提升性能
        ESP_LOGI(TAG, "Connected to Router! Stopping SoftAP...");
        esp_wifi_set_mode(WIFI_MODE_STA);
        stop_dns_server();
    } else if (event_base == IP_EVENT && event_id == IP_EVENT_GOT_IP6) {
        ip_event_got_ip6_t *event = (ip_event_got_ip6_t *)event_data;
        esp_ip6_addr_type_t type = esp_netif_ip6_get_addr_type(&event->ip6_info.ip);
        const char *type_str =
            (type == ESP_IP6_ADDR_IS_GLOBAL)        ? "global" :
            (type == ESP_IP6_ADDR_IS_LINK_LOCAL)    ? "link-local" :
            (type == ESP_IP6_ADDR_IS_SITE_LOCAL)    ? "site-local" :
            (type == ESP_IP6_ADDR_IS_UNIQUE_LOCAL)  ? "unique-local" : "other";
        ESP_LOGI(TAG, "Got IPv6 (%s): " IPV6STR, type_str, IPV62STR(event->ip6_info.ip));
    } else if (event_base == WIFI_EVENT && event_id == WIFI_EVENT_STA_DISCONNECTED) {
        ESP_LOGI(TAG, "Station disconnected");

        update_status("disconnected", NULL, "", "");

        // 失联后重启 SoftAP，方便重新配网
        wifi_mode_t mode;
        esp_wifi_get_mode(&mode);
        if (mode != WIFI_MODE_APSTA) {
            ESP_LOGI(TAG, "Connection lost! Restarting SoftAP for reconfiguration...");
            ESP_ERROR_CHECK_WITHOUT_ABORT(esp_wifi_set_mode(WIFI_MODE_APSTA));
        }
        ESP_ERROR_CHECK_WITHOUT_ABORT(configure_softap());
        start_dns_server();
        ESP_ERROR_CHECK_WITHOUT_ABORT(esp_wifi_connect());

        update_status("ap", EXAMPLE_ESP_WIFI_SSID, "192.168.4.1", "");
    }
}

void wifi_prov_init(void)
{
    // 初始化 NVS
    esp_err_t ret = nvs_flash_init();
    if (ret == ESP_ERR_NVS_NO_FREE_PAGES || ret == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_ERROR_CHECK(nvs_flash_erase());
        ret = nvs_flash_init();
    }
    ESP_ERROR_CHECK(ret);
    s_status_mutex = xSemaphoreCreateMutex();

    // 初始化网络栈
    ESP_ERROR_CHECK(esp_netif_init());
    ESP_ERROR_CHECK(esp_event_loop_create_default());

    // 创建默认 AP / STA netif
    esp_netif_create_default_wifi_ap();
    esp_netif_create_default_wifi_sta();

    // 初始化 WiFi
    wifi_init_config_t cfg = WIFI_INIT_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_wifi_init(&cfg));

    ESP_ERROR_CHECK(esp_event_handler_instance_register(WIFI_EVENT,
                                                        ESP_EVENT_ANY_ID,
                                                        &wifi_event_handler,
                                                        NULL,
                                                        NULL));
    ESP_ERROR_CHECK(esp_event_handler_instance_register(IP_EVENT,
                                                        ESP_EVENT_ANY_ID,
                                                        &wifi_event_handler,
                                                        NULL,
                                                        NULL));

    // 已保存 STA 配置则直接尝试连接
    wifi_config_t wifi_config;
    if (esp_wifi_get_config(WIFI_IF_STA, &wifi_config) == ESP_OK) {
        if (strlen((char *)wifi_config.sta.ssid) > 0) {
            ESP_LOGI(TAG, "Found saved credentials for SSID: %s", wifi_config.sta.ssid);
            update_status("connecting", (char *)wifi_config.sta.ssid, "", "");

            ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_STA));
            ESP_ERROR_CHECK(esp_wifi_start());
            /* 关闭 WiFi 节能：默认 MIN_MODEM 模式让 STA 每 ~300ms 才醒
             * 一次接收，对 ntfy 长连接 streaming 的小包延迟影响明显。
             * 关掉后 ESP32 持续监听，平均功耗增加约 50 mA，对此设备
             * 不构成问题。 */
            ESP_ERROR_CHECK(esp_wifi_set_ps(WIFI_PS_NONE));
            ESP_ERROR_CHECK(esp_wifi_connect());

            if (start_webserver()) {
                update_web_available(true);
            }
            return;
        }
    }

    // 无配置则进入 APSTA 配网模式
    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_APSTA));
    ESP_ERROR_CHECK(configure_softap());
    ESP_ERROR_CHECK(esp_wifi_start());

    ESP_LOGI(TAG, "wifi_init_softap finished. SSID:%s channel:%d",
             EXAMPLE_ESP_WIFI_SSID, 1);

    update_status("ap", EXAMPLE_ESP_WIFI_SSID, "192.168.4.1", "");

    // 启动 DNS 服务器（Captive Portal 用）
    start_dns_server();

    // 启动 Web 服务器
    if (start_webserver()) {
        update_web_available(true);
    }
}
