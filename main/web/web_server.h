#ifndef WEB_SERVER_H
#define WEB_SERVER_H

#include "esp_http_server.h"

/**
 * @brief 启动 Web 服务器（用于配网）
 * @return httpd_handle_t 成功返回 server handle, 失败返回 NULL
 */
httpd_handle_t start_webserver(void);

#endif // WEB_SERVER_H
