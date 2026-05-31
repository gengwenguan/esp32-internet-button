#ifndef NTFY_POLLER_H
#define NTFY_POLLER_H

#include "esp_err.h"

/**
 * @brief 启动 ntfy 轮询任务
 *
 * 任务每隔配置的间隔从 NVS 读取最新参数（URL/间隔/开关），
 * 拉取 `?poll=1[&since=<last_id>]` 的 JSON 流，发现新消息时
 * 触发 servo_click(），仅记录最后一条消息 id 用于下一次轮询。
 */
esp_err_t ntfy_poller_start(void);

#endif // NTFY_POLLER_H
