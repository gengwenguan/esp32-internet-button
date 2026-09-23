#include "web_log.h"

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "freertos/FreeRTOS.h"
#include "esp_log_write.h"

#define WEB_LOG_ENTRY_COUNT     16
#define WEB_LOG_ENTRY_TEXT_SIZE 192

typedef struct {
    uint64_t seq;
    uint16_t len;
    char text[WEB_LOG_ENTRY_TEXT_SIZE];
} web_log_entry_t;

static web_log_entry_t s_entries[WEB_LOG_ENTRY_COUNT];
static size_t s_write_index;
static size_t s_entry_count;
static uint64_t s_next_seq = 1;
static vprintf_like_t s_previous_vprintf;
static bool s_initialized;
static portMUX_TYPE s_lock = portMUX_INITIALIZER_UNLOCKED;

static int web_log_vprintf(const char *format, va_list args)
{
    va_list uart_args;
    va_copy(uart_args, args);
    int result = s_previous_vprintf ? s_previous_vprintf(format, uart_args) : 0;
    va_end(uart_args);

    char text[WEB_LOG_ENTRY_TEXT_SIZE];
    va_list capture_args;
    va_copy(capture_args, args);
    int formatted = vsnprintf(text, sizeof(text), format, capture_args);
    va_end(capture_args);
    if (formatted <= 0) return result;

    size_t len = (size_t)formatted;
    if (len >= sizeof(text)) {
        size_t marker_pos = sizeof(text) - 1 - 4;
        while (marker_pos > 0 &&
               ((unsigned char)text[marker_pos] & 0xC0) == 0x80) {
            marker_pos--; /* 不在 UTF-8 多字节字符中间截断 */
        }
        memcpy(text + marker_pos, "...\n", 4);
        len = marker_pos + 4;
    }

    portENTER_CRITICAL(&s_lock);
    web_log_entry_t *entry = &s_entries[s_write_index];
    entry->seq = s_next_seq++;
    entry->len = (uint16_t)len;
    memcpy(entry->text, text, len);
    s_write_index = (s_write_index + 1) % WEB_LOG_ENTRY_COUNT;
    if (s_entry_count < WEB_LOG_ENTRY_COUNT) s_entry_count++;
    portEXIT_CRITICAL(&s_lock);

    return result;
}

esp_err_t web_log_init(void)
{
    portENTER_CRITICAL(&s_lock);
    if (s_initialized) {
        portEXIT_CRITICAL(&s_lock);
        return ESP_OK;
    }
    s_initialized = true;
    portEXIT_CRITICAL(&s_lock);

    s_previous_vprintf = &vprintf;
    vprintf_like_t previous = esp_log_set_vprintf(web_log_vprintf);
    if (previous != web_log_vprintf) s_previous_vprintf = previous;
    return ESP_OK;
}

esp_err_t web_log_snapshot(uint64_t since, char **out, size_t *out_len,
                           uint64_t *next_cursor, bool *dropped)
{
    if (!out || !out_len || !next_cursor || !dropped) {
        return ESP_ERR_INVALID_ARG;
    }

    size_t needed = 0;
    uint64_t effective_since = since;
    uint64_t snapshot_oldest = 0;
    uint64_t snapshot_latest = 0;
    uint64_t cursor = since;
    bool was_dropped = false;

    portENTER_CRITICAL(&s_lock);
    size_t oldest_index =
        (s_write_index + WEB_LOG_ENTRY_COUNT - s_entry_count) % WEB_LOG_ENTRY_COUNT;
    if (s_entry_count > 0) {
        snapshot_oldest = s_entries[oldest_index].seq;
        size_t newest_index =
            (s_write_index + WEB_LOG_ENTRY_COUNT - 1) % WEB_LOG_ENTRY_COUNT;
        snapshot_latest = s_entries[newest_index].seq;
        if (since > snapshot_latest) {
            effective_since = 0; /* 开发板重启后浏览器仍持有旧游标 */
            cursor = 0;
            was_dropped = true;
        } else if (since != 0 && since + 1 < snapshot_oldest) {
            was_dropped = true;
        }
    } else if (since != 0) {
        effective_since = 0;
        cursor = 0;
        was_dropped = true;
    }

    for (size_t i = 0; i < s_entry_count; i++) {
        const web_log_entry_t *entry =
            &s_entries[(oldest_index + i) % WEB_LOG_ENTRY_COUNT];
        if (entry->seq <= effective_since) continue;
        needed += entry->len;
    }
    portEXIT_CRITICAL(&s_lock);

    char *buffer = malloc(needed + 1);
    if (!buffer) return ESP_ERR_NO_MEM;

    size_t used = 0;
    portENTER_CRITICAL(&s_lock);
    oldest_index =
        (s_write_index + WEB_LOG_ENTRY_COUNT - s_entry_count) % WEB_LOG_ENTRY_COUNT;
    if (s_entry_count > 0) {
        uint64_t current_oldest = s_entries[oldest_index].seq;
        if ((snapshot_oldest != 0 && current_oldest > snapshot_oldest) ||
            (effective_since != 0 && effective_since + 1 < current_oldest)) {
            was_dropped = true;
        }
    }
    for (size_t i = 0; i < s_entry_count; i++) {
        const web_log_entry_t *entry =
            &s_entries[(oldest_index + i) % WEB_LOG_ENTRY_COUNT];
        if (entry->seq <= effective_since || entry->seq > snapshot_latest) continue;
        if (used + entry->len > needed) break;
        memcpy(buffer + used, entry->text, entry->len);
        used += entry->len;
        cursor = entry->seq;
    }
    if (was_dropped && cursor < snapshot_latest && used == 0) {
        cursor = snapshot_latest;
    }
    portEXIT_CRITICAL(&s_lock);

    buffer[used] = '\0';
    *out = buffer;
    *out_len = used;
    *next_cursor = cursor;
    *dropped = was_dropped;
    return ESP_OK;
}
