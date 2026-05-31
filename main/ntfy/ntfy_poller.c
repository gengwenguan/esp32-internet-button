#include "ntfy_poller.h"
#include "app_config.h"
#include "servo.h"

#include <string.h>
#include <stdlib.h>
#include <stdio.h>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_log.h"
#include "esp_http_client.h"
#include "esp_crt_bundle.h"
#include "esp_netif.h"
#include "esp_timer.h"
#include "lwip/netdb.h"
#include "lwip/sockets.h"

static const char *TAG = "ntfy_poller";

#define LAST_ID_MAX_LEN     48
#define LINE_BUF_MAX_LEN    2048
#define READ_BUF_LEN        512

/* 长连接读超时（毫秒）。ntfy.sh 默认每 45s 推一次 keepalive，
 * 因此正常情况下不到 50s 必有数据可读；超过即视为连接异常，断开重连。
 *
 * 这里取 50s 而非更宽松的 60s，目的是在 CMCC ↔ ntfy.sh 链路被中间设备
 * "攒包"时尽快主动断开重连，争取重新命中一个新的 NAT/会话槽位，
 * 把单次长静默切成多次较短重试。
 *
 * 注意：esp_http_client 的 timeout_ms 在手动 open+read 模式下并不可靠，
 *       我们在 read 循环里用 esp_timer 自己计时兜底。 */
#define READ_TIMEOUT_MS     50000

/* read 循环内的诊断打印间隔：每隔这么久强制输出一行 alive 日志，
 * 即使没有任何字节到达，便于事后从串口判断是"链路真静默"还是
 * "字节已到但行未闭合"。 */
#define DIAG_LOG_INTERVAL_MS 5000

/* 用于让 lwip 自身在网络静默时探测半开连接：
 *   连接 idle KEEPALIVE_IDLE_S 秒后，每 KEEPALIVE_INTVL_S 秒一次探测，
 *   连续 KEEPALIVE_CNT 次失败即放弃 → esp_http_client_read 返回错误。
 * 总检测时间 ≈ KEEPALIVE_IDLE_S + KEEPALIVE_INTVL_S * KEEPALIVE_CNT。
 *
 * idle 缩到 15s（原 30s）是为了让 lwip 主动给中间链路发 TCP keepalive
 * 探测包，"喂活"被 NAT/DPI 设备攒包的会话，缓解长 idle 静默。
 *
 * 名字不能用 TCP_KEEPIDLE / TCP_KEEPINTVL / TCP_KEEPCNT，
 * 这些是 lwip <sockets.h> 里的宏，会冲突。 */
#define KEEPALIVE_IDLE_S    15
#define KEEPALIVE_INTVL_S   5
#define KEEPALIVE_CNT       3

/* 重连退避：1s 起步指数翻倍，封顶 60s。 */
#define BACKOFF_INIT_S      1
#define BACKOFF_MAX_S       60

/* 被限流（HTTP 429）后的冷却时间。 */
#define COOLDOWN_429_S      120

/* 等待 IP / 配置就绪时的轮询间隔。 */
#define IDLE_RECHECK_MS     2000

static char s_last_id[LAST_ID_MAX_LEN] = {0};

typedef struct {
    char   line[LINE_BUF_MAX_LEN];
    size_t line_len;
    bool   line_overflow;
} line_buf_t;

static bool sta_has_ip(void)
{
    esp_netif_t *netif = esp_netif_get_handle_from_ifkey("WIFI_STA_DEF");
    if (!netif) return false;

    esp_netif_ip_info_t info = {0};
    if (esp_netif_get_ip_info(netif, &info) == ESP_OK && info.ip.addr != 0) {
        return true;
    }

    /* IPv4 不可用时，再看是否拿到了 IPv6 全球/ULA 地址 */
    esp_ip6_addr_t ip6[CONFIG_LWIP_IPV6_NUM_ADDRESSES];
    int n = esp_netif_get_all_ip6(netif, ip6);
    for (int i = 0; i < n; i++) {
        esp_ip6_addr_type_t t = esp_netif_ip6_get_addr_type(&ip6[i]);
        if (t == ESP_IP6_ADDR_IS_GLOBAL ||
            t == ESP_IP6_ADDR_IS_UNIQUE_LOCAL) {
            return true;
        }
    }
    return false;
}

/**
 * 从一行 JSON 文本中抽取 "<key>":"<value>" 中的字符串值。
 * 仅支持简单字符串（不解析 \" 转义），但对 ntfy 关心的
 * id / event 等字段足够。
 */
static bool extract_string_field(const char *line, const char *key,
                                  char *out, size_t out_len)
{
    if (!line || !key || !out || out_len == 0) return false;

    char needle[24];
    int needle_len = snprintf(needle, sizeof(needle), "\"%s\"", key);
    if (needle_len <= 0 || needle_len >= (int)sizeof(needle)) return false;

    const char *cursor = line;
    while ((cursor = strstr(cursor, needle)) != NULL) {
        const char *p = cursor + needle_len;
        while (*p && (*p == ' ' || *p == ':' || *p == '\t')) p++;
        if (*p != '"') {
            cursor++;
            continue;
        }
        p++;
        const char *start = p;
        while (*p && *p != '"') p++;
        if (*p != '"') return false;
        size_t vlen = (size_t)(p - start);
        if (vlen == 0) return false;
        if (vlen >= out_len) vlen = out_len - 1;
        memcpy(out, start, vlen);
        out[vlen] = '\0';
        return true;
    }
    return false;
}

/**
 * 处理服务器推送的一行 JSON：
 *   event=open / keepalive / poll_request：忽略（其 id 不在 ntfy 消息缓存中，
 *      若拿来作为 since 参数，ntfy 会回退为"返回缓存里全部消息"，造成历史回放）
 *   event=message（或缺省）：通过统一入口触发点击并更新 s_last_id 作为续传基线
 */
/* 在 mqtt_listener.c 中实现的统一去重触发入口；这里用 extern 声明，
 * 不放进任何头文件，避免污染公共 API。 */
extern void mqtt_listener_external_trigger(const char *src);

static void process_line(const char *line, const app_config_t *cfg)
{
    (void)cfg;  /* cfg 当前未直接使用，触发参数由统一入口从 app_config 现取 */
    if (!line || line[0] == '\0') return;

    char id_buf[LAST_ID_MAX_LEN];
    if (!extract_string_field(line, "id", id_buf, sizeof(id_buf))) {
        return;
    }

    char event_buf[32];
    bool has_event = extract_string_field(line, "event", event_buf, sizeof(event_buf));

    /* 非 message 事件：打印一行便于观察链路连通性，但绝不更新 s_last_id ——
     * 否则下次重连用它当 since 会被 ntfy 当作未知 id，触发"全量历史回放"。 */
    if (has_event && strcmp(event_buf, "message") != 0) {
        ESP_LOGI(TAG, "Stream alive: event=%s id=%s", event_buf, id_buf);
        return;
    }

    if (s_last_id[0] == '\0') {
        ESP_LOGI(TAG, "Baseline last id=%s (no click)", id_buf);
    } else if (strcmp(id_buf, s_last_id) != 0) {
        ESP_LOGI(TAG, "New message detected: %s -> %s", s_last_id, id_buf);
        /* 走统一入口：与 mqtt 路径共用 5s 去重窗口，
         * 避免同一条消息双路同时到达时连点两次。 */
        mqtt_listener_external_trigger("ntfy");
    }
    strlcpy(s_last_id, id_buf, sizeof(s_last_id));
}

static void feed_char(line_buf_t *lb, char c, const app_config_t *cfg)
{
    if (c == '\n') {
        if (lb->line_len > 0) {
            if (lb->line_overflow) {
                ESP_LOGW(TAG, "line exceeded %d bytes, dropped", LINE_BUF_MAX_LEN);
            } else {
                lb->line[lb->line_len] = '\0';
                process_line(lb->line, cfg);
            }
        }
        lb->line_len = 0;
        lb->line_overflow = false;
    } else if (c == '\r') {
        /* skip */
    } else {
        if (lb->line_len + 1 < sizeof(lb->line)) {
            lb->line[lb->line_len++] = c;
        } else {
            lb->line_overflow = true;
        }
    }
}

/**
 * 把用户配置的 URL（可能带 ?poll=1 等查询参数）转换成长连接订阅 URL：
 *   去掉用户原有 query，再视情况追加 ?since=<last_id>。
 *
 * 注意：用户原 URL 中的其它 query 参数会被丢弃；ntfy 公共服务一般
 * 仅会有 poll=1，没有副作用。
 */
static void build_subscribe_url(const char *base_url, const char *since_id,
                                 char *out, size_t out_len)
{
    const char *q = strchr(base_url, '?');
    size_t base_len = q ? (size_t)(q - base_url) : strlen(base_url);
    if (base_len >= out_len) base_len = out_len - 1;
    memcpy(out, base_url, base_len);
    out[base_len] = '\0';

    if (since_id && since_id[0] != '\0') {
        size_t cur = strlen(out);
        snprintf(out + cur, out_len - cur, "?since=%s", since_id);
    }
}

/**
 * 把 URL 中的主机名替换为指定地址族的字面量：
 *   AF_INET  → "http://1.2.3.4/path"
 *   AF_INET6 → "http://[2a01:....]/path"
 *
 * 解析失败时返回 false，调用方应继续使用原 URL 或尝试另一地址族。
 *
 * 这是国内 CMCC 等网络下绕开"某条公网路径质量极差"的关键：
 * 由我们自己挑地址族，不让 lwip getaddrinfo 默认行为决定。
 */
static bool rewrite_url_to_family(const char *url_in, int family,
                                  char *url_out, size_t out_len)
{
    /* 解析 scheme */
    const char *scheme_end = strstr(url_in, "://");
    if (!scheme_end) return false;
    size_t scheme_len = (size_t)(scheme_end - url_in);

    const char *host_start = scheme_end + 3;

    /* 已经是 [ipv6] 字面量 → 不再处理 */
    if (*host_start == '[') return false;

    /* host 直到 ':' 或 '/' 或 '?' 或末尾 */
    const char *host_end = host_start;
    while (*host_end && *host_end != '/' && *host_end != ':' &&
           *host_end != '?' && *host_end != '#') {
        host_end++;
    }
    size_t host_len = (size_t)(host_end - host_start);
    if (host_len == 0 || host_len >= 128) return false;

    char host[128];
    memcpy(host, host_start, host_len);
    host[host_len] = '\0';

    /* 已经是 IPv4 字面量（例如 1.2.3.4）→ 不必重写 */
    if (family == AF_INET) {
        struct in_addr tmp;
        if (inet_pton(AF_INET, host, &tmp) == 1) return false;
    }

    struct addrinfo hints = {
        .ai_family   = family,
        .ai_socktype = SOCK_STREAM,
    };
    struct addrinfo *res = NULL;
    int gai = lwip_getaddrinfo(host, NULL, &hints, &res);
    if (gai != 0 || !res) {
        ESP_LOGW(TAG, "%s lookup for %s failed: %d",
                 family == AF_INET6 ? "AAAA" : "A", host, gai);
        if (res) lwip_freeaddrinfo(res);
        return false;
    }

    char ip_str[64] = {0};
    bool ok = false;
    if (family == AF_INET6) {
        struct sockaddr_in6 *sa6 = (struct sockaddr_in6 *)res->ai_addr;
        ok = inet_ntop(AF_INET6, &sa6->sin6_addr, ip_str, sizeof(ip_str)) != NULL;
    } else {
        struct sockaddr_in *sa4 = (struct sockaddr_in *)res->ai_addr;
        ok = inet_ntop(AF_INET, &sa4->sin_addr, ip_str, sizeof(ip_str)) != NULL;
    }
    lwip_freeaddrinfo(res);
    if (!ok) return false;

    int n;
    if (family == AF_INET6) {
        n = snprintf(url_out, out_len, "%.*s://[%s]%s",
                     (int)scheme_len, url_in, ip_str, host_end);
    } else {
        n = snprintf(url_out, out_len, "%.*s://%s%s",
                     (int)scheme_len, url_in, ip_str, host_end);
    }
    if (n <= 0 || (size_t)n >= out_len) return false;

    ESP_LOGI(TAG, "Resolved %s -> %s", host, ip_str);
    return true;
}

/**
 * 建立一次长连接订阅：发起请求 → 流式读取 → 阻塞直到断开或错误。
 * 返回：
 *   ESP_OK            正常关闭（立即重连）
 *   ESP_ERR_TIMEOUT   被限流 / 读超时（需较长冷却）
 *   其它              连接 / IO 错误（指数退避）
 */
static esp_err_t subscribe_once(const char *base_url)
{
    char url[APP_CONFIG_NTFY_URL_MAX_LEN + LAST_ID_MAX_LEN + 16];
    build_subscribe_url(base_url, s_last_id, url, sizeof(url));

    /* 提取原始 hostname，用于 Host: 头（HTTP virtual hosting） */
    char orig_host[128] = {0};
    {
        const char *scheme_end = strstr(url, "://");
        if (scheme_end) {
            const char *hs = scheme_end + 3;
            const char *he = hs;
            while (*he && *he != '/' && *he != ':' && *he != '?' && *he != '#') he++;
            size_t hl = (size_t)(he - hs);
            if (hl > 0 && hl < sizeof(orig_host)) {
                memcpy(orig_host, hs, hl);
                orig_host[hl] = '\0';
            }
        }
    }

    /* 判断是否 https：HTTPS 下不能再做 IP 字面量重写——
     * 一旦 host 变成 IP，TLS 的 SNI / 证书 CN/SAN 校验都会失败。
     * 走 HTTPS 时直接交给底层 lwip 用域名 getaddrinfo 解析。 */
    bool is_https = (strncmp(url, "https://", 8) == 0);

    /* HTTP 场景下：优先 IPv4 直连；解析失败再回退 IPv6；都失败则用原 URL，
     * 让 lwip 自行做 getaddrinfo（默认行为）。
     *
     * 选择 IPv4 优先的原因：CMCC 等国内运营商到 ntfy.sh (Hetzner)
     * 的 IPv6 路径在某些时段会出现下行小包大量延迟（连续 6+ 分钟收不到
     * keepalive），而 IPv4 路径在同时段可正常收发。 */
    char url_alt[sizeof(url) + 80];
    const char *final_url = url;
    bool using_literal = false;
    if (!is_https) {
        if (rewrite_url_to_family(url, AF_INET, url_alt, sizeof(url_alt))) {
            final_url = url_alt;
            using_literal = true;
        } else if (rewrite_url_to_family(url, AF_INET6, url_alt, sizeof(url_alt))) {
            final_url = url_alt;
            using_literal = true;
        }
    }

    ESP_LOGI(TAG, "Subscribing: %s", final_url);

    esp_http_client_config_t cfg = {
        .url                   = final_url,
        .timeout_ms            = READ_TIMEOUT_MS,
        .keep_alive_enable     = true,
        .keep_alive_idle       = KEEPALIVE_IDLE_S,
        .keep_alive_interval   = KEEPALIVE_INTVL_S,
        .keep_alive_count      = KEEPALIVE_CNT,
        .disable_auto_redirect = false,
        /* HTTPS 必须告知 TLS 用什么 CA 校验对端证书，否则 esp-tls 会报：
         *   "No server verification option set in esp_tls_cfg_t structure"
         * 这里挂上 IDF 内置的 mbedTLS 根证书 bundle（已在 sdkconfig
         * 通过 CONFIG_MBEDTLS_CERTIFICATE_BUNDLE_DEFAULT_FULL=y 启用），
         * 覆盖 ntfy.sh 当前的签发 CA。HTTP 场景留空即可，esp_http_client
         * 会按 scheme 自动决定是否走 TLS。 */
        .crt_bundle_attach     = esp_crt_bundle_attach,
    };

    esp_http_client_handle_t client = esp_http_client_init(&cfg);
    if (!client) return ESP_FAIL;

    /* 用 IP 字面量连接时必须显式设置 Host 头，否则 ntfy 的虚拟主机
     * 会因 Host: <IP> 不匹配而 404。 */
    if (using_literal && orig_host[0]) {
        esp_http_client_set_header(client, "Host", orig_host);
    }
    /* 模拟 curl 的请求头，避免 nginx/ntfy 对 UA 做差异化处理。 */
    esp_http_client_set_header(client, "User-Agent", "curl/8.7.1");
    esp_http_client_set_header(client, "Accept", "*/*");
    /* 主动声明不做内容缓冲（虽然 ntfy 已是 chunked，仍属保险）。 */
    esp_http_client_set_header(client, "Cache-Control", "no-cache");

    esp_err_t ret = ESP_OK;

    int64_t t0 = esp_timer_get_time();
    ESP_LOGI(TAG, "calling esp_http_client_open ...");
    esp_err_t err = esp_http_client_open(client, 0);
    int64_t open_ms = (esp_timer_get_time() - t0) / 1000;
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "open failed after %lld ms: %s",
                 (long long)open_ms, esp_err_to_name(err));
        ret = err;
        goto done;
    }
    ESP_LOGI(TAG, "open succeeded in %lld ms", (long long)open_ms);

    /* chunked 编码下 fetch_headers 可能返回 -1（content-length 未知），
     * 但只要响应头读到了即可。这里也打印耗时，定位是否卡在响应头。 */
    t0 = esp_timer_get_time();
    int hdr_ret = esp_http_client_fetch_headers(client);
    int64_t hdr_ms = (esp_timer_get_time() - t0) / 1000;
    ESP_LOGI(TAG, "fetch_headers returned %d in %lld ms",
             hdr_ret, (long long)hdr_ms);

    int status = esp_http_client_get_status_code(client);
    ESP_LOGI(TAG, "HTTP status: %d", status);
    if (status == 429) {
        ESP_LOGW(TAG, "Rate limited (HTTP 429), cooling down");
        ret = ESP_ERR_TIMEOUT;
        goto done;
    }
    if (status < 200 || status >= 300) {
        ESP_LOGW(TAG, "HTTP status %d for %s", status, url);
        ret = ESP_FAIL;
        goto done;
    }

    /* 行缓冲较大，放堆上避免压栈。 */
    line_buf_t *lb = (line_buf_t *)calloc(1, sizeof(line_buf_t));
    if (!lb) {
        ret = ESP_ERR_NO_MEM;
        goto done;
    }

    /* 进入流时 snapshot 一份配置；URL 由外层任务监控变化。 */
    app_config_t cfg_snapshot;
    app_config_get(&cfg_snapshot);
    char watched_url[APP_CONFIG_NTFY_URL_MAX_LEN];
    strlcpy(watched_url, cfg_snapshot.ntfy_url, sizeof(watched_url));

    char read_buf[READ_BUF_LEN];
    int64_t last_data_us = esp_timer_get_time();
    /* 累计自上次 read 返回字节后又流过的字节数 / 已尝试的零字节读次数，
     * 用于诊断打印——区分"链路真静默"还是"涓流但未凑出整行"。 */
    int64_t last_diag_us = last_data_us;
    uint32_t bytes_since_diag = 0;
    uint32_t zero_reads_since_diag = 0;
    while (true) {
        int n = esp_http_client_read(client, read_buf, sizeof(read_buf));
        if (n < 0) {
            ESP_LOGW(TAG, "read error %d", n);
            ret = ESP_FAIL;
            break;
        }
        if (n == 0) {
            if (esp_http_client_is_complete_data_received(client)) {
                ESP_LOGI(TAG, "Server closed stream");
                ret = ESP_OK;
                break;
            }
            zero_reads_since_diag++;
            /* 读到 0 字节但流未结束：可能是底层 select 短暂超时。
             * 自己计时累计：超过 READ_TIMEOUT_MS 一直没数据，判定连接失活，
             * 主动断开重连（ntfy 每 45s 必有 keepalive，超过 50s 一定异常）。 */
            int64_t idle_ms = (esp_timer_get_time() - last_data_us) / 1000;
            if (idle_ms >= READ_TIMEOUT_MS) {
                ESP_LOGW(TAG, "No data for %lld ms, treating as disconnect",
                         (long long)idle_ms);
                ret = ESP_ERR_TIMEOUT;
                break;
            }
            /* 让出 CPU 一小会儿，避免空转占满任务调度。 */
            vTaskDelay(pdMS_TO_TICKS(200));
        } else {
            last_data_us = esp_timer_get_time();
            bytes_since_diag += (uint32_t)n;
            for (int i = 0; i < n; i++) {
                feed_char(lb, read_buf[i], &cfg_snapshot);
            }
        }

        /* 周期性诊断日志：即使 read 一直返回 0，也每 DIAG_LOG_INTERVAL_MS
         * 打一行 alive，能直接区分以下两种情况：
         *   1) 链路真静默：bytes=0 zero_reads 持续涨（CMCC/DPI 攒包）
         *   2) 涓流但未成行：bytes>0 但代码没 process_line（行解析 bug） */
        int64_t now_us = esp_timer_get_time();
        if ((now_us - last_diag_us) / 1000 >= DIAG_LOG_INTERVAL_MS) {
            int64_t idle_ms = (now_us - last_data_us) / 1000;
            ESP_LOGI(TAG,
                     "alive: bytes=%lu zero_reads=%lu idle=%lldms",
                     (unsigned long)bytes_since_diag,
                     (unsigned long)zero_reads_since_diag,
                     (long long)idle_ms);
            bytes_since_diag = 0;
            zero_reads_since_diag = 0;
            last_diag_us = now_us;
        }

        /* 检测配置 / 网络变化：URL 变了或断网，立即结束本次订阅。
         * 舵机相关参数允许热更新到 snapshot。 */
        app_config_t now_cfg;
        app_config_get(&now_cfg);
        if (!now_cfg.ntfy_enabled ||
            strcmp(now_cfg.ntfy_url, watched_url) != 0 ||
            !sta_has_ip()) {
            ESP_LOGI(TAG, "Config or network changed, ending subscription");
            ret = ESP_OK;
            break;
        }
        cfg_snapshot.servo_press_angle = now_cfg.servo_press_angle;
        cfg_snapshot.servo_idle_angle  = now_cfg.servo_idle_angle;
        cfg_snapshot.servo_hold_ms     = now_cfg.servo_hold_ms;
    }

    free(lb);

done:
    esp_http_client_close(client);
    esp_http_client_cleanup(client);
    return ret;
}

static void ntfy_poller_task(void *arg)
{
    ESP_LOGI(TAG, "ntfy subscriber task started");
    char last_url[APP_CONFIG_NTFY_URL_MAX_LEN] = {0};
    int backoff_s = BACKOFF_INIT_S;

    for (;;) {
        app_config_t cfg;
        app_config_get(&cfg);

        if (!cfg.ntfy_enabled || cfg.ntfy_url[0] == '\0' || !sta_has_ip()) {
            vTaskDelay(pdMS_TO_TICKS(IDLE_RECHECK_MS));
            continue;
        }

        if (strcmp(last_url, cfg.ntfy_url) != 0) {
            ESP_LOGI(TAG, "URL changed, resetting baseline");
            s_last_id[0] = '\0';
            strlcpy(last_url, cfg.ntfy_url, sizeof(last_url));
        }

        esp_err_t r = subscribe_once(cfg.ntfy_url);

        int wait_s;
        if (r == ESP_ERR_TIMEOUT) {
            /* 429 或读超时——较长冷却，避免雪上加霜 */
            wait_s = COOLDOWN_429_S;
            backoff_s = BACKOFF_INIT_S;
        } else if (r == ESP_OK) {
            /* 服务端正常关闭：立即重连 */
            wait_s = 1;
            backoff_s = BACKOFF_INIT_S;
        } else {
            /* 其它错误：指数退避 */
            wait_s = backoff_s;
            backoff_s = (backoff_s * 2 > BACKOFF_MAX_S) ? BACKOFF_MAX_S : backoff_s * 2;
        }

        ESP_LOGI(TAG, "Next reconnect in %ds", wait_s);
        vTaskDelay(pdMS_TO_TICKS((uint32_t)wait_s * 1000));
    }
}

esp_err_t ntfy_poller_start(void)
{
    BaseType_t ok = xTaskCreate(ntfy_poller_task, "ntfy_poller", 8192, NULL, 5, NULL);
    return ok == pdPASS ? ESP_OK : ESP_FAIL;
}
