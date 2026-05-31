/*
 * SPDX-FileCopyrightText: 2010-2022 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: CC0-1.0
 */

#include <stdio.h>
#include "sdkconfig.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_log.h"

#include "nvs_flash.h"

#include "app_config.h"
#include "wifi_prov.h"
#include "servo.h"
#include "ntfy_poller.h"
#include "mqtt_listener.h"

static const char *TAG = "main";

void app_main(void)
{
    ESP_LOGI(TAG, "ESP32 Internet Button starting...");

    // 0. 初始化 NVS（app_config 与 wifi 都依赖它）
    esp_err_t ret = nvs_flash_init();
    if (ret == ESP_ERR_NVS_NO_FREE_PAGES || ret == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_ERROR_CHECK(nvs_flash_erase());
        ret = nvs_flash_init();
    }
    ESP_ERROR_CHECK(ret);

    // 1. 加载持久化配置（NVS）
    ESP_ERROR_CHECK(app_config_init());

    // 2. 初始化舵机并按当前配置归位
    app_config_t cfg;
    app_config_get(&cfg);
    ESP_ERROR_CHECK(servo_init());
    servo_set_angle(cfg.servo_idle_angle);

    // 3. 启动 WiFi 配网（NVS / 网络栈 / SoftAP+STA / Web 服务）
    wifi_prov_init();

    // 4. 启动 MQTT 监听任务（连 EMQX 公共 broker，国内秒级触达）
    //    ntfy 长连接代码保留在仓库中作为冗余备份方案，但默认不启动。
    //    如需启用：取消下面 ntfy_poller_start() 的注释即可。
    // ESP_ERROR_CHECK(ntfy_poller_start());
    ESP_ERROR_CHECK(mqtt_listener_start());
}
