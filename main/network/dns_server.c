/*
 * DNS Server for Captive Portal
 * Redirects all queries to the SoftAP IP address
 */
#include <string.h>
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "lwip/sockets.h"
#include "lwip/err.h"
#include "lwip/sys.h"

static const char *TAG = "dns_server";
static TaskHandle_t s_dns_server_task_handle = NULL;
static int s_dns_sock = -1;
static volatile bool s_dns_server_running = false;

static void dns_server_task(void *pvParameters)
{
    char rx_buffer[512];
    char tx_buffer[512];
    int sock = -1;
    struct sockaddr_in dest_addr = {0};

    dest_addr.sin_addr.s_addr = htonl(INADDR_ANY);
    dest_addr.sin_family = AF_INET;
    dest_addr.sin_port = htons(53);

    sock = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (sock < 0) {
        ESP_LOGE(TAG, "Unable to create socket: errno %d", errno);
        s_dns_server_running = false;
        s_dns_server_task_handle = NULL;
        vTaskDelete(NULL);
        return;
    }
    s_dns_sock = sock;

    int err = bind(sock, (struct sockaddr *)&dest_addr, sizeof(dest_addr));
    if (err < 0) {
        ESP_LOGE(TAG, "Socket unable to bind: errno %d", errno);
        close(sock);
        s_dns_sock = -1;
        s_dns_server_running = false;
        s_dns_server_task_handle = NULL;
        vTaskDelete(NULL);
        return;
    }

    ESP_LOGI(TAG, "DNS Server started on port 53");

    struct sockaddr_in source_addr;

    while (s_dns_server_running) {
        socklen_t socklen = sizeof(source_addr);
        int len = recvfrom(sock, rx_buffer, sizeof(rx_buffer) - 1, 0, (struct sockaddr *)&source_addr, &socklen);

        if (len < 0) {
            if (s_dns_server_running) {
                ESP_LOGE(TAG, "recvfrom failed: errno %d", errno);
            }
            break;
        }

        if (len > 12) {
            memcpy(tx_buffer, rx_buffer, len);

            tx_buffer[2] |= 0x84;
            if ((tx_buffer[2] & 0x78) == 0) {
                tx_buffer[3] &= 0xF0;
            }

            tx_buffer[6] = 0x00;
            tx_buffer[7] = 0x01;

            int qname_len = 0;
            char *p = rx_buffer + 12;
            while (p < rx_buffer + len && *p != 0) {
                qname_len++;
                p++;
            }
            if (p >= rx_buffer + len) {
                continue;
            }
            qname_len++;

            int qtype_offset = 12 + qname_len;

            if (qtype_offset + 4 <= len) {
                if (rx_buffer[qtype_offset] == 0x00 && rx_buffer[qtype_offset + 1] == 0x01) {
                    int ans_offset = len;

                    if (ans_offset + 16 <= sizeof(tx_buffer)) {
                        tx_buffer[ans_offset++] = 0xC0;
                        tx_buffer[ans_offset++] = 0x0C;

                        tx_buffer[ans_offset++] = 0x00;
                        tx_buffer[ans_offset++] = 0x01;

                        tx_buffer[ans_offset++] = 0x00;
                        tx_buffer[ans_offset++] = 0x01;

                        tx_buffer[ans_offset++] = 0x00;
                        tx_buffer[ans_offset++] = 0x00;
                        tx_buffer[ans_offset++] = 0x00;
                        tx_buffer[ans_offset++] = 0x3C;

                        tx_buffer[ans_offset++] = 0x00;
                        tx_buffer[ans_offset++] = 0x04;

                        tx_buffer[ans_offset++] = 192;
                        tx_buffer[ans_offset++] = 168;
                        tx_buffer[ans_offset++] = 4;
                        tx_buffer[ans_offset++] = 1;

                        if (sendto(sock, tx_buffer, ans_offset, 0, (struct sockaddr *)&source_addr, sizeof(source_addr)) < 0) {
                            ESP_LOGW(TAG, "sendto failed: errno %d", errno);
                        }
                    }
                }
            }
        }
    }

    if (s_dns_sock == sock) {
        close(sock);
        s_dns_sock = -1;
    }
    s_dns_server_running = false;
    s_dns_server_task_handle = NULL;
    vTaskDelete(NULL);
}

void start_dns_server(void)
{
    if (s_dns_server_task_handle) {
        ESP_LOGW(TAG, "DNS server already running");
        return;
    }
    s_dns_server_running = true;
    xTaskCreate(dns_server_task, "dns_server", 4096, NULL, 5, &s_dns_server_task_handle);
}

void stop_dns_server(void)
{
    if (s_dns_server_task_handle) {
        s_dns_server_running = false;
        if (s_dns_sock >= 0) {
            shutdown(s_dns_sock, SHUT_RDWR);
            close(s_dns_sock);
            s_dns_sock = -1;
        }
    }
}
