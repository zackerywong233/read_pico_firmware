/*
 * SPDX-FileCopyrightText: 2026 mindreset
 * SPDX-License-Identifier: Apache-2.0
 *
 * 中文：按需启停的手机扫码无线传书/传字体/传壁纸/文件管理服务（平时 0mA 彻底断电，5 分钟闲置自动关闭）。
 *       支持最多 10 组 2.4GHz Wi-Fi 自动扫描择优直连、手机端扫描/管理列表，以及机身 NVS +
 *       TF 卡硬件绑定 AES-256-GCM 加密备份（/sdcard/.picopure/wifi.enc）。
 *
 * English: On-demand QR-code wireless book/font/dict/wallpaper transfer and file management
 * portal (0mA when inactive; multi-Wi-Fi 2.4GHz scan-then-connect with APSTA fallback;
 * NVS + hardware-bound AES-256-GCM SD backup; 300s idle auto-off).
 *
 * 冻结：仅在进入 VIEW_WIFI_TRANSFER 时初始化 esp_wifi，退出或满 300s 无请求立即 deinit 释放射频；
 *       绝不将 Wi-Fi 凭证写入 /ReadingData/ (ORD-1)，且网页端绝不回显明文密码。
 * Frozen: Initialize esp_wifi strictly inside VIEW_WIFI_TRANSFER and deinitialize
 * immediately upon exit or 300s inactivity timeout; never write credentials into ORD-1
 * or expose plaintext passwords over HTTP.
 */

#include "pp_board_read_pico.h"
#include "pp_wifi_vault.h"

#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <unistd.h>

#include "esp_event.h"
#include "esp_http_server.h"
#include "esp_log.h"
#include "esp_mac.h"
#include "esp_netif.h"
#include "esp_ota_ops.h"
#include "esp_random.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "esp_wifi.h"
#include "freertos/FreeRTOS.h"
#include "freertos/event_groups.h"
#include "freertos/task.h"
#include "mdns.h"
#include "nvs.h"
#include "nvs_flash.h"

static const char *TAG = "pp_portal";

#define PORTAL_IDLE_TIMEOUT_SEC   300U
#define WIFI_CONNECT_BUDGET_MS    7000U
#define WIFI_SCAN_TIMEOUT_MS      4000U
#define WIFI_MAX_CACHED_SCANS     20
#define WIFI_VAULT_SD_DIR         "/sdcard/.picopure"
#define WIFI_VAULT_SD_PATH        "/sdcard/.picopure/wifi.enc"

#define WIFI_STA_STARTED_BIT      BIT0
#define WIFI_STA_CONNECTED_BIT    BIT1
#define WIFI_STA_DISCONN_BIT      BIT2
#define WIFI_SCAN_DONE_BIT        BIT3

static bool                s_netif_inited     = false;
static esp_netif_t        *s_sta_netif        = NULL;
static esp_netif_t        *s_ap_netif         = NULL;
static EventGroupHandle_t  s_wifi_evg         = NULL;
static httpd_handle_t      s_httpd            = NULL;
static bool                s_portal_up        = false;
static volatile bool       s_stopping         = false;
static volatile bool       s_ota_reboot_pend  = false;
static bool                s_ota_reboot_shown = false;
static uint64_t            s_ota_reboot_at_ms = 0;
static bool                s_portal_is_sta    = false;
static bool                s_scan_busy        = false;
static bool                s_mdns_started     = false;
static bool                s_pin_required     = false;
static char                s_session_pin[8]   = { 0 };
static uint8_t             s_pin_fail_cnt     = 0;
static uint64_t            s_pin_lockout_ms   = 0;
static uint64_t            s_last_req_ms      = 0;
static volatile uint8_t    s_last_disconn_rsn = 0;
static char                s_sta_ip[32]       = { 0 };
static char                s_active_ssid[36]  = { 0 };
static char                s_status_msg[128]  = { 0 };
static portMUX_TYPE        s_portal_mux       = portMUX_INITIALIZER_UNLOCKED;

static pp_wifi_store_t     s_wifi_store;
static pp_wifi_scan_ap_t   s_cached_scans[WIFI_MAX_CACHED_SCANS];
static int                 s_cached_scan_cnt  = 0;

static void touch_activity(const char *msg) {
    uint64_t now_ms = (uint64_t)(esp_timer_get_time() / 1000LL);
    size_t len = (msg && msg[0]) ? strlen(msg) : 0U;
    if (len >= sizeof(s_status_msg)) len = sizeof(s_status_msg) - 1U;
    portENTER_CRITICAL(&s_portal_mux);
    s_last_req_ms = now_ms;
    if (len > 0U) {
        memcpy(s_status_msg, msg, len);
        s_status_msg[len] = '\0';
    }
    portEXIT_CRITICAL(&s_portal_mux);
}

/* ---- URL 解码、JSON 转义与安全路径沙箱 / URL, JSON & Sandbox Helpers ---- */

static void url_decode(const char *src, char *dst, size_t cap) {
    size_t o = 0;
    for (size_t i = 0; src[i] && o + 1 < cap; ++i) {
        if (src[i] == '%' && isxdigit((unsigned char)src[i + 1]) && isxdigit((unsigned char)src[i + 2])) {
            char hex[3] = { src[i + 1], src[i + 2], 0 };
            dst[o++] = (char)strtol(hex, NULL, 16);
            i += 2;
        } else if (src[i] == '+') {
            dst[o++] = ' ';
        } else {
            dst[o++] = src[i];
        }
    }
    dst[o] = '\0';
}

static void json_escape(const char *src, char *dst, size_t cap) {
    if (!dst || cap == 0) return;
    size_t o = 0;
    for (size_t i = 0; src && src[i]; ) {
        unsigned char c = (unsigned char)src[i];
        if (c == '"' || c == '\\') {
            if (o + 2 >= cap) break;
            dst[o++] = '\\';
            dst[o++] = (char)c;
            i++;
        } else if (c < 0x20U) {
            if (o + 1 >= cap) break;
            dst[o++] = ' ';
            i++;
        } else if (c < 0x80U) {
            if (o + 1 >= cap) break;
            dst[o++] = (char)c;
            i++;
        } else {
            // 按完整 UTF-8 码点复制，严防缓冲区边界劈开多字节汉字造成非法 JSON。
            // Copy complete UTF-8 sequences only so truncation never emits invalid mid-glyph bytes.
            size_t seq = 1U;
            if ((c & 0xE0U) == 0xC0U && ((unsigned char)src[i + 1] & 0xC0U) == 0x80U) {
                seq = 2U;
            } else if ((c & 0xF0U) == 0xE0U &&
                       ((unsigned char)src[i + 1] & 0xC0U) == 0x80U &&
                       ((unsigned char)src[i + 2] & 0xC0U) == 0x80U) {
                seq = 3U;
            } else if ((c & 0xF8U) == 0xF0U &&
                       ((unsigned char)src[i + 1] & 0xC0U) == 0x80U &&
                       ((unsigned char)src[i + 2] & 0xC0U) == 0x80U &&
                       ((unsigned char)src[i + 3] & 0xC0U) == 0x80U) {
                seq = 4U;
            } else {
                i++;
                continue;
            }
            if (o + seq >= cap) break;
            memcpy(dst + o, src + i, seq);
            o += seq;
            i += seq;
        }
    }
    dst[o] = '\0';
}

static bool has_unsafe_path_chars(const char *s, bool forbid_slash) {
    if (!s) return true;
    for (size_t i = 0; s[i]; ++i) {
        unsigned char c = (unsigned char)s[i];
        if (c < 0x20U || c == 0x7FU || c == '\\') return true;
        if (forbid_slash && c == '/') return true;
    }
    return false;
}

// 按 '/' 分段严格检测 ".." 路径穿越段，同时放行合法省略号书名（如 "活着...txt"）。
// Strictly check for ".." path segments without rejecting legitimate filenames containing "...".
static bool has_dotdot_segment(const char *path) {
    if (!path) return true;
    const char *p = path;
    while (*p) {
        while (*p == '/') p++;
        if (!*p) break;
        const char *seg = p;
        while (*p && *p != '/') p++;
        size_t len = (size_t)(p - seg);
        if (len == 2U && seg[0] == '.' && seg[1] == '.') return true;
    }
    return false;
}

// 校验单级文件名合法性（禁止空名、隐藏点开头、FATFS 非法字符与控制字符，放行省略号）。
// Validate single-segment filename against FATFS illegal chars while permitting ellipses ("...").
static bool is_valid_fatfs_filename(const char *name) {
    if (!name || !name[0] || name[0] == '.') return false;
    for (const unsigned char *p = (const unsigned char *)name; *p; ++p) {
        unsigned char c = *p;
        if (c < 0x20U || c == 0x7FU || c == '/' || c == '\\' || c == ':' || c == '*' ||
            c == '?' || c == '"' || c == '<' || c == '>' || c == '|') {
            return false;
        }
    }
    return true;
}

static bool sanitize_sd_subpath(const char *rel, char *out_full, size_t cap) {
    if (!rel || !rel[0] || !out_full || cap < 16U) return false;
    if (has_unsafe_path_chars(rel, false) || has_dotdot_segment(rel)) return false;
    while (*rel == '/') rel++;
    size_t len = strlen(rel);
    while (len > 0U && rel[len - 1U] == '/') len--;
    if (len == 0U) {
        int wn = snprintf(out_full, cap, "/sdcard/Books");
        return wn > 0 && (size_t)wn < cap;
    }
    int wn = snprintf(out_full, cap, "/sdcard/%.*s", (int)len, rel);
    return wn > 0 && (size_t)wn < cap;
}

// 规范化相对路径（剥离首尾 '/'）并检测是否包含反斜杠、控制字符、隐藏段或受保护系统目录。
// Normalize relative path (strip leading/trailing '/') and reject backslashes, control chars, hidden/protected dirs.
static bool is_protected_write_dir(const char *rel) {
    if (!rel || has_unsafe_path_chars(rel, false)) return true;
    while (*rel == '/') rel++;
    char norm[256];
    size_t n = strlen(rel);
    while (n > 0 && rel[n - 1] == '/') n--;
    if (n == 0) return false; // 空相对路径将映射至 /sdcard/Books / Empty maps to /sdcard/Books
    if (n >= sizeof(norm)) return true;
    memcpy(norm, rel, n);
    norm[n] = '\0';

    // 拦截任意以 '.' 开头的路径段（含 .picopure/*）以及 ReadingData（含子路径）。
    // Reject any dot-prefixed segment (incl. .picopure/*) and ReadingData (exact or nested).
    if (norm[0] == '.') return true;
    for (size_t i = 0; i < n; ++i) {
        if (norm[i] == '/' && norm[i + 1] == '.') return true;
    }
    if (strncasecmp(norm, "ReadingData", 11) == 0 && (norm[11] == '\0' || norm[11] == '/')) {
        return true;
    }
    return false;
}

// 禁止通过 HTTP 文件管理接口删除/改名系统根目录、Wi-Fi 密文库与 ORD-1 阅读数据目录。
// Protect top-level system directories, encrypted Wi-Fi vault (.picopure), and ORD-1 data from HTTP mutation.
static bool is_protected_sd_subpath(const char *rel) {
    if (!rel || has_unsafe_path_chars(rel, false)) return true;
    while (*rel == '/') rel++;
    char norm[256];
    size_t n = strlen(rel);
    while (n > 0 && rel[n - 1] == '/') n--;
    if (n == 0 || n >= sizeof(norm)) return true;
    memcpy(norm, rel, n);
    norm[n] = '\0';

    if (is_protected_write_dir(norm)) return true;
    // 禁止直接删除或重命名顶级系统目录本身（允许操作其子项，已剥离首尾 '/' 防绕过）。
    // Forbid deleting/renaming top-level root directories themselves (stripped of leading/trailing '/').
    if (strcasecmp(norm, "Books") == 0 || strcasecmp(norm, "Fonts") == 0 ||
        strcasecmp(norm, "Dicts") == 0 || strcasecmp(norm, "Lockscreen") == 0 ||
        strcasecmp(norm, "wallpapers") == 0) {
        return true;
    }
    return false;
}

static bool is_hidden_sd_dir(const char *rel) {
    if (!rel || has_unsafe_path_chars(rel, false)) return true;
    while (*rel == '/') rel++;
    if (rel[0] == '.') return true;
    for (size_t i = 0; rel[i]; ++i) {
        if (rel[i] == '/' && rel[i + 1] == '.') return true;
    }
    return false;
}

static int recv_small_body(httpd_req_t *req, char *buf, size_t cap) {
    if (!req || !buf || cap < 2U) return -1;
    size_t want = req->content_len;
    if (want == 0U || want >= cap) return -1;
    size_t got = 0;
    int timeouts = 0;
    while (got < want) {
        if (s_stopping) return -1;
        int r = httpd_req_recv(req, buf + got, want - got);
        if (r <= 0) {
            if (r == HTTPD_SOCK_ERR_TIMEOUT && !s_stopping && ++timeouts < 3) continue;
            return -1;
        }
        timeouts = 0;
        got += (size_t)r;
    }
    buf[got] = '\0';
    return (int)got;
}

static const char *skip_json_ws(const char *p) {
    while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n') p++;
    return p;
}

static const char *skip_json_value(const char *p);

static const char *skip_json_string(const char *p) {
    if (*p != '"') return p;
    p++;
    while (*p && *p != '"') {
        if (*p == '\\' && p[1]) p += 2;
        else p++;
    }
    return (*p == '"') ? (p + 1) : p;
}

static const char *skip_json_value(const char *p) {
    p = skip_json_ws(p);
    if (*p == '"') return skip_json_string(p);
    if (*p == '{' || *p == '[') {
        char open = *p, close = (open == '{') ? '}' : ']';
        int depth = 1;
        p++;
        while (*p && depth > 0) {
            if (*p == '"') p = skip_json_string(p);
            else {
                if (*p == open) depth++;
                else if (*p == close) depth--;
                p++;
            }
        }
        return p;
    }
    while (*p && *p != ',' && *p != '}' && *p != ']' &&
           *p != ' ' && *p != '\t' && *p != '\r' && *p != '\n') {
        p++;
    }
    return p;
}

// 严格按顶层 JSON 对象键位置定位目标字段值，避免早先字符串值内的键名碰撞。
// Strictly locate a top-level JSON object key so identical tokens inside earlier string values cannot spoof parsing.
static const char *find_json_value_pos(const char *json, const char *key) {
    if (!json || !key) return NULL;
    const char *p = skip_json_ws(json);
    if (*p != '{') return NULL;
    p++;
    size_t klen = strlen(key);
    while (*p) {
        p = skip_json_ws(p);
        if (*p == '}' || !*p) break;
        if (*p == ',') { p++; continue; }
        if (*p != '"') break;
        const char *kstart = p + 1;
        const char *kend = skip_json_string(p);
        if (kend <= kstart || kend[-1] != '"') break;
        size_t got_len = (size_t)((kend - 1) - kstart);
        bool match = (got_len == klen && memcmp(kstart, key, klen) == 0);
        p = skip_json_ws(kend);
        if (*p != ':') break;
        p = skip_json_ws(p + 1);
        if (match) return p;
        p = skip_json_value(p);
    }
    return NULL;
}

static bool extract_json_field_ex(const char *json, const char *key,
                                  char *out, size_t cap, bool *out_truncated) {
    if (out_truncated) *out_truncated = false;
    if (!out || cap == 0) return false;
    out[0] = '\0';
    const char *p = find_json_value_pos(json, key);
    if (!p || *p != '"') return false;
    p++;
    size_t i = 0;
    bool truncated = false;
    while (*p && *p != '"') {
        if (*p == '\\' && p[1]) {
            p++;
            if (*p == 'u' && isxdigit((unsigned char)p[1]) && isxdigit((unsigned char)p[2]) &&
                isxdigit((unsigned char)p[3]) && isxdigit((unsigned char)p[4])) {
                char hex[5] = { p[1], p[2], p[3], p[4], '\0' };
                uint32_t cp = (uint32_t)strtoul(hex, NULL, 16);
                if (cp == 0U) {
                    out[0] = '\0';
                    return false;
                }
                p += 5;
                if (cp < 0x80U) {
                    if (i + 1 >= cap) { truncated = true; break; }
                    out[i++] = (char)cp;
                } else if (cp < 0x800U) {
                    if (i + 2 >= cap) { truncated = true; break; }
                    out[i++] = (char)(0xC0U | (cp >> 6));
                    out[i++] = (char)(0x80U | (cp & 0x3FU));
                } else {
                    if (i + 3 >= cap) { truncated = true; break; }
                    out[i++] = (char)(0xE0U | (cp >> 12));
                    out[i++] = (char)(0x80U | ((cp >> 6) & 0x3FU));
                    out[i++] = (char)(0x80U | (cp & 0x3FU));
                }
                continue;
            }
            char ch;
            if (*p == 'n')      ch = '\n';
            else if (*p == 'r') ch = '\r';
            else if (*p == 't') ch = '\t';
            else                ch = *p;
            p++;
            if (i + 1 >= cap) { truncated = true; break; }
            out[i++] = ch;
        } else {
            if (i + 1 >= cap) { truncated = true; break; }
            out[i++] = *p++;
        }
    }
    out[i] = '\0';
    if (out_truncated) *out_truncated = truncated;
    return !truncated && (*p == '"');
}

static void extract_json_field(const char *json, const char *key, char *out, size_t cap) {
    (void)extract_json_field_ex(json, key, out, cap, NULL);
}

static bool extract_json_i64(const char *json, const char *key, int64_t *out_val) {
    if (!json || !key || !out_val) return false;
    const char *p = find_json_value_pos(json, key);
    if (!p) return false;
    if (*p != '-' && !isdigit((unsigned char)*p)) return false;
    char *endp = NULL;
    long long v = strtoll(p, &endp, 10);
    if (endp == p) return false;
    *out_val = (int64_t)v;
    return true;
}

static bool parse_hex_sha256(const char *hex, uint8_t out[32]) {
    if (!hex || strlen(hex) != 64U) return false;
    for (size_t i = 0; i < 32U; ++i) {
        char hi = hex[i * 2U];
        char lo = hex[i * 2U + 1U];
        if (!isxdigit((unsigned char)hi) || !isxdigit((unsigned char)lo)) return false;
        char pair[3] = { hi, lo, '\0' };
        out[i] = (uint8_t)strtoul(pair, NULL, 16);
    }
    return true;
}

static bool send_json_status(httpd_req_t *req, const char *status, const char *json_body) {
    httpd_resp_set_status(req, status);
    httpd_resp_set_type(req, "application/json; charset=utf-8");
    httpd_resp_sendstr(req, json_body);
    return true;
}

// POST 提前报错路径统一关闭长连接（Connection: close + 半关 FIN + 返回 ESP_FAIL），
// 既防止未读载荷引发 Keep-Alive 粘包，又避免 lwIP 立刻发送 TCP RST 吞掉 401/403/409/413 JSON。
// Close TCP gracefully on early POST errors (half-close FIN before socket teardown) so browsers receive JSON errors.
static esp_err_t send_json_error_close(httpd_req_t *req, const char *status, const char *json_body) {
    httpd_resp_set_hdr(req, "Connection", "close");
    send_json_status(req, status, json_body);
    int fd = httpd_req_to_sockfd(req);
    if (fd >= 0) {
        (void)shutdown(fd, SHUT_WR);
        vTaskDelay(pdMS_TO_TICKS(15));
    }
    return ESP_FAIL;
}

// 防 DNS 重绑定与跨站 CSRF 保护：校验 Host 白名单，对写接口校验 Origin / Sec-Fetch-Site 与自定义请求头。
// Guard against DNS rebinding & cross-site CSRF via Host allowlist, Origin/Sec-Fetch-Site, and custom header checks.
static bool check_portal_host_and_csrf(httpd_req_t *req, bool is_mutating, bool allow_cross_origin) {
    char host[96] = { 0 };
    if (httpd_req_get_hdr_value_str(req, "Host", host, sizeof(host)) == ESP_OK && host[0]) {
        char *colon = strchr(host, ':');
        if (colon) *colon = '\0';
        bool host_ok = (strcasecmp(host, "picopure.local") == 0) ||
                       (strcmp(host, "192.168.4.1") == 0) ||
                       (s_sta_ip[0] && strcmp(host, s_sta_ip) == 0);
        if (!host_ok) {
            (void)send_json_error_close(req, "403 Forbidden", "{\"error\":\"非法 Host 请求头\"}");
            return false;
        }
    }
    if (!is_mutating || allow_cross_origin) return true;

    char sfs[32] = { 0 };
    if (httpd_req_get_hdr_value_str(req, "Sec-Fetch-Site", sfs, sizeof(sfs)) == ESP_OK && sfs[0]) {
        if (strcasecmp(sfs, "same-origin") != 0 && strcasecmp(sfs, "none") != 0) {
            (void)send_json_error_close(req, "403 Forbidden", "{\"error\":\"已拦截跨站写入请求\"}");
            return false;
        }
    }
    char origin[128] = { 0 };
    if (httpd_req_get_hdr_value_str(req, "Origin", origin, sizeof(origin)) == ESP_OK && origin[0]) {
        char expect[128];
        snprintf(expect, sizeof(expect), "http://%s", host[0] ? host : "192.168.4.1");
        if (strcasecmp(origin, expect) != 0) {
            (void)send_json_error_close(req, "403 Forbidden", "{\"error\":\"Origin 来源不匹配\"}");
            return false;
        }
    }
    // 要求管理台自定义头（触发浏览器 CORS 预检，彻底阻断外部网页免预检表单/text-plain CSRF）。
    // Require custom portal header (or X-Pico-Pin) to trigger CORS preflight and block simple cross-site POSTs.
    char hdr_chk[16] = { 0 };
    bool has_custom = (httpd_req_get_hdr_value_str(req, "X-Pico-Portal", hdr_chk, sizeof(hdr_chk)) == ESP_OK && hdr_chk[0]) ||
                      (httpd_req_get_hdr_value_str(req, "X-Pico-Pin", hdr_chk, sizeof(hdr_chk)) == ESP_OK && hdr_chk[0]);
    if (!has_custom) {
        (void)send_json_error_close(req, "403 Forbidden", "{\"error\":\"缺少管理台校验请求头\"}");
        return false;
    }
    return true;
}

// 从 Cookie 请求头中提取 pp_pin=XXXXXX（供 <img> 与 <a download> 在开启配对码时自动鉴权）。
// Extract pp_pin=XXXXXX from Cookie header so <img> previews and <a download> work with PIN enabled.
static bool extract_pin_from_cookie(httpd_req_t *req, char out[16]) {
    char cookie[256] = { 0 };
    if (httpd_req_get_hdr_value_str(req, "Cookie", cookie, sizeof(cookie)) != ESP_OK) return false;
    const char *p = strstr(cookie, "pp_pin=");
    if (!p) return false;
    p += 7;
    size_t i = 0;
    while (p[i] && p[i] != ';' && p[i] != ' ' && i < 15U) {
        out[i] = p[i];
        i++;
    }
    out[i] = '\0';
    return i == 6U;
}

// 校验可选 6 位会话配对码（支持 X-Pico-Pin / Cookie / ?pin=，fail-closed、恒定时间比较、3 次错误冷却 3 秒）。
// Enforce optional 6-digit session PIN (fail-closed, constant-time compare, 3-attempt / 3s cooldown).
static bool check_portal_pin(httpd_req_t *req) {
    if (!s_pin_required) return true;
    if (!s_session_pin[0]) {
        (void)send_json_error_close(req, "503 Service Unavailable",
                                    "{\"error\":\"配对码未就绪\",\"pin_required\":true}");
        return false;
    }
    uint64_t now_ms = (uint64_t)(esp_timer_get_time() / 1000LL);
    if (s_pin_lockout_ms > now_ms) {
        (void)send_json_error_close(req, "429 Too Many Requests",
                                    "{\"error\":\"配对码尝试过于频繁，请 3 秒后重试\",\"pin_required\":true}");
        return false;
    }

    char got[16] = { 0 };
    bool have = (httpd_req_get_hdr_value_str(req, "X-Pico-Pin", got, sizeof(got)) == ESP_OK && got[0]);
    if (!have) {
        have = extract_pin_from_cookie(req, got);
    }
    if (!have) {
        char qbuf[768] = { 0 };
        if (httpd_req_get_url_query_str(req, qbuf, sizeof(qbuf)) == ESP_OK) {
            have = (httpd_query_key_value(qbuf, "pin", got, sizeof(got)) == ESP_OK && got[0]);
        }
    }
    bool ok = have && strlen(got) == 6U &&
              pp_ct_equal((const uint8_t *)got, (const uint8_t *)s_session_pin, 6U);
    pp_secure_zero(got, sizeof(got));
    if (ok) {
        s_pin_fail_cnt = 0;
        return true;
    }
    // 仅当客户端实际提交了非空配对码且校验失败时才累计错误次数，避免网页首次加载探测请求误触发 429 锁定。
    // Count failed attempts only when a non-empty PIN was actually submitted so initial unauthenticated probes never lock out.
    if (have) {
        s_pin_fail_cnt++;
        if (s_pin_fail_cnt >= 3U) {
            s_pin_lockout_ms = now_ms + 3000ULL;
            s_pin_fail_cnt   = 0;
        }
    }
    (void)send_json_error_close(req, "401 Unauthorized",
                                "{\"error\":\"需要 6 位配对码校验\",\"pin_required\":true}");
    return false;
}

static bool is_fonts_upload_dir(const char *dec_dir) {
    if (!dec_dir || has_unsafe_path_chars(dec_dir, false)) return false;
    while (*dec_dir == '/') dec_dir++;
    return strncasecmp(dec_dir, "Fonts", 5) == 0 && (dec_dir[5] == '\0' || dec_dir[5] == '/');
}

static bool is_wallpapers_upload_dir(const char *dec_dir) {
    if (!dec_dir || has_unsafe_path_chars(dec_dir, false)) return false;
    while (*dec_dir == '/') dec_dir++;
    return strncasecmp(dec_dir, "wallpapers", 10) == 0 && (dec_dir[10] == '\0' || dec_dir[10] == '/');
}

void pp_portal_impl_set_pin_required(bool required) {
    s_pin_required = required;
}

bool pp_portal_impl_get_pin(char *out_pin, size_t cap) {
    if (!out_pin || cap == 0) return false;
    out_pin[0] = '\0';
    if (!s_session_pin[0]) return false;
    snprintf(out_pin, cap, "%s", s_session_pin);
    return true;
}

/* ---- 方案 B：NVS 主存 + TF 卡硬件绑定加密双写 / Dual NVS + Encrypted SD Vault ---- */

static bool get_device_hw_uid(uint8_t out_uid[6]) {
    memset(out_uid, 0, 6U);
    if (esp_efuse_mac_get_default(out_uid) != ESP_OK &&
        esp_read_mac(out_uid, ESP_MAC_WIFI_STA) != ESP_OK) {
        return false;
    }
    uint8_t nonzero = 0U;
    for (size_t i = 0; i < 6U; ++i) nonzero |= out_uid[i];
    return nonzero != 0U;
}

static bool save_store_to_nvs(const pp_wifi_store_t *store) {
    uint8_t raw[1200];
    size_t len = pp_wifi_store_serialize(store, raw, sizeof(raw));
    if (len == 0U) {
        pp_secure_zero(raw, sizeof(raw));
        return false;
    }

    nvs_handle_t h;
    if (nvs_open("pp_wifi", NVS_READWRITE, &h) != ESP_OK) {
        pp_secure_zero(raw, sizeof(raw));
        return false;
    }
    esp_err_t e1 = nvs_set_blob(h, "list_v1", raw, len);
    pp_secure_zero(raw, sizeof(raw));
    // 清理旧版单 Wi-Fi 键值，避免删除全部网络后回退复活。
    // Erase legacy single-network keys so deleting all profiles cannot resurrect stale entries.
    (void)nvs_erase_key(h, "ssid");
    (void)nvs_erase_key(h, "pwd");
    esp_err_t e2 = (e1 == ESP_OK) ? nvs_commit(h) : e1;
    nvs_close(h);
    return e2 == ESP_OK;
}

static bool save_store_to_sd_vault(const pp_wifi_store_t *store) {
    if (!hal_storage_is_mounted()) return false;
    (void)mkdir(WIFI_VAULT_SD_DIR, 0777);
    uint8_t uid[6];
    uint8_t nonce[PP_WIFI_VAULT_NONCE_LEN];
    if (!get_device_hw_uid(uid)) return false;
    esp_fill_random(nonce, sizeof(nonce));
    bool ok = pp_wifi_vault_save_file(WIFI_VAULT_SD_PATH, store, uid, nonce);
    pp_secure_zero(uid, sizeof(uid));
    pp_secure_zero(nonce, sizeof(nonce));
    return ok;
}

static bool save_wifi_credentials(const pp_wifi_store_t *store, bool *out_sd_ok) {
    bool nvs_ok = save_store_to_nvs(store);
    bool sd_ok  = save_store_to_sd_vault(store);
    if (out_sd_ok) *out_sd_ok = sd_ok;
    return nvs_ok || sd_ok;
}

static void load_wifi_credentials(pp_wifi_store_t *store) {
    pp_wifi_store_init(store);
    bool loaded_nvs = false;
    bool migrated   = false;

    nvs_handle_t h;
    if (nvs_open("pp_wifi", NVS_READONLY, &h) == ESP_OK) {
        size_t blen = 0;
        if (nvs_get_blob(h, "list_v1", NULL, &blen) == ESP_OK && blen >= 5U && blen <= 1200U) {
            uint8_t raw[1200];
            if (nvs_get_blob(h, "list_v1", raw, &blen) == ESP_OK &&
                pp_wifi_store_deserialize(raw, blen, store)) {
                loaded_nvs = true;
            }
            pp_secure_zero(raw, sizeof(raw));
        }
        // 兼容旧版单条 ssid / pwd 键并自动迁移。
        // Migrate legacy single ssid/pwd keys seamlessly.
        if (!loaded_nvs) {
            char old_ssid[33] = { 0 }, old_pwd[65] = { 0 };
            size_t l1 = sizeof(old_ssid), l2 = sizeof(old_pwd);
            if (nvs_get_str(h, "ssid", old_ssid, &l1) == ESP_OK && old_ssid[0]) {
                (void)nvs_get_str(h, "pwd", old_pwd, &l2);
                if (pp_wifi_store_upsert(store, old_ssid, old_pwd)) {
                    loaded_nvs = true;
                    migrated   = true;
                }
            }
            pp_secure_zero(old_ssid, sizeof(old_ssid));
            pp_secure_zero(old_pwd, sizeof(old_pwd));
        }
        nvs_close(h);
    }

    // 仅当 NVS 完全缺失凭证键（例如刚执行整片擦除重刷固件）时，才尝试用本机硬件 UID 从 TF 卡密文恢复；
    // 若 NVS 已存在显式空列表（用户主动删光全部 Wi-Fi），则同步清理旧卡密文避免全擦复活。
    // Only recover from hardware-bound SD vault when NVS has no saved list at all (e.g. clean flash);
    // when NVS is authoritative, reconcile SD vault (including clearing stale wifi.enc when empty).
    if (!loaded_nvs && hal_storage_is_mounted()) {
        uint8_t uid[6];
        if (get_device_hw_uid(uid)) {
            pp_wifi_store_t sd_store;
            if (pp_wifi_vault_load_file(WIFI_VAULT_SD_PATH, uid, &sd_store) && sd_store.count > 0U) {
                *store = sd_store;
                pp_secure_zero(&sd_store, sizeof(sd_store));
                pp_secure_zero(uid, sizeof(uid));
                (void)save_store_to_nvs(store);
                ESP_LOGI(TAG, "Recovered %u Wi-Fi profile(s) from encrypted SD vault", (unsigned)store->count);
                return;
            }
            pp_secure_zero(&sd_store, sizeof(sd_store));
            pp_secure_zero(uid, sizeof(uid));
        }
    }

    if (migrated) {
        (void)save_wifi_credentials(store, NULL);
    } else if (loaded_nvs && hal_storage_is_mounted()) {
        struct stat st;
        if (store->count == 0U) {
            // 若 NVS 已清空全部 Wi-Fi，同步覆盖/移除卡上旧 wifi.enc 防止重刷复活。
            // If NVS was cleared to 0 networks, remove stale SD wifi.enc so clean-flash cannot resurrect them.
            if (stat(WIFI_VAULT_SD_PATH, &st) == 0) {
                (void)unlink(WIFI_VAULT_SD_PATH);
            }
        } else if (stat(WIFI_VAULT_SD_PATH, &st) != 0) {
            (void)save_store_to_sd_vault(store);
        }
    }
}

/* ---- 2.4GHz 主动扫描与结果缓存 / Active 2.4GHz Scan & Cache ---- */

static bool run_24g_scan_and_cache(void) {
    if (!s_wifi_evg || s_scan_busy) return false;
    s_scan_busy = true;

    xEventGroupClearBits(s_wifi_evg, WIFI_SCAN_DONE_BIT);
    wifi_scan_config_t scfg = { 0 };
    scfg.show_hidden          = false;
    scfg.scan_type            = WIFI_SCAN_TYPE_ACTIVE;
    scfg.scan_time.active.min = 70;
    scfg.scan_time.active.max = 150;

    esp_err_t err = esp_wifi_scan_start(&scfg, false);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "Wi-Fi scan start failed: %s", esp_err_to_name(err));
        s_scan_busy = false;
        return false;
    }

    EventBits_t bits = xEventGroupWaitBits(s_wifi_evg, WIFI_SCAN_DONE_BIT,
                                           pdTRUE, pdFALSE, pdMS_TO_TICKS(WIFI_SCAN_TIMEOUT_MS));
    if (!(bits & WIFI_SCAN_DONE_BIT)) {
        (void)esp_wifi_scan_stop();
        s_scan_busy = false;
        return false;
    }

    uint16_t ap_total = 0;
    if (esp_wifi_scan_get_ap_num(&ap_total) != ESP_OK || ap_total == 0U) {
        s_cached_scan_cnt = 0;
        s_scan_busy = false;
        return true;
    }

    uint16_t fetch_n = ap_total > 32U ? 32U : ap_total;
    wifi_ap_record_t *recs = (wifi_ap_record_t *)hal_psram_alloc(sizeof(wifi_ap_record_t) * fetch_n);
    pp_wifi_scan_ap_t *raw = (pp_wifi_scan_ap_t *)hal_psram_alloc(sizeof(pp_wifi_scan_ap_t) * fetch_n);
    if (!recs || !raw) {
        hal_psram_free(recs);
        hal_psram_free(raw);
        s_scan_busy = false;
        return false;
    }

    if (esp_wifi_scan_get_ap_records(&fetch_n, recs) == ESP_OK) {
        for (uint16_t i = 0; i < fetch_n; ++i) {
            memset(&raw[i], 0, sizeof(raw[i]));
            size_t slen = 0;
            while (slen < PP_WIFI_SSID_MAX_LEN && recs[i].ssid[slen] != '\0') slen++;
            memcpy(raw[i].ssid, recs[i].ssid, slen);
            raw[i].ssid[slen] = '\0';
            memcpy(raw[i].bssid, recs[i].bssid, 6U);
            raw[i].channel  = recs[i].primary;
            raw[i].rssi     = recs[i].rssi;
            raw[i].has_auth = (recs[i].authmode != WIFI_AUTH_OPEN);
        }
        s_cached_scan_cnt = pp_wifi_dedup_scan_list(raw, (int)fetch_n,
                                                    s_cached_scans, WIFI_MAX_CACHED_SCANS);
    }

    hal_psram_free(recs);
    hal_psram_free(raw);
    s_scan_busy = false;
    ESP_LOGI(TAG, "2.4GHz scan complete: %d unique AP(s)", s_cached_scan_cnt);
    return true;
}

/* ---- HTTP REST 路由处理器 / HTTP REST Handlers ---- */

static esp_err_t handle_index(httpd_req_t *req) {
    if (!check_portal_host_and_csrf(req, false, false)) return ESP_FAIL;
    if (!s_pin_required) {
        touch_activity("手机已连接网页管理台");
    }
    FILE *f = fopen("/assets/portal_ui.html.gz", "rb");
    if (!f) {
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "Missing UI asset");
        return ESP_FAIL;
    }
    httpd_resp_set_type(req, "text/html; charset=utf-8");
    httpd_resp_set_hdr(req, "Content-Encoding", "gzip");
    httpd_resp_set_hdr(req, "X-Content-Type-Options", "nosniff");

    char chunk[1024];
    size_t n;
    while ((n = fread(chunk, 1, sizeof(chunk), f)) > 0) {
        if (httpd_resp_send_chunk(req, chunk, (ssize_t)n) != ESP_OK) {
            fclose(f);
            return ESP_FAIL;
        }
    }
    fclose(f);
    httpd_resp_send_chunk(req, NULL, 0);
    return ESP_OK;
}

static esp_err_t handle_api_list(httpd_req_t *req) {
    if (!check_portal_host_and_csrf(req, false, false)) return ESP_FAIL;
    if (!check_portal_pin(req)) return ESP_FAIL;
    touch_activity(NULL);
    char *qbuf    = (char *)hal_psram_alloc(1536U);
    char *raw_dir = (char *)hal_psram_alloc(1024U);
    if (!qbuf || !raw_dir) {
        if (qbuf) hal_psram_free(qbuf);
        if (raw_dir) hal_psram_free(raw_dir);
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "No PSRAM");
        return ESP_FAIL;
    }
    char dec_dir[320] = "/Books";
    size_t qlen = httpd_req_get_url_query_len(req);
    if (qlen > 0U) {
        if (qlen >= 1536U || httpd_req_get_url_query_str(req, qbuf, 1536U) != ESP_OK) {
            hal_psram_free(qbuf);
            hal_psram_free(raw_dir);
            return send_json_error_close(req, "400 Bad Request", "{\"error\":\"目录路径过长\"}");
        }
        esp_err_t qerr = httpd_query_key_value(qbuf, "dir", raw_dir, 1024U);
        if (qerr == ESP_OK) {
            url_decode(raw_dir, dec_dir, sizeof(dec_dir));
        } else if (qerr == ESP_ERR_HTTPD_RESULT_TRUNC) {
            hal_psram_free(qbuf);
            hal_psram_free(raw_dir);
            return send_json_error_close(req, "400 Bad Request", "{\"error\":\"目录路径过长\"}");
        }
    }
    hal_psram_free(qbuf);
    hal_psram_free(raw_dir);

    char full_dir[384];
    if (is_hidden_sd_dir(dec_dir) || !sanitize_sd_subpath(dec_dir, full_dir, sizeof(full_dir))) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Invalid path");
        return ESP_FAIL;
    }

    httpd_resp_set_type(req, "application/json; charset=utf-8");
    char hdr[144];
    snprintf(hdr, sizeof(hdr), "{\"free_mb\":%u,\"pin_required\":%s,\"items\":[",
             (unsigned)hal_storage_free_mb(), s_pin_required ? "true" : "false");
    if (httpd_resp_sendstr_chunk(req, hdr) != ESP_OK) return ESP_FAIL;

    DIR *d = opendir(full_dir);
    bool first = true;
    esp_err_t send_err = ESP_OK;
    if (d) {
        char *item_p    = (char *)hal_psram_alloc(660U);
        char *safe_name = (char *)hal_psram_alloc(540U);
        char *row       = (char *)hal_psram_alloc(660U);
        if (item_p && safe_name && row) {
            struct dirent *ent;
            while ((ent = readdir(d)) != NULL) {
                if (s_stopping) { send_err = ESP_FAIL; break; }
                if (ent->d_name[0] == '.') continue;
                int wn = snprintf(item_p, 660U, "%s/%s", full_dir, ent->d_name);
                if (wn <= 0 || wn >= 660) continue;
                struct stat st;
                if (stat(item_p, &st) != 0) continue;

                json_escape(ent->d_name, safe_name, 540U);
                snprintf(row, 660U, "%s{\"name\":\"%s\",\"is_dir\":%s,\"size\":%lu}",
                         first ? "" : ",", safe_name, S_ISDIR(st.st_mode) ? "true" : "false",
                         (unsigned long)st.st_size);
                send_err = httpd_resp_sendstr_chunk(req, row);
                if (send_err != ESP_OK) break;
                first = false;
            }
        }
        if (item_p) hal_psram_free(item_p);
        if (safe_name) hal_psram_free(safe_name);
        if (row) hal_psram_free(row);
        closedir(d);
    }
    if (send_err != ESP_OK) return ESP_FAIL;
    if (httpd_resp_sendstr_chunk(req, "]}") != ESP_OK) return ESP_FAIL;
    return httpd_resp_sendstr_chunk(req, NULL);
}

static esp_err_t handle_api_upload(httpd_req_t *req) {
    if (!check_portal_host_and_csrf(req, true, false)) return ESP_FAIL;
    if (!check_portal_pin(req)) return ESP_FAIL;

    char *qbuf     = (char *)hal_psram_alloc(2048U);
    char *raw_dir  = (char *)hal_psram_alloc(1024U);
    char *raw_name = (char *)hal_psram_alloc(1024U);
    if (!qbuf || !raw_dir || !raw_name) {
        if (qbuf) hal_psram_free(qbuf);
        if (raw_dir) hal_psram_free(raw_dir);
        if (raw_name) hal_psram_free(raw_name);
        return send_json_error_close(req, "500 Internal Server Error", "{\"error\":\"PSRAM 内存不足\"}");
    }
    char ov_str[8] = { 0 };
    char dec_dir[320] = "/Books", dec_name[260] = { 0 };
    size_t qlen = httpd_req_get_url_query_len(req);
    if (qlen == 0U || qlen >= 2048U || httpd_req_get_url_query_str(req, qbuf, 2048U) != ESP_OK) {
        hal_psram_free(qbuf);
        hal_psram_free(raw_dir);
        hal_psram_free(raw_name);
        return send_json_error_close(req, "400 Bad Request", "{\"error\":\"上传路径过长\"}");
    }
    esp_err_t derr = httpd_query_key_value(qbuf, "dir", raw_dir, 1024U);
    esp_err_t nerr = httpd_query_key_value(qbuf, "name", raw_name, 1024U);
    (void)httpd_query_key_value(qbuf, "overwrite", ov_str, sizeof(ov_str));
    if (derr == ESP_ERR_HTTPD_RESULT_TRUNC || nerr != ESP_OK) {
        hal_psram_free(qbuf);
        hal_psram_free(raw_dir);
        hal_psram_free(raw_name);
        return send_json_error_close(req, "400 Bad Request", "{\"error\":\"文件名或目标目录不合法\"}");
    }
    if (derr == ESP_OK) url_decode(raw_dir, dec_dir, sizeof(dec_dir));
    url_decode(raw_name, dec_name, sizeof(dec_name));
    hal_psram_free(qbuf);
    hal_psram_free(raw_dir);
    hal_psram_free(raw_name);
    const bool allow_overwrite = (ov_str[0] == '1');

    // 禁止上传隐藏文件、非法 FATFS 字符或写入 /.picopure 与受保护目录；放行合法省略号书名。
    // Reject hidden/illegal FATFS filenames and protected targets while allowing "..." in book titles.
    char base_dir[384];
    if (!is_valid_fatfs_filename(dec_name) ||
        is_protected_write_dir(dec_dir) || !sanitize_sd_subpath(dec_dir, base_dir, sizeof(base_dir))) {
        return send_json_error_close(req, "400 Bad Request", "{\"error\":\"文件名或目标目录不合法\"}");
    }

    // 通用单文件上传体积上限（128 MB），防止畸形 Content-Length 写爆 TF 卡。
    // Enforce a 128 MB general upload ceiling so malformed Content-Length cannot fill the SD card.
    const size_t max_general_upload = 128U * 1024U * 1024U;
    if (req->content_len == 0U || req->content_len > max_general_upload) {
        return send_json_error_close(req, "413 Payload Too Large",
                                     "{\"error\":\"文件为空或超过 128 MB 上传上限\"}");
    }

    // 壁纸上传前置校验：提前拦截非法后缀或超过 1.5 MB 上限的文件，免去无效传输与目录创建。
    // Pre-flight wallpaper guard: reject unsupported extensions or >1.5 MB files before receiving body.
    if (is_wallpapers_upload_dir(dec_dir)) {
        if (!pp_is_wallpaper_filename(dec_name)) {
            return send_json_error_close(req, "400 Bad Request",
                                         "{\"error\":\"仅支持 JPG / PNG / BMP 格式锁屏壁纸\"}");
        }
        if (req->content_len <= 16U || req->content_len > PP_WALLPAPER_MAX_BYTES) {
            return send_json_error_close(req, "400 Bad Request",
                                         "{\"error\":\"壁纸文件为空或超过 1.5 MB 上限\"}");
        }
    }

    (void)mkdir(base_dir, 0777);
    char final_path[656], part_path[664];
    int fn = snprintf(final_path, sizeof(final_path), "%s/%s", base_dir, dec_name);
    if (fn <= 0 || (size_t)fn >= sizeof(final_path)) {
        return send_json_error_close(req, "400 Bad Request", "{\"error\":\"上传路径过长\"}");
    }
    int pn = snprintf(part_path, sizeof(part_path), "%s.part", final_path);
    if (pn <= 0 || (size_t)pn >= sizeof(part_path)) {
        return send_json_error_close(req, "400 Bad Request", "{\"error\":\"上传路径过长\"}");
    }

    // 同名文件冲突保护：未显式传入 overwrite=1 时拒绝静默覆盖并返回 409 并关闭连接以防残留请求体走私。
    // Overwrite conflict guard: return 409 and close connection (unread upload body) unless ?overwrite=1.
    struct stat exist_st;
    if (!allow_overwrite && stat(final_path, &exist_st) == 0) {
        return send_json_error_close(req, "409 Conflict",
                                     "{\"error\":\"同名文件已存在，请确认是否覆盖\",\"conflict\":true}");
    }

    const size_t buf_sz = 65536U;
    char *rx_buf = (char *)hal_psram_alloc(buf_sz);
    if (!rx_buf) {
        httpd_resp_set_hdr(req, "Connection", "close");
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "No PSRAM");
        return ESP_FAIL;
    }

    FILE *fw = fopen(part_path, "wb");
    if (!fw) {
        hal_psram_free(rx_buf);
        httpd_resp_set_hdr(req, "Connection", "close");
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "SD write failed");
        return ESP_FAIL;
    }

    uint8_t first_bytes[8] = { 0 };
    size_t  first_got = 0U;
    size_t remaining = req->content_len;
    size_t received_total = 0;
    int timeouts = 0;
    while (remaining > 0) {
        if (s_stopping) {
            fclose(fw);
            unlink(part_path);
            hal_psram_free(rx_buf);
            return ESP_FAIL;
        }
        size_t to_recv = remaining > buf_sz ? buf_sz : remaining;
        int ret = httpd_req_recv(req, rx_buf, to_recv);
        if (ret <= 0) {
            if (ret == HTTPD_SOCK_ERR_TIMEOUT && !s_stopping && ++timeouts <= 3) continue;
            fclose(fw);
            unlink(part_path);
            hal_psram_free(rx_buf);
            return ESP_FAIL;
        }
        timeouts = 0;
        if (first_got < sizeof(first_bytes)) {
            size_t need = sizeof(first_bytes) - first_got;
            size_t take = ((size_t)ret < need) ? (size_t)ret : need;
            memcpy(first_bytes + first_got, rx_buf, take);
            first_got += take;
        }
        if (fwrite(rx_buf, 1, (size_t)ret, fw) != (size_t)ret) {
            fclose(fw);
            unlink(part_path);
            hal_psram_free(rx_buf);
            httpd_resp_set_hdr(req, "Connection", "close");
            httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "Disk full");
            return ESP_FAIL;
        }
        remaining -= (size_t)ret;
        received_total += (size_t)ret;

        uint32_t pct = req->content_len ? (uint32_t)((received_total * 100ULL) / req->content_len) : 100U;
        char msg[128];
        snprintf(msg, sizeof(msg), "正在接收 %s (%u%%)", dec_name, (unsigned)pct);
        touch_activity(msg);
    }

    const bool write_ok = (fflush(fw) == 0 && !ferror(fw) && fsync(fileno(fw)) == 0);
    const bool close_ok = (fclose(fw) == 0);
    hal_psram_free(rx_buf);
    if (!write_ok || !close_ok) {
        unlink(part_path);
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "SD flush failed");
        return ESP_FAIL;
    }

    // 字体上传提交前魔数预检：拦截 WOFF/WOFF2/损坏文件，避免落盘进阅读器后崩溃或失效。
    // Pre-commit font magic check: reject WOFF/WOFF2/corrupt uploads into /Fonts before renaming.
    if (is_fonts_upload_dir(dec_dir) && !pp_validate_font_magic(first_bytes, first_got, received_total)) {
        unlink(part_path);
        send_json_status(req, "400 Bad Request",
                         "{\"error\":\"字体校验失败：仅支持完整 TTF / OTF / TTC 字体（不支持 WOFF）\"}");
        return ESP_OK;
    }

    // 壁纸上传提交前魔数预检：拦截伪装后缀或损坏图片，避免锁屏解码失败。
    // Pre-commit wallpaper magic check: reject spoofed extensions or corrupt files before renaming.
    if (is_wallpapers_upload_dir(dec_dir) &&
        !pp_validate_wallpaper_file(dec_name, first_bytes, first_got, received_total)) {
        unlink(part_path);
        send_json_status(req, "400 Bad Request",
                         "{\"error\":\"壁纸校验失败：仅支持 1.5 MB 以内的有效 JPG / PNG / BMP 图片\"}");
        return ESP_OK;
    }

    unlink(final_path);
    if (rename(part_path, final_path) != 0) {
        unlink(part_path);
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "Rename failed");
        return ESP_FAIL;
    }

    char done_msg[128];
    snprintf(done_msg, sizeof(done_msg), "✓ 已接收《%s》", dec_name);
    touch_activity(done_msg);
    httpd_resp_set_type(req, "application/json; charset=utf-8");
    httpd_resp_sendstr(req, "{\"ok\":true}");
    return ESP_OK;
}

static esp_err_t handle_api_mkdir(httpd_req_t *req) {
    if (!check_portal_host_and_csrf(req, true, false)) return ESP_FAIL;
    if (!check_portal_pin(req)) return ESP_FAIL;
    char body[384] = { 0 };
    if (recv_small_body(req, body, sizeof(body)) <= 0) {
        httpd_resp_set_hdr(req, "Connection", "close");
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Bad body");
        return ESP_FAIL;
    }

    char dir[280], name[260], base[320], full[600];
    bool dir_trunc = false, name_trunc = false;
    bool ok_dir  = extract_json_field_ex(body, "dir", dir, sizeof(dir), &dir_trunc);
    bool ok_name = extract_json_field_ex(body, "name", name, sizeof(name), &name_trunc);
    if (!ok_dir || !ok_name || dir_trunc || name_trunc || !is_valid_fatfs_filename(name) ||
        is_protected_write_dir(dir) || !sanitize_sd_subpath(dir, base, sizeof(base))) {
        send_json_status(req, "400 Bad Request", "{\"error\":\"文件名或目标目录不合法\"}");
        return ESP_OK;
    }
    int wn = snprintf(full, sizeof(full), "%s/%s", base, name);
    if (wn <= 0 || (size_t)wn >= sizeof(full)) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Path too long");
        return ESP_FAIL;
    }
    if (mkdir(full, 0777) != 0 && errno != EEXIST) {
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "Mkdir failed");
        return ESP_FAIL;
    }
    touch_activity("✓ 已新建文件夹");
    httpd_resp_set_type(req, "application/json; charset=utf-8");
    httpd_resp_sendstr(req, "{\"ok\":true}");
    return ESP_OK;
}

static esp_err_t handle_api_rename(httpd_req_t *req) {
    if (!check_portal_host_and_csrf(req, true, false)) return ESP_FAIL;
    if (!check_portal_pin(req)) return ESP_FAIL;
    char body[512] = { 0 };
    if (recv_small_body(req, body, sizeof(body)) <= 0) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Bad body");
        return ESP_FAIL;
    }

    char rel_p[320], new_name[260], old_full[384], new_full[660];
    bool path_trunc = false, name_trunc = false;
    bool ok_path = extract_json_field_ex(body, "path", rel_p, sizeof(rel_p), &path_trunc);
    bool ok_name = extract_json_field_ex(body, "new_name", new_name, sizeof(new_name), &name_trunc);
    if (!ok_path || !ok_name || path_trunc || name_trunc || !is_valid_fatfs_filename(new_name) ||
        is_protected_sd_subpath(rel_p) || !sanitize_sd_subpath(rel_p, old_full, sizeof(old_full))) {
        send_json_status(req, "400 Bad Request", "{\"error\":\"新名称包含非法字符或目标受保护\"}");
        return ESP_OK;
    }
    const char *slash = strrchr(old_full, '/');
    if (!slash) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Invalid path");
        return ESP_FAIL;
    }
    struct stat old_st;
    if (is_wallpapers_upload_dir(rel_p) && stat(old_full, &old_st) == 0 &&
        !S_ISDIR(old_st.st_mode) && !pp_is_wallpaper_filename(new_name)) {
        send_json_status(req, "400 Bad Request",
                         "{\"error\":\"壁纸文件名须保留 .jpg / .png / .bmp 后缀\"}");
        return ESP_OK;
    }
    int wn = snprintf(new_full, sizeof(new_full), "%.*s/%s", (int)(slash - old_full), old_full, new_name);
    if (wn <= 0 || (size_t)wn >= sizeof(new_full)) {
        send_json_status(req, "400 Bad Request", "{\"error\":\"目标路径过长\"}");
        return ESP_OK;
    }
    struct stat dup_st;
    if (strcmp(old_full, new_full) != 0 && stat(new_full, &dup_st) == 0) {
        send_json_status(req, "409 Conflict", "{\"error\":\"同名文件或目录已存在\"}");
        return ESP_OK;
    }
    if (rename(old_full, new_full) != 0) {
        send_json_status(req, "500 Internal Server Error", "{\"error\":\"重命名失败\"}");
        return ESP_OK;
    }
    touch_activity("✓ 已修改文件名称");
    httpd_resp_set_type(req, "application/json; charset=utf-8");
    httpd_resp_sendstr(req, "{\"ok\":true}");
    return ESP_OK;
}

static esp_err_t handle_api_delete(httpd_req_t *req) {
    if (!check_portal_host_and_csrf(req, true, false)) return ESP_FAIL;
    if (!check_portal_pin(req)) return ESP_FAIL;
    char body[512] = { 0 };
    if (recv_small_body(req, body, sizeof(body)) <= 0) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Bad body");
        return ESP_FAIL;
    }

    char rel_p[256], full[320];
    bool path_trunc = false;
    extract_json_field_ex(body, "path", rel_p, sizeof(rel_p), &path_trunc);
    if (path_trunc || is_protected_sd_subpath(rel_p) || !sanitize_sd_subpath(rel_p, full, sizeof(full))) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Invalid path");
        return ESP_FAIL;
    }
    struct stat st;
    if (stat(full, &st) != 0) {
        httpd_resp_send_err(req, HTTPD_404_NOT_FOUND, "Not found");
        return ESP_FAIL;
    }
    int rc = S_ISDIR(st.st_mode) ? rmdir(full) : unlink(full);
    if (rc != 0) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST,
                            S_ISDIR(st.st_mode) ? "Folder not empty" : "Delete failed");
        return ESP_FAIL;
    }
    touch_activity("✓ 已删除指定项目");
    httpd_resp_set_type(req, "application/json; charset=utf-8");
    httpd_resp_sendstr(req, "{\"ok\":true}");
    return ESP_OK;
}

static esp_err_t handle_api_wallpaper(httpd_req_t *req) {
    if (!check_portal_host_and_csrf(req, false, false)) return ESP_FAIL;
    if (!check_portal_pin(req)) return ESP_FAIL;
    touch_activity(NULL);
    char qbuf[768] = { 0 }, raw_name[640] = { 0 }, dec_name[280] = { 0 };
    if (httpd_req_get_url_query_str(req, qbuf, sizeof(qbuf)) != ESP_OK ||
        httpd_query_key_value(qbuf, "name", raw_name, sizeof(raw_name)) != ESP_OK) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Missing wallpaper name");
        return ESP_FAIL;
    }
    url_decode(raw_name, dec_name, sizeof(dec_name));
    const char *rel = dec_name;
    while (*rel == '/') rel++;
    // 允许 /wallpapers 下子目录相对路径，但严格禁止隐藏段、反斜杠与 ".." 路径穿越。
    // Allow relative subfolder paths under /wallpapers while blocking dot-segments, backslashes, and "..".
    bool bad_rel = (!rel[0] || rel[0] == '.' || has_unsafe_path_chars(rel, false) ||
                    has_dotdot_segment(rel) || !pp_is_wallpaper_filename(rel));
    if (!bad_rel) {
        for (const char *p = rel; *p; ++p) {
            if (*p == '/' && (p[1] == '.' || p[1] == '/' || p[1] == '\0')) {
                bad_rel = true;
                break;
            }
        }
    }
    if (bad_rel) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Invalid wallpaper name");
        return ESP_FAIL;
    }

    char full_p[384];
    int pn = snprintf(full_p, sizeof(full_p), "/sdcard/wallpapers/%s", rel);
    if (pn <= 0 || (size_t)pn >= sizeof(full_p)) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Wallpaper path too long");
        return ESP_FAIL;
    }
    FILE *f = fopen(full_p, "rb");
    if (!f) {
        httpd_resp_send_err(req, HTTPD_404_NOT_FOUND, "Wallpaper not found");
        return ESP_FAIL;
    }

    const char *ext = strrchr(dec_name, '.');
    const char *mime = "image/jpeg";
    if (ext && strcasecmp(ext, ".png") == 0) mime = "image/png";
    else if (ext && strcasecmp(ext, ".bmp") == 0) mime = "image/bmp";
    httpd_resp_set_type(req, mime);
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    httpd_resp_set_hdr(req, "X-Content-Type-Options", "nosniff");

    char chunk[1024];
    size_t n;
    while ((n = fread(chunk, 1, sizeof(chunk), f)) > 0) {
        if (s_stopping || httpd_resp_send_chunk(req, chunk, (ssize_t)n) != ESP_OK) {
            fclose(f);
            return ESP_FAIL;
        }
    }
    fclose(f);
    httpd_resp_send_chunk(req, NULL, 0);
    return ESP_OK;
}

static esp_err_t handle_api_clippings(httpd_req_t *req) {
    if (!check_portal_host_and_csrf(req, false, false)) return ESP_FAIL;
    if (!check_portal_pin(req)) return ESP_FAIL;
    touch_activity("正在导出 读书摘录.md");
    httpd_resp_set_type(req, "text/markdown; charset=utf-8");
    FILE *f = fopen("/sdcard/读书摘录.md", "rb");
    if (!f) f = fopen("/lfs_state/读书摘录.md", "rb");
    if (!f) {
        httpd_resp_sendstr(req, "");
        return ESP_OK;
    }
    char chunk[1024];
    size_t n;
    while ((n = fread(chunk, 1, sizeof(chunk), f)) > 0) {
        if (httpd_resp_send_chunk(req, chunk, (ssize_t)n) != ESP_OK) {
            fclose(f);
            return ESP_FAIL;
        }
    }
    fclose(f);
    httpd_resp_send_chunk(req, NULL, 0);
    return ESP_OK;
}

static esp_err_t handle_api_wifi_list(httpd_req_t *req) {
    if (!check_portal_host_and_csrf(req, false, false)) return ESP_FAIL;
    if (!check_portal_pin(req)) return ESP_FAIL;
    touch_activity(NULL);
    httpd_resp_set_type(req, "application/json; charset=utf-8");

    // 按 last_ok_seq 降序展示已保存 SSID（绝不返回密码）。
    // List saved SSIDs ordered by most recent use/save (passwords are NEVER returned).
    int order[PP_WIFI_MAX_SAVED];
    int n = s_wifi_store.count > PP_WIFI_MAX_SAVED ? (int)PP_WIFI_MAX_SAVED : (int)s_wifi_store.count;
    for (int i = 0; i < n; ++i) order[i] = i;
    for (int i = 0; i < n; ++i) {
        for (int j = i + 1; j < n; ++j) {
            if (s_wifi_store.items[order[j]].last_ok_seq > s_wifi_store.items[order[i]].last_ok_seq) {
                int tmp = order[i]; order[i] = order[j]; order[j] = tmp;
            }
        }
    }

    char esc_active[96];
    json_escape(s_active_ssid, esc_active, sizeof(esc_active));
    char hdr[192];
    snprintf(hdr, sizeof(hdr), "{\"mode\":\"%s\",\"active_ssid\":\"%s\",\"max\":%u,\"saved\":[",
             s_portal_is_sta ? "sta" : "ap", esc_active, (unsigned)PP_WIFI_MAX_SAVED);
    if (httpd_resp_sendstr_chunk(req, hdr) != ESP_OK) return ESP_FAIL;

    for (int i = 0; i < n; ++i) {
        char esc_ssid[96], row[128];
        json_escape(s_wifi_store.items[order[i]].ssid, esc_ssid, sizeof(esc_ssid));
        snprintf(row, sizeof(row), "%s\"%s\"", i == 0 ? "" : ",", esc_ssid);
        if (httpd_resp_sendstr_chunk(req, row) != ESP_OK) return ESP_FAIL;
    }
    if (httpd_resp_sendstr_chunk(req, "]}") != ESP_OK) return ESP_FAIL;
    httpd_resp_sendstr_chunk(req, NULL);
    return ESP_OK;
}

static esp_err_t handle_api_wifi_scan(httpd_req_t *req) {
    if (!check_portal_host_and_csrf(req, false, false)) return ESP_FAIL;
    if (!check_portal_pin(req)) return ESP_FAIL;
    touch_activity(NULL);
    char qbuf[64] = { 0 }, ref[16] = { 0 };
    bool do_refresh = false;
    if (httpd_req_get_url_query_str(req, qbuf, sizeof(qbuf)) == ESP_OK &&
        httpd_query_key_value(qbuf, "refresh", ref, sizeof(ref)) == ESP_OK) {
        do_refresh = (ref[0] == '1');
    }
    if (do_refresh) {
        (void)run_24g_scan_and_cache();
    }

    httpd_resp_set_type(req, "application/json; charset=utf-8");
    if (httpd_resp_sendstr_chunk(req, "{\"aps\":[") != ESP_OK) return ESP_FAIL;
    for (int i = 0; i < s_cached_scan_cnt; ++i) {
        char esc_ssid[96], row[192];
        json_escape(s_cached_scans[i].ssid, esc_ssid, sizeof(esc_ssid));
        snprintf(row, sizeof(row), "%s{\"ssid\":\"%s\",\"rssi\":%d,\"ch\":%u,\"auth\":%s}",
                 i == 0 ? "" : ",", esc_ssid, (int)s_cached_scans[i].rssi,
                 (unsigned)s_cached_scans[i].channel,
                 s_cached_scans[i].has_auth ? "true" : "false");
        if (httpd_resp_sendstr_chunk(req, row) != ESP_OK) return ESP_FAIL;
    }
    if (httpd_resp_sendstr_chunk(req, "]}") != ESP_OK) return ESP_FAIL;
    httpd_resp_sendstr_chunk(req, NULL);
    return ESP_OK;
}

static esp_err_t handle_api_wifi_config(httpd_req_t *req) {
    if (!check_portal_host_and_csrf(req, true, false)) return ESP_FAIL;
    if (!check_portal_pin(req)) return ESP_FAIL;
    char body[512] = { 0 };
    if (recv_small_body(req, body, sizeof(body)) <= 0) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Bad body");
        return ESP_FAIL;
    }

    char ssid[PP_WIFI_SSID_MAX_LEN + 1U] = { 0 };
    char pwd[PP_WIFI_PWD_MAX_LEN + 1U]   = { 0 };
    bool ssid_trunc = false, pwd_trunc = false;
    extract_json_field_ex(body, "ssid", ssid, sizeof(ssid), &ssid_trunc);
    extract_json_field_ex(body, "password", pwd, sizeof(pwd), &pwd_trunc);
    pp_secure_zero(body, sizeof(body));
    if (!ssid[0] || ssid_trunc || pwd_trunc) {
        pp_secure_zero(pwd, sizeof(pwd));
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Invalid SSID or password length");
        return ESP_FAIL;
    }

    // 先在副本上变更并落盘成功后再提交到全局表，避免持久化失败时内存状态分裂。
    // Mutate and persist on a temporary copy before committing to s_wifi_store for atomic rollback.
    pp_wifi_store_t next = s_wifi_store;
    bool up_ok = pp_wifi_store_upsert(&next, ssid, pwd);
    pp_secure_zero(pwd, sizeof(pwd));
    if (!up_ok) {
        pp_secure_zero(&next, sizeof(next));
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Invalid SSID or password length");
        return ESP_FAIL;
    }

    bool sd_ok = false;
    if (!save_wifi_credentials(&next, &sd_ok)) {
        pp_secure_zero(&next, sizeof(next));
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "Failed to persist Wi-Fi");
        return ESP_FAIL;
    }
    s_wifi_store = next;
    pp_secure_zero(&next, sizeof(next));

    touch_activity("✓ 已保存 Wi-Fi 凭证");
    httpd_resp_set_type(req, "application/json; charset=utf-8");
    char resp[96];
    snprintf(resp, sizeof(resp), "{\"ok\":true,\"count\":%u,\"sd_backed\":%s}",
             (unsigned)s_wifi_store.count, sd_ok ? "true" : "false");
    httpd_resp_sendstr(req, resp);
    return ESP_OK;
}

static esp_err_t handle_api_wifi_delete(httpd_req_t *req) {
    if (!check_portal_host_and_csrf(req, true, false)) return ESP_FAIL;
    if (!check_portal_pin(req)) return ESP_FAIL;
    char body[256] = { 0 };
    if (recv_small_body(req, body, sizeof(body)) <= 0) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Bad body");
        return ESP_FAIL;
    }

    char ssid[PP_WIFI_SSID_MAX_LEN + 1U] = { 0 };
    bool ssid_trunc = false;
    extract_json_field_ex(body, "ssid", ssid, sizeof(ssid), &ssid_trunc);
    if (!ssid[0] || ssid_trunc) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Invalid SSID");
        return ESP_FAIL;
    }

    pp_wifi_store_t next = s_wifi_store;
    if (!pp_wifi_store_delete(&next, ssid)) {
        pp_secure_zero(&next, sizeof(next));
        httpd_resp_send_err(req, HTTPD_404_NOT_FOUND, "SSID not found");
        return ESP_FAIL;
    }

    bool sd_ok = false;
    if (!save_wifi_credentials(&next, &sd_ok)) {
        pp_secure_zero(&next, sizeof(next));
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "Failed to persist delete");
        return ESP_FAIL;
    }
    s_wifi_store = next;
    pp_secure_zero(&next, sizeof(next));

    touch_activity("✓ 已删除指定项目");
    httpd_resp_set_type(req, "application/json; charset=utf-8");
    char resp[96];
    snprintf(resp, sizeof(resp), "{\"ok\":true,\"count\":%u,\"sd_backed\":%s}",
             (unsigned)s_wifi_store.count, sd_ok ? "true" : "false");
    httpd_resp_sendstr(req, resp);
    return ESP_OK;
}

/* ---- Wi-Fi 事件监听与按需启停控制 / Wi-Fi Lifecycle ---- */

static void wifi_event_cb(void *arg, esp_event_base_t base, int32_t id, void *data) {
    (void)arg;
    if (!s_wifi_evg) return;
    if (base == WIFI_EVENT) {
        if (id == WIFI_EVENT_STA_START) {
            xEventGroupSetBits(s_wifi_evg, WIFI_STA_STARTED_BIT);
        } else if (id == WIFI_EVENT_SCAN_DONE) {
            xEventGroupSetBits(s_wifi_evg, WIFI_SCAN_DONE_BIT);
        } else if (id == WIFI_EVENT_STA_DISCONNECTED) {
            const wifi_event_sta_disconnected_t *ev = (const wifi_event_sta_disconnected_t *)data;
            s_last_disconn_rsn = ev ? ev->reason : 0U;
            xEventGroupSetBits(s_wifi_evg, WIFI_STA_DISCONN_BIT);
        }
    } else if (base == IP_EVENT && id == IP_EVENT_STA_GOT_IP) {
        const ip_event_got_ip_t *ev = (const ip_event_got_ip_t *)data;
        snprintf(s_sta_ip, sizeof(s_sta_ip), IPSTR, IP2STR(&ev->ip_info.ip));
        xEventGroupSetBits(s_wifi_evg, WIFI_STA_CONNECTED_BIT);
    }
}

static bool is_auth_reject_reason(uint8_t reason) {
    return reason == WIFI_REASON_AUTH_FAIL ||
           reason == WIFI_REASON_4WAY_HANDSHAKE_TIMEOUT ||
           reason == WIFI_REASON_HANDSHAKE_TIMEOUT ||
           reason == WIFI_REASON_MIC_FAILURE;
}

static bool try_connect_candidate(const pp_wifi_cred_t *cred, const pp_wifi_candidate_t *cand) {
    if (!cred || !cand || !cred->ssid[0]) return false;

    const uint64_t deadline = (uint64_t)(esp_timer_get_time() / 1000LL) + WIFI_CONNECT_BUDGET_MS;
    for (int attempt = 0; attempt < 2; ++attempt) {
        uint64_t now = (uint64_t)(esp_timer_get_time() / 1000LL);
        if (now >= deadline) break;

        wifi_config_t sta_cfg = { 0 };
        // 按精确字节长 memcpy 填充 SSID（上限 32B）与密码（上限 64B），不截断最后 1 字节。
        // Copy exact lengths up to 32B SSID / 64B password without losing the last byte to NUL truncation.
        size_t slen = strlen(cred->ssid);
        if (slen > sizeof(sta_cfg.sta.ssid)) slen = sizeof(sta_cfg.sta.ssid);
        memcpy(sta_cfg.sta.ssid, cred->ssid, slen);
        size_t plen = strlen(cred->password);
        if (plen > sizeof(sta_cfg.sta.password)) plen = sizeof(sta_cfg.sta.password);
        memcpy(sta_cfg.sta.password, cred->password, plen);
        sta_cfg.sta.scan_method        = WIFI_ALL_CHANNEL_SCAN;
        sta_cfg.sta.sort_method        = WIFI_CONNECT_AP_BY_SIGNAL;
        sta_cfg.sta.threshold.authmode = cred->password[0] ? WIFI_AUTH_WPA_PSK : WIFI_AUTH_OPEN;
        sta_cfg.sta.pmf_cfg.capable    = true;
        sta_cfg.sta.pmf_cfg.required   = false;

        // 首次尝试锁定扫描到的信道与 BSSID 提速直连；若需二次重试则放开 BSSID 兼容 Mesh 路由器。
        // Pin scanned channel & BSSID on first attempt for fast join; relax on retry for Mesh APs.
        if (attempt == 0 && cand->channel >= 1U && cand->channel <= 14U) {
            sta_cfg.sta.channel   = cand->channel;
            sta_cfg.sta.bssid_set = true;
            memcpy(sta_cfg.sta.bssid, cand->bssid, 6U);
        }

        s_last_disconn_rsn = 0U;
        xEventGroupClearBits(s_wifi_evg, WIFI_STA_CONNECTED_BIT | WIFI_STA_DISCONN_BIT);
        esp_err_t cfg_err = esp_wifi_set_config(WIFI_IF_STA, &sta_cfg);
        pp_secure_zero(&sta_cfg, sizeof(sta_cfg));
        if (cfg_err != ESP_OK || esp_wifi_connect() != ESP_OK) {
            (void)esp_wifi_disconnect();
            continue;
        }

        uint32_t wait_ms = (uint32_t)(deadline - now);
        EventBits_t bits = xEventGroupWaitBits(s_wifi_evg,
                                               WIFI_STA_CONNECTED_BIT | WIFI_STA_DISCONN_BIT,
                                               pdTRUE, pdFALSE, pdMS_TO_TICKS(wait_ms));
        if (bits & WIFI_STA_CONNECTED_BIT) {
            return true;
        }
        (void)esp_wifi_disconnect();
        if ((bits & WIFI_STA_DISCONN_BIT) && is_auth_reject_reason(s_last_disconn_rsn)) {
            ESP_LOGW(TAG, "STA auth rejected for '%s' (reason=%u)", cred->ssid, (unsigned)s_last_disconn_rsn);
            break;
        }
        ESP_LOGW(TAG, "STA attempt %d failed for '%s' (reason=%u)",
                 attempt + 1, cred->ssid, (unsigned)s_last_disconn_rsn);
    }
    return false;
}

static esp_err_t handle_api_reading_data(httpd_req_t *req) {
    if (!check_portal_host_and_csrf(req, false, false)) return ESP_FAIL;
    if (!check_portal_pin(req)) return ESP_FAIL;
    touch_activity("正在读取 ORD-1 阅读记录");
    char qbuf[128] = { 0 }, fname[48] = "progress.tsv";
    if (httpd_req_get_url_query_str(req, qbuf, sizeof(qbuf)) == ESP_OK) {
        (void)httpd_query_key_value(qbuf, "file", fname, sizeof(fname));
    }
    if (strcmp(fname, "progress.tsv") != 0 &&
        strcmp(fname, "daily_stats.tsv") != 0 &&
        strcmp(fname, "excerpts.jsonl") != 0 &&
        strcmp(fname, "SPEC_V1.txt") != 0) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Unsupported ORD-1 file");
        return ESP_FAIL;
    }

    httpd_resp_set_type(req, strstr(fname, ".jsonl") ? "application/x-ndjson; charset=utf-8"
                                                     : "text/plain; charset=utf-8");
    char p1[160], p2[160];
    snprintf(p1, sizeof(p1), "/sdcard/ReadingData/%s", fname);
    snprintf(p2, sizeof(p2), "/lfs_state/ReadingData/%s", fname);
    FILE *f = fopen(p1, "rb");
    if (!f) f = fopen(p2, "rb");
    if (!f) {
        httpd_resp_sendstr(req, "");
        return ESP_OK;
    }
    char chunk[1024];
    size_t n;
    while ((n = fread(chunk, 1, sizeof(chunk), f)) > 0) {
        if (httpd_resp_send_chunk(req, chunk, (ssize_t)n) != ESP_OK) {
            fclose(f);
            return ESP_FAIL;
        }
    }
    fclose(f);
    httpd_resp_send_chunk(req, NULL, 0);
    return ESP_OK;
}

static esp_err_t handle_api_auth(httpd_req_t *req) {
    if (!check_portal_host_and_csrf(req, true, false)) return ESP_FAIL;
    if (!check_portal_pin(req)) return ESP_FAIL;
    touch_activity("手机已通过配对码校验");
    if (s_pin_required && s_session_pin[0]) {
        char cookie_hdr[64];
        snprintf(cookie_hdr, sizeof(cookie_hdr), "pp_pin=%s; HttpOnly; SameSite=Strict; Path=/", s_session_pin);
        httpd_resp_set_hdr(req, "Set-Cookie", cookie_hdr);
    }
    httpd_resp_set_type(req, "application/json; charset=utf-8");
    char resp[64];
    snprintf(resp, sizeof(resp), "{\"ok\":true,\"pin_required\":%s}",
             s_pin_required ? "true" : "false");
    httpd_resp_sendstr(req, resp);
    return ESP_OK;
}

// 手机打开传书网页时自动静默把浏览器 UTC 时间与时区偏移写入 CW32L010 硬件 RTC（纯本地无需外网）。
// Silently sync browser UTC clock & timezone into CW32L010 RTC when the portal opens (works offline in AP mode).
static esp_err_t handle_api_time(httpd_req_t *req) {
    if (!check_portal_host_and_csrf(req, true, false)) return ESP_FAIL;
    if (!check_portal_pin(req)) return ESP_FAIL;
    char body[256] = { 0 };
    if (recv_small_body(req, body, sizeof(body)) <= 0) {
        return send_json_error_close(req, "400 Bad Request", "{\"error\":\"时间参数无效\"}");
    }
    int64_t unix_sec = 0;
    int64_t tz_min   = 480;
    if (!extract_json_i64(body, "unix_sec", &unix_sec) ||
        unix_sec < 1577836800LL || unix_sec > 4102444800LL) {
        send_json_status(req, "400 Bad Request", "{\"error\":\"unix_sec 超出 2020..2099 有效范围\"}");
        return ESP_OK;
    }
    (void)extract_json_i64(body, "tz_offset_min", &tz_min);
    if (tz_min < -720 || tz_min > 840) tz_min = 480;

    bool synced = hal_pmu_set_time((uint64_t)unix_sec, (int16_t)tz_min);
    if (synced) {
        touch_activity("✓ 已自动校准设备时钟与时区");
    }
    httpd_resp_set_type(req, "application/json; charset=utf-8");
    char resp[96];
    snprintf(resp, sizeof(resp), "{\"ok\":%s,\"tz_offset_min\":%d}",
             synced ? "true" : "false", (int)tz_min);
    httpd_resp_sendstr(req, resp);
    return ESP_OK;
}

// 局域网流式固件 OTA 升级（含 fail-closed <30% 低电门禁、ESP32-S3 app_desc 预检、X-Pico-SHA256 校验与延迟平滑重启）。
// Streaming LAN OTA update with fail-closed <30% gate, ESP32-S3 app_desc pre-check, SHA-256 & deferred clean reboot.
static esp_err_t handle_api_ota(httpd_req_t *req) {
    if (!check_portal_host_and_csrf(req, true, false)) return ESP_FAIL;
    if (!check_portal_pin(req)) return ESP_FAIL;

    hal_pmu_status_t pmu;
    if (!hal_pmu_get_status(&pmu)) {
        return send_json_error_close(req, "400 Bad Request", "{\"error\":\"无法读取设备电量，禁止升级\"}");
    }
    if (!pmu.is_charging && pmu.battery_percent < 30U) {
        return send_json_error_close(req, "400 Bad Request", "{\"error\":\"电量低于 30%，请连接充电器后升级\"}");
    }

    const esp_partition_t *update_part = esp_ota_get_next_update_partition(NULL);
    if (!update_part) {
        return send_json_error_close(req, "500 Internal Server Error", "{\"error\":\"无可用 OTA 备用分区\"}");
    }
    if (req->content_len < 288U || (uint64_t)req->content_len > (uint64_t)update_part->size) {
        return send_json_error_close(req, "400 Bad Request", "{\"error\":\"固件大小非法或超出备用分区上限（需单槽 app .bin）\"}");
    }

    bool    has_sha = false;
    uint8_t expect_sha[32] = { 0 };
    char    sha_hdr[80] = { 0 };
    if (httpd_req_get_hdr_value_str(req, "X-Pico-SHA256", sha_hdr, sizeof(sha_hdr)) == ESP_OK && sha_hdr[0]) {
        if (!parse_hex_sha256(sha_hdr, expect_sha)) {
            return send_json_error_close(req, "400 Bad Request", "{\"error\":\"X-Pico-SHA256 格式无效（须为 64 位十六进制）\"}");
        }
        has_sha = true;
    }

    const size_t chunk_sz = 32768U;
    uint8_t *buf = (uint8_t *)hal_psram_alloc(chunk_sz);
    if (!buf) {
        return send_json_error_close(req, "500 Internal Server Error", "{\"error\":\"PSRAM 内存不足\"}");
    }

    esp_ota_handle_t ota_hdl = 0;
    bool             ota_begun = false;
    uint8_t          pre_hdr[288];
    size_t           pre_len = 0U;
    pp_sha256_ctx_t  sha_ctx;
    pp_sha256_init(&sha_ctx);

    size_t remaining = req->content_len;
    size_t received  = 0;
    int timeouts = 0;
    while (remaining > 0U) {
        if (s_stopping) {
            if (ota_begun) (void)esp_ota_abort(ota_hdl);
            hal_psram_free(buf);
            return ESP_FAIL;
        }
        size_t want = remaining > chunk_sz ? chunk_sz : remaining;
        int ret = httpd_req_recv(req, (char *)buf, want);
        if (ret <= 0) {
            if (ret == HTTPD_SOCK_ERR_TIMEOUT && !s_stopping && ++timeouts < 3) continue;
            if (ota_begun) (void)esp_ota_abort(ota_hdl);
            hal_psram_free(buf);
            return ESP_FAIL;
        }
        timeouts = 0;
        pp_sha256_update(&sha_ctx, buf, (size_t)ret);
        remaining -= (size_t)ret;
        received  += (size_t)ret;

        if (!ota_begun) {
            // 先攒满 288 字节校验 ESP32-S3 chip_id (0x0009) 与 app_desc (0xABCD5432)，再擦除备用分区。
            // Buffer initial 288 bytes to verify ESP32-S3 chip_id & app_desc magic before erasing flash.
            size_t need = sizeof(pre_hdr) - pre_len;
            size_t take = ((size_t)ret < need) ? (size_t)ret : need;
            memcpy(pre_hdr + pre_len, buf, take);
            pre_len += take;
            if (pre_len < sizeof(pre_hdr)) {
                continue;
            }
            const uint16_t chip_id = (uint16_t)pre_hdr[12] | ((uint16_t)pre_hdr[13] << 8);
            const uint32_t app_magic = (uint32_t)pre_hdr[32] | ((uint32_t)pre_hdr[33] << 8) |
                                       ((uint32_t)pre_hdr[34] << 16) | ((uint32_t)pre_hdr[35] << 24);
            if (pre_hdr[0] != 0xE9U || chip_id != 0x0009U || app_magic != 0xABCD5432U) {
                hal_psram_free(buf);
                return send_json_error_close(req, "400 Bad Request", "{\"error\":\"镜像头无效（请上传 ESP32-S3 单槽 app 固件 .bin）\"}");
            }
            if (esp_ota_begin(update_part, OTA_WITH_SEQUENTIAL_WRITES, &ota_hdl) != ESP_OK) {
                hal_psram_free(buf);
                return send_json_error_close(req, "500 Internal Server Error", "{\"error\":\"初始化 OTA 槽位失败\"}");
            }
            ota_begun = true;
            // 仅在开始写入前刷新一次提示文本，写入期间只续期看门狗不改文案，
            // 避免 SPI Flash 扇区擦除期间主线程并发发起 EPD LCD DMA 导致队列欠载。
            // Update status banner once at OTA start; during flash writes only refresh idle timer
            // so main task never runs concurrent EPD LCD DMA against SPI flash sector erases.
            touch_activity("正在无线升级固件，请勿断电...");
            if (esp_ota_write(ota_hdl, pre_hdr, sizeof(pre_hdr)) != ESP_OK) {
                (void)esp_ota_abort(ota_hdl);
                hal_psram_free(buf);
                return send_json_error_close(req, "500 Internal Server Error", "{\"error\":\"写入备用 OTA 分区失败\"}");
            }
            size_t tail = (size_t)ret - take;
            if (tail > 0U && esp_ota_write(ota_hdl, buf + take, tail) != ESP_OK) {
                (void)esp_ota_abort(ota_hdl);
                hal_psram_free(buf);
                return send_json_error_close(req, "500 Internal Server Error", "{\"error\":\"写入备用 OTA 分区失败\"}");
            }
        } else if (esp_ota_write(ota_hdl, buf, (size_t)ret) != ESP_OK) {
            (void)esp_ota_abort(ota_hdl);
            hal_psram_free(buf);
            return send_json_error_close(req, "500 Internal Server Error", "{\"error\":\"写入备用 OTA 分区失败\"}");
        }

        touch_activity(NULL);
    }
    hal_psram_free(buf);

    uint8_t got_sha[32];
    pp_sha256_final(&sha_ctx, got_sha);
    if (has_sha && !pp_ct_equal(got_sha, expect_sha, 32U)) {
        if (ota_begun) (void)esp_ota_abort(ota_hdl);
        touch_activity("× 固件 SHA-256 校验失败");
        send_json_status(req, "400 Bad Request", "{\"error\":\"固件 SHA-256 校验失败，当前系统未更改\"}");
        return ESP_OK;
    }

    if (!ota_begun || esp_ota_end(ota_hdl) != ESP_OK) {
        touch_activity("× 固件镜像校验失败");
        send_json_status(req, "400 Bad Request", "{\"error\":\"固件镜像校验失败，当前系统未更改\"}");
        return ESP_OK;
    }
    if (esp_ota_set_boot_partition(update_part) != ESP_OK) {
        send_json_status(req, "500 Internal Server Error", "{\"error\":\"切换启动分区失败\"}");
        return ESP_OK;
    }

    touch_activity("✓ 固件升级完成，即将重启...");
    httpd_resp_set_type(req, "application/json; charset=utf-8");
    httpd_resp_sendstr(req, "{\"ok\":true,\"message\":\"升级完成，设备即将重启\"}");
    // 禁止在 httpd 任务内硬复位，改由主循环在展示完成提示且高压轨安全关断后再停服重启。
    // Defer reboot to main poll loop so completion banner renders cleanly with HV rails off before esp_restart().
    uint64_t now_ms = (uint64_t)(esp_timer_get_time() / 1000LL);
    portENTER_CRITICAL(&s_portal_mux);
    s_ota_reboot_at_ms = now_ms + 650ULL;
    s_ota_reboot_shown = false;
    s_ota_reboot_pend  = true;
    portEXIT_CRITICAL(&s_portal_mux);
    return ESP_OK;
}

static void sanitize_clip_filename(const char *title, char *out_name, size_t cap) {
    size_t o = 0;
    const char *prefix = "剪藏_";
    size_t plen = strlen(prefix);
    if (plen + 8U < cap) {
        memcpy(out_name, prefix, plen);
        o = plen;
    }
    size_t added = 0;
    // 按完整 UTF-8 码点复制，截断 48 字节上限时严守字符边界，防止半个汉字令 FATFS 返回 EINVAL。
    // Copy complete UTF-8 sequences only so the 48-byte limit never splits a multibyte CJK glyph.
    for (size_t i = 0; title && title[i]; ) {
        unsigned char c = (unsigned char)title[i];
        size_t seq_len = 1U;
        if (c < 0x80U) {
            seq_len = 1U;
            if (c < 0x20U || c == '/' || c == '\\' || c == ':' || c == '*' ||
                c == '?' || c == '"' || c == '<' || c == '>' || c == '|') {
                i++;
                continue;
            }
        } else if ((c & 0xE0U) == 0xC0U && ((unsigned char)title[i + 1] & 0xC0U) == 0x80U) {
            seq_len = 2U;
        } else if ((c & 0xF0U) == 0xE0U &&
                   ((unsigned char)title[i + 1] & 0xC0U) == 0x80U &&
                   ((unsigned char)title[i + 2] & 0xC0U) == 0x80U) {
            seq_len = 3U;
        } else if ((c & 0xF8U) == 0xF0U &&
                   ((unsigned char)title[i + 1] & 0xC0U) == 0x80U &&
                   ((unsigned char)title[i + 2] & 0xC0U) == 0x80U &&
                   ((unsigned char)title[i + 3] & 0xC0U) == 0x80U) {
            seq_len = 4U;
        } else {
            i++;
            continue;
        }
        if (added + seq_len > 48U || o + seq_len + 6U >= cap) {
            break;
        }
        memcpy(out_name + o, title + i, seq_len);
        o += seq_len;
        added += seq_len;
        i += seq_len;
    }
    if (added == 0U) {
        uint32_t ts = (uint32_t)(esp_timer_get_time() / 1000000LL);
        o += (size_t)snprintf(out_name + o, cap - o, "%lu", (unsigned long)ts);
    }
    snprintf(out_name + o, cap - o, ".txt");
}

static void extract_form_field(const char *form, const char *key, char *out, size_t cap) {
    if (!out || cap == 0) return;
    out[0] = '\0';
    if (!form || !key) return;
    size_t klen = strlen(key);
    const char *p = form;
    while (*p) {
        if (strncmp(p, key, klen) == 0 && p[klen] == '=') {
            const char *val = p + klen + 1;
            const char *amp = strchr(val, '&');
            size_t raw_len = amp ? (size_t)(amp - val) : strlen(val);
            char *tmp = (char *)hal_psram_alloc(raw_len + 1U);
            if (!tmp) return;
            memcpy(tmp, val, raw_len);
            tmp[raw_len] = '\0';
            url_decode(tmp, out, cap);
            hal_psram_free(tmp);
            return;
        }
        const char *next = strchr(p, '&');
        if (!next) break;
        p = next + 1;
    }
}

static esp_err_t handle_api_webclip_options(httpd_req_t *req) {
    httpd_resp_set_hdr(req, "Access-Control-Allow-Origin", "*");
    httpd_resp_set_hdr(req, "Access-Control-Allow-Methods", "POST, OPTIONS");
    httpd_resp_set_hdr(req, "Access-Control-Allow-Headers", "Content-Type, X-Pico-Pin");
    httpd_resp_set_status(req, "204 No Content");
    httpd_resp_send(req, NULL, 0);
    return ESP_OK;
}

// 轻量网页剪藏存书：接受网页表单或 JSON 正文（上限 256 KB），清洗并写入 /sdcard/Books/剪藏_*.txt。
// Lightweight web-clipper: accept JSON or form-encoded article text (up to 256 KB) into /sdcard/Books/.
static esp_err_t handle_api_webclip(httpd_req_t *req) {
    httpd_resp_set_hdr(req, "Access-Control-Allow-Origin", "*");
    if (!check_portal_host_and_csrf(req, true, true)) return ESP_FAIL;
    if (!check_portal_pin(req)) return ESP_FAIL;
    if (!hal_storage_is_mounted()) {
        return send_json_error_close(req, "500 Internal Server Error", "{\"error\":\"TF 卡未挂载，无法保存剪藏\"}");
    }
    const size_t max_body = 262144U;
    if (req->content_len == 0U || req->content_len > max_body) {
        return send_json_error_close(req, "400 Bad Request", "{\"error\":\"剪藏正文为空或超过 256 KB 上限\"}");
    }

    char *body = (char *)hal_psram_alloc(req->content_len + 1U);
    if (!body) {
        return send_json_error_close(req, "500 Internal Server Error", "{\"error\":\"PSRAM 内存不足\"}");
    }
    size_t got = 0;
    int timeouts = 0;
    while (got < req->content_len) {
        if (s_stopping) {
            hal_psram_free(body);
            return ESP_FAIL;
        }
        int r = httpd_req_recv(req, body + got, req->content_len - got);
        if (r <= 0) {
            if (r == HTTPD_SOCK_ERR_TIMEOUT && !s_stopping && ++timeouts < 3) continue;
            hal_psram_free(body);
            return ESP_FAIL;
        }
        timeouts = 0;
        got += (size_t)r;
    }
    body[got] = '\0';

    char ctype[64] = { 0 };
    (void)httpd_req_get_hdr_value_str(req, "Content-Type", ctype, sizeof(ctype));
    bool is_form = (strstr(ctype, "application/x-www-form-urlencoded") != NULL);

    char title[128] = { 0 };
    char src_url[256] = { 0 };
    char *text = (char *)hal_psram_alloc(req->content_len + 1U);
    if (!text) {
        hal_psram_free(body);
        send_json_status(req, "500 Internal Server Error", "{\"error\":\"PSRAM 内存不足\"}");
        return ESP_OK;
    }
    text[0] = '\0';
    if (is_form) {
        extract_form_field(body, "title", title, sizeof(title));
        extract_form_field(body, "url", src_url, sizeof(src_url));
        extract_form_field(body, "text", text, req->content_len + 1U);
    } else {
        extract_json_field(body, "title", title, sizeof(title));
        extract_json_field(body, "url", src_url, sizeof(src_url));
        extract_json_field(body, "text", text, req->content_len + 1U);
    }
    hal_psram_free(body);

    if (!text[0]) {
        hal_psram_free(text);
        send_json_status(req, "400 Bad Request", "{\"error\":\"剪藏正文不能为空\"}");
        return ESP_OK;
    }

    // 折叠 CRLF 并清理非换行控制字符 / Fold CRLF to LF and strip control characters
    size_t w = 0;
    for (size_t i = 0; text[i]; ++i) {
        unsigned char c = (unsigned char)text[i];
        if (c == '\r') {
            if (text[i + 1] != '\n') text[w++] = '\n';
        } else if (c == '\n' || c == '\t' || c >= 0x20U) {
            text[w++] = (char)c;
        }
    }
    text[w] = '\0';

    char fname[112], full_path[272], part_path[280];
    sanitize_clip_filename(title, fname, sizeof(fname));
    (void)mkdir("/sdcard/Books", 0777);
    snprintf(full_path, sizeof(full_path), "/sdcard/Books/%s", fname);
    // 若存在同名剪藏，自动追加序号后缀，避免后续同标题剪藏静默覆盖旧文章。
    // Append numeric suffix when a clip with the same title prefix already exists instead of overwriting it.
    struct stat clip_st;
    if (stat(full_path, &clip_st) == 0) {
        char stem[96];
        snprintf(stem, sizeof(stem), "%s", fname);
        char *dot = strrchr(stem, '.');
        if (dot) *dot = '\0';
        for (unsigned seq = 2U; seq <= 999U; ++seq) {
            snprintf(fname, sizeof(fname), "%s_%u.txt", stem, seq);
            snprintf(full_path, sizeof(full_path), "/sdcard/Books/%s", fname);
            if (stat(full_path, &clip_st) != 0) break;
        }
    }
    snprintf(part_path, sizeof(part_path), "%s.part", full_path);

    FILE *fw = fopen(part_path, "wb");
    if (!fw) {
        hal_psram_free(text);
        send_json_status(req, "500 Internal Server Error", "{\"error\":\"无法写入 TF 卡 /Books 目录\"}");
        return ESP_OK;
    }
    bool wr_ok = true;
    if (title[0] && fprintf(fw, "%s\n", title) < 0) wr_ok = false;
    if (wr_ok && src_url[0] && fprintf(fw, "来源：%s\n\n", src_url) < 0) wr_ok = false;
    else if (wr_ok && !src_url[0] && title[0] && fprintf(fw, "\n") < 0) wr_ok = false;
    if (wr_ok && fwrite(text, 1, w, fw) != w) wr_ok = false;
    if (wr_ok && (fflush(fw) != 0 || ferror(fw) != 0 || fsync(fileno(fw)) != 0)) wr_ok = false;
    if (fclose(fw) != 0) wr_ok = false;
    hal_psram_free(text);

    if (!wr_ok) {
        unlink(part_path);
        send_json_status(req, "500 Internal Server Error", "{\"error\":\"存储空间不足\"}");
        return ESP_OK;
    }
    unlink(full_path);
    if (rename(part_path, full_path) != 0) {
        unlink(part_path);
        send_json_status(req, "500 Internal Server Error", "{\"error\":\"保存剪藏文件失败\"}");
        return ESP_OK;
    }

    char done_msg[128];
    snprintf(done_msg, sizeof(done_msg), "✓ 已剪藏存书《%s》", fname);
    touch_activity(done_msg);

    if (is_form) {
        httpd_resp_set_type(req, "text/html; charset=utf-8");
        char esc_html[160] = { 0 };
        size_t ho = 0;
        for (size_t i = 0; fname[i] && ho + 6 < sizeof(esc_html); ++i) {
            if (fname[i] == '&')      { memcpy(esc_html + ho, "&amp;", 5); ho += 5; }
            else if (fname[i] == '<') { memcpy(esc_html + ho, "&lt;", 4);  ho += 4; }
            else if (fname[i] == '>') { memcpy(esc_html + ho, "&gt;", 4);  ho += 4; }
            else                      { esc_html[ho++] = fname[i]; }
        }
        esc_html[ho] = '\0';
        char html[384];
        snprintf(html, sizeof(html),
                 "<!doctype html><meta charset=utf-8><title>已剪藏</title>"
                 "<h3>✓ 已保存至小纸 Pico 书架</h3><p>%s</p>", esc_html);
        httpd_resp_sendstr(req, html);
    } else {
        httpd_resp_set_type(req, "application/json; charset=utf-8");
        char esc_f[160], resp[224];
        json_escape(fname, esc_f, sizeof(esc_f));
        snprintf(resp, sizeof(resp), "{\"ok\":true,\"file\":\"%s\"}", esc_f);
        httpd_resp_sendstr(req, resp);
    }
    return ESP_OK;
}

static void start_mdns_service(void) {
    if (s_mdns_started) return;
    if (mdns_init() != ESP_OK) {
        ESP_LOGW(TAG, "mDNS init failed (continuing with IP URL)");
        return;
    }
    (void)mdns_hostname_set("picopure");
    (void)mdns_instance_name_set("PicoPure Reader");
    mdns_txt_item_t txt[] = {
        { "device", "ReadPico" },
        { "fw",     "PicoPure" },
    };
    (void)mdns_service_add("PicoPure", "_http", "_tcp", 80, txt, sizeof(txt) / sizeof(txt[0]));
    s_mdns_started = true;
    ESP_LOGI(TAG, "mDNS started: http://picopure.local");
}

static void stop_mdns_service(void) {
    if (!s_mdns_started) return;
    mdns_free();
    s_mdns_started = false;
}

static bool start_http_server(void) {
    httpd_config_t cfg = HTTPD_DEFAULT_CONFIG();
    cfg.max_uri_handlers = 24;
    cfg.stack_size       = 12288;
    cfg.lru_purge_enable = true;
    if (httpd_start(&s_httpd, &cfg) != ESP_OK) return false;

    static const httpd_uri_t uris[] = {
        { .uri = "/",                 .method = HTTP_GET,     .handler = handle_index },
        { .uri = "/api/auth",         .method = HTTP_POST,    .handler = handle_api_auth },
        { .uri = "/api/time",         .method = HTTP_POST,    .handler = handle_api_time },
        { .uri = "/api/ota",          .method = HTTP_POST,    .handler = handle_api_ota },
        { .uri = "/api/webclip",      .method = HTTP_OPTIONS, .handler = handle_api_webclip_options },
        { .uri = "/api/webclip",      .method = HTTP_POST,    .handler = handle_api_webclip },
        { .uri = "/api/list",         .method = HTTP_GET,     .handler = handle_api_list },
        { .uri = "/api/upload",       .method = HTTP_POST,    .handler = handle_api_upload },
        { .uri = "/api/mkdir",        .method = HTTP_POST,    .handler = handle_api_mkdir },
        { .uri = "/api/rename",       .method = HTTP_POST,    .handler = handle_api_rename },
        { .uri = "/api/delete",       .method = HTTP_POST,    .handler = handle_api_delete },
        { .uri = "/api/wallpaper",    .method = HTTP_GET,     .handler = handle_api_wallpaper },
        { .uri = "/api/clippings",    .method = HTTP_GET,     .handler = handle_api_clippings },
        { .uri = "/api/reading_data", .method = HTTP_GET,     .handler = handle_api_reading_data },
        { .uri = "/api/wifi_list",    .method = HTTP_GET,     .handler = handle_api_wifi_list },
        { .uri = "/api/wifi_scan",    .method = HTTP_GET,     .handler = handle_api_wifi_scan },
        { .uri = "/api/wifi_config",  .method = HTTP_POST,    .handler = handle_api_wifi_config },
        { .uri = "/api/wifi_delete",  .method = HTTP_POST,    .handler = handle_api_wifi_delete },
    };
    for (size_t i = 0; i < sizeof(uris) / sizeof(uris[0]); ++i) {
        (void)httpd_register_uri_handler(s_httpd, &uris[i]);
    }
    return true;
}

bool pp_portal_impl_start(char *out_ssid, size_t ssid_cap,
                          char *out_pwd, size_t pwd_cap,
                          char *out_url, size_t url_cap,
                          bool *out_is_sta) {
    if (s_portal_up) pp_portal_impl_stop();

    if (!s_netif_inited) {
        if (esp_netif_init() != ESP_OK) return false;
        esp_err_t ev_err = esp_event_loop_create_default();
        if (ev_err != ESP_OK && ev_err != ESP_ERR_INVALID_STATE) return false;
        s_wifi_evg = xEventGroupCreate();
        if (!s_wifi_evg) return false;
        s_netif_inited = true;
    }
    if (!s_wifi_evg) {
        s_wifi_evg = xEventGroupCreate();
        if (!s_wifi_evg) return false;
    }

    if (!s_sta_netif) s_sta_netif = esp_netif_create_default_wifi_sta();
    if (!s_ap_netif)  s_ap_netif  = esp_netif_create_default_wifi_ap();
    if (!s_sta_netif || !s_ap_netif) return false;

    s_stopping         = false;
    s_ota_reboot_pend  = false;
    s_ota_reboot_shown = false;
    s_ota_reboot_at_ms = 0;
    s_cached_scan_cnt  = 0;
    s_active_ssid[0]  = '\0';
    s_sta_ip[0]       = '\0';
    s_portal_is_sta   = false;
    s_pin_fail_cnt    = 0;
    s_pin_lockout_ms  = 0;
    s_session_pin[0]  = '\0';
    pp_wifi_store_init(&s_wifi_store);

    wifi_init_config_t wcfg = WIFI_INIT_CONFIG_DEFAULT();
    if (esp_wifi_init(&wcfg) != ESP_OK) return false;

    (void)esp_event_handler_register(WIFI_EVENT, ESP_EVENT_ANY_ID, &wifi_event_cb, NULL);
    (void)esp_event_handler_register(IP_EVENT, IP_EVENT_STA_GOT_IP, &wifi_event_cb, NULL);

    // 1. 先按规范启动 Wi-Fi 射频（激活 ESP32-S3 硬件 TRNG 熵源）再生成会话 PIN 与迁移/回填 wifi.enc，
    //    随后执行一次 2.4GHz 主动扫描并按信号择优直连！
    // 1. Start Wi-Fi RF first (enabling hardware TRNG entropy) before generating PIN / sealing wifi.enc,
    //    then run one 2.4GHz active scan and join the strongest matching saved network.
    bool connected_sta = false;
    bool creds_loaded  = false;
    int  cand_count    = 0;
    xEventGroupClearBits(s_wifi_evg, WIFI_STA_STARTED_BIT | WIFI_STA_CONNECTED_BIT |
                                     WIFI_STA_DISCONN_BIT | WIFI_SCAN_DONE_BIT);
    (void)esp_wifi_set_mode(WIFI_MODE_STA);
    if (esp_wifi_start() == ESP_OK) {
        EventBits_t st = xEventGroupWaitBits(s_wifi_evg, WIFI_STA_STARTED_BIT,
                                             pdTRUE, pdFALSE, pdMS_TO_TICKS(2000));
        // RF 硬件熵源已就绪：生成真随机 6 位配对码并加载/迁移加密凭证库。
        // Hardware RF entropy is now active: generate session PIN and load/migrate encrypted vault.
        uint32_t rnd_pin = esp_random() % 1000000U;
        snprintf(s_session_pin, sizeof(s_session_pin), "%06lu", (unsigned long)rnd_pin);
        load_wifi_credentials(&s_wifi_store);
        creds_loaded = true;
        if (st & WIFI_STA_STARTED_BIT) {
            bool scan_ok = run_24g_scan_and_cache();
            if (s_wifi_store.count > 0U && s_cached_scan_cnt > 0) {
                pp_wifi_candidate_t cands[PP_WIFI_MAX_SAVED];
                cand_count = pp_wifi_match_and_rank(&s_wifi_store,
                                                    s_cached_scans, s_cached_scan_cnt,
                                                    cands, (int)PP_WIFI_MAX_SAVED);
                for (int i = 0; i < cand_count; ++i) {
                    const pp_wifi_cred_t *cred = &s_wifi_store.items[cands[i].cred_index];
                    if (try_connect_candidate(cred, &cands[i])) {
                        connected_sta = true;
                        snprintf(s_active_ssid, sizeof(s_active_ssid), "%s", cred->ssid);
                        pp_wifi_store_mark_connected(&s_wifi_store, cred->ssid);
                        (void)save_wifi_credentials(&s_wifi_store, NULL);
                        break;
                    }
                }
            } else if (!scan_ok && s_wifi_store.count > 0U) {
                // 扫描超时/失败兜底：直接尝试连接最近使用过的已保存 Wi-Fi（扫描成功但零命中时仍秒切 APSTA）。
                // Scan-timeout fallback: try most recently used saved profile directly; clean 0-match scans still jump to APSTA.
                int best_idx = 0;
                for (int i = 1; i < (int)s_wifi_store.count; ++i) {
                    if (s_wifi_store.items[i].last_ok_seq > s_wifi_store.items[best_idx].last_ok_seq) {
                        best_idx = i;
                    }
                }
                pp_wifi_candidate_t direct = { .cred_index = best_idx, .scan_index = -1, .channel = 0 };
                cand_count = 1;
                const pp_wifi_cred_t *cred = &s_wifi_store.items[best_idx];
                if (try_connect_candidate(cred, &direct)) {
                    connected_sta = true;
                    snprintf(s_active_ssid, sizeof(s_active_ssid), "%s", cred->ssid);
                    pp_wifi_store_mark_connected(&s_wifi_store, cred->ssid);
                    (void)save_wifi_credentials(&s_wifi_store, NULL);
                }
            }
        }
        if (!connected_sta) {
            (void)esp_wifi_stop();
        }
    }

    // 2. 无已知 2.4GHz Wi-Fi 或连接失败：切换 APSTA 模式开启本地热点 PicoPure-XXXX（保留网页扫描能力）！
    // 2. Fallback: Bring up local SoftAP in APSTA mode so the portal can still scan nearby 2.4GHz Wi-Fi.
    if (connected_sta) {
        s_portal_is_sta = true;
        if (out_ssid) snprintf(out_ssid, ssid_cap, "%s", s_active_ssid);
        if (out_pwd)  out_pwd[0] = '\0';
        if (out_url)  snprintf(out_url, url_cap, "http://%s", s_sta_ip);
        if (out_is_sta) *out_is_sta = true;
    } else {
        uint8_t mac[6] = { 0 };
        (void)esp_read_mac(mac, ESP_MAC_WIFI_SOFTAP);
        char ap_ssid[32];
        // 每次会话生成 10 位随机 SoftAP 密码（规避易混字符），与二维码和屏幕明文同步展示。
        // Generate a per-session random 10-char SoftAP password instead of a static hardcoded passphrase.
        static const char k_pw_alpha[] = "23456789ABCDEFGHJKLMNPQRSTUVWXYZabcdefghijkmnpqrstuvwxyz";
        char ap_pwd[12] = { 0 };
        for (int i = 0; i < 10; ++i) {
            ap_pwd[i] = k_pw_alpha[esp_random() % (sizeof(k_pw_alpha) - 1U)];
        }
        snprintf(ap_ssid, sizeof(ap_ssid), "PicoPure-%02X%02X", mac[4], mac[5]);

        wifi_config_t ap_cfg = { 0 };
        strncpy((char *)ap_cfg.ap.ssid, ap_ssid, sizeof(ap_cfg.ap.ssid) - 1);
        ap_cfg.ap.ssid_len       = (uint8_t)strlen(ap_ssid);
        strncpy((char *)ap_cfg.ap.password, ap_pwd, sizeof(ap_cfg.ap.password) - 1);
        ap_cfg.ap.channel        = 6;
        ap_cfg.ap.max_connection = 2;
        ap_cfg.ap.authmode       = WIFI_AUTH_WPA_WPA2_PSK;

        (void)esp_wifi_set_mode(WIFI_MODE_APSTA);
        (void)esp_wifi_set_config(WIFI_IF_AP, &ap_cfg);
        pp_secure_zero(&ap_cfg, sizeof(ap_cfg));
        if (esp_wifi_start() != ESP_OK) {
            (void)esp_event_handler_unregister(WIFI_EVENT, ESP_EVENT_ANY_ID, &wifi_event_cb);
            (void)esp_event_handler_unregister(IP_EVENT, IP_EVENT_STA_GOT_IP, &wifi_event_cb);
            (void)esp_wifi_deinit();
            pp_secure_zero(ap_pwd, sizeof(ap_pwd));
            pp_secure_zero(&s_wifi_store, sizeof(s_wifi_store));
            pp_secure_zero(s_session_pin, sizeof(s_session_pin));
            return false;
        }
        if (!creds_loaded) {
            uint32_t rnd_pin = esp_random() % 1000000U;
            snprintf(s_session_pin, sizeof(s_session_pin), "%06lu", (unsigned long)rnd_pin);
            load_wifi_credentials(&s_wifi_store);
            creds_loaded = true;
        }
        s_portal_is_sta = false;
        snprintf(s_active_ssid, sizeof(s_active_ssid), "%s", ap_ssid);
        if (out_ssid) snprintf(out_ssid, ssid_cap, "%s", ap_ssid);
        if (out_pwd)  snprintf(out_pwd, pwd_cap, "%s", ap_pwd);
        pp_secure_zero(ap_pwd, sizeof(ap_pwd));
        if (out_url)  snprintf(out_url, url_cap, "http://192.168.4.1");
        if (out_is_sta) *out_is_sta = false;
    }

    if (!start_http_server()) {
        (void)esp_event_handler_unregister(WIFI_EVENT, ESP_EVENT_ANY_ID, &wifi_event_cb);
        (void)esp_event_handler_unregister(IP_EVENT, IP_EVENT_STA_GOT_IP, &wifi_event_cb);
        (void)esp_wifi_stop();
        (void)esp_wifi_deinit();
        pp_secure_zero(&s_wifi_store, sizeof(s_wifi_store));
        pp_secure_zero(s_session_pin, sizeof(s_session_pin));
        return false;
    }

    start_mdns_service();
    s_portal_up = true;
    if (connected_sta) {
        char ok_msg[128];
        snprintf(ok_msg, sizeof(ok_msg), "已连 %s，等待手机打开网页...", s_active_ssid);
        touch_activity(ok_msg);
    } else if (s_wifi_store.count == 0U) {
        touch_activity("等待手机扫码连接...");
    } else if (cand_count == 0) {
        touch_activity("附近无已存 2.4G Wi-Fi，已启本地热点");
    } else {
        touch_activity("已存 Wi-Fi 连接失败，已启本地热点");
    }
    ESP_LOGI(TAG, "Portal started (%s, saved=%u, cached_scans=%d)",
             connected_sta ? "STA" : "APSTA", (unsigned)s_wifi_store.count, s_cached_scan_cnt);
    return true;
}

bool pp_portal_impl_poll(uint32_t *out_idle_remain_sec, char *out_status, size_t status_cap) {
    if (!s_portal_up) return false;
    uint64_t now_ms = (uint64_t)(esp_timer_get_time() / 1000LL);
    uint64_t last_ms = 0;
    bool     ota_pend = false;
    bool     ota_shown = false;
    uint64_t ota_at_ms = 0;
    char status_copy[128] = { 0 };
    portENTER_CRITICAL(&s_portal_mux);
    last_ms   = s_last_req_ms;
    ota_pend  = s_ota_reboot_pend;
    ota_shown = s_ota_reboot_shown;
    ota_at_ms = s_ota_reboot_at_ms;
    if (ota_pend && !ota_shown) {
        s_ota_reboot_shown = true;
    }
    if (out_status && status_cap) {
        memcpy(status_copy, s_status_msg, sizeof(status_copy));
        status_copy[sizeof(status_copy) - 1U] = '\0';
    }
    portEXIT_CRITICAL(&s_portal_mux);

    // 局域网 OTA 完成后由主任务（非刷屏态，高压轨已安全关断）顺序停服务、卸载 SD 卡并重启。
    // Perform deferred LAN OTA reboot on the main task (outside EPD refresh, HV rails off) after showing status.
    if (ota_pend && ota_shown && now_ms >= ota_at_ms) {
        pp_portal_impl_stop();
        hal_storage_unmount();
        ESP_LOGI(TAG, "LAN OTA rebooting cleanly from main task");
        esp_restart();
        return false;
    }

    uint64_t elapsed_sec = (now_ms >= last_ms) ? ((now_ms - last_ms) / 1000ULL) : 0;
    if (elapsed_sec >= PORTAL_IDLE_TIMEOUT_SEC) {
        return false;
    }
    if (out_idle_remain_sec) {
        *out_idle_remain_sec = PORTAL_IDLE_TIMEOUT_SEC - (uint32_t)elapsed_sec;
    }
    if (out_status && status_cap) {
        snprintf(out_status, status_cap, "%s", status_copy);
    }
    return true;
}

void pp_portal_impl_stop(void) {
    if (!s_portal_up) return;
    // 先置位全局停止标志，令阻塞中的 httpd_req_recv 循环快速退出，防止 httpd_stop() 死锁。
    // Signal stopping before httpd_stop() so any active httpd_req_recv loop aborts promptly without deadlock.
    s_stopping = true;
    stop_mdns_service();
    if (s_httpd) {
        (void)httpd_stop(s_httpd);
        s_httpd = NULL;
    }
    (void)esp_event_handler_unregister(WIFI_EVENT, ESP_EVENT_ANY_ID, &wifi_event_cb);
    (void)esp_event_handler_unregister(IP_EVENT, IP_EVENT_STA_GOT_IP, &wifi_event_cb);
    (void)esp_wifi_stop();
    (void)esp_wifi_deinit();
    s_portal_up        = false;
    s_portal_is_sta    = false;
    s_ota_reboot_pend  = false;
    s_ota_reboot_shown = false;
    s_ota_reboot_at_ms = 0;
    s_scan_busy        = false;
    s_cached_scan_cnt = 0;
    // 退出传书后立即擦除内存中的明文 Wi-Fi 密码与会话配对码，防止后续 Panic 写入 Flash Coredump 泄露。
    // Zero plaintext Wi-Fi credentials & session PIN in RAM on portal stop so Flash coredumps never leak them.
    pp_secure_zero(&s_wifi_store, sizeof(s_wifi_store));
    pp_secure_zero(s_session_pin, sizeof(s_session_pin));
    ESP_LOGI(TAG, "Portal stopped; Wi-Fi RF & mDNS powered down and memory reclaimed");
}
