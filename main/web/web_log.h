#ifndef WEB_LOG_H
#define WEB_LOG_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "esp_err.h"

/**
 * @brief 安装日志镜像输出
 *
 * 保留原有 UART 输出，同时把最近日志写入固定容量环形缓冲区。
 * 本函数幂等。
 */
esp_err_t web_log_init(void);

/**
 * @brief 复制指定游标之后的日志
 *
 * @param since        上次读取到的日志序号；0 表示读取当前保留的全部日志
 * @param out          返回堆分配的文本，调用方负责 free()
 * @param out_len      返回文本字节数
 * @param next_cursor  返回本次最后一条日志序号
 * @param dropped      since 对应的旧日志是否已被环形缓冲区覆盖
 */
esp_err_t web_log_snapshot(uint64_t since, char **out, size_t *out_len,
                           uint64_t *next_cursor, bool *dropped);

#endif // WEB_LOG_H
