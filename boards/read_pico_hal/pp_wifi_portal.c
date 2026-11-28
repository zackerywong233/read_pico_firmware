/*
 * SPDX-FileCopyrightText: 2026 mindreset
 * SPDX-License-Identifier: Apache-2.0
 *
 * 中文：按需启停的手机扫码无线传书/传字体/文件管理服务（平时 0mA 彻底断电，5 分钟闲置自动关闭）。
 *
 * English: On-demand QR-code wireless book/font/dict transfer and file management
 * portal (0mA when inactive; 3s STA reconnect or SoftAP fallback; 300s idle auto-off).
 *
 * 冻结：仅在进入 VIEW_WIFI_TRANSFER 时初始化 esp_wifi，退出或满 300s 无请求立即 deinit 释放射频。
 * Frozen: Initialize esp_wifi strictly inside VIEW_WIFI_TRANSFER and deinitialize
 * immediately upon exit or 300s inactivity timeout.
 */

#include "pp_board_read_pico.h"

#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "esp_event.h"
#include "esp_http_server.h"
#include "esp_log.h"
#include "esp_mac.h"
#include "esp_netif.h"
#include "esp_timer.h"
#include "esp_wifi.h"
#include "freertos/FreeRTOS.h"
#include "freertos/event_groups.h"
#include "nvs.h"
#include "nvs_flash.h"

static const char *TAG = "pp_portal";

#define PORTAL_IDLE_TIMEOUT_SEC 300U
#define WIFI_STA_CONNECTED_BIT  BIT0
#define WIFI_STA_FAIL_BIT       BIT1

static bool                s_netif_inited = false;
static esp_netif_t        *s_sta_netif    = NULL;
static esp_netif_t        *s_ap_netif     = NULL;
static EventGroupHandle_t  s_wifi_evg     = NULL;
static httpd_handle_t      s_httpd        = NULL;
static bool                s_portal_up    = false;
static uint64_t            s_last_req_ms  = 0;
static char                s_sta_ip[32]   = { 0 };
static char                s_status_msg[128] = { 0 };

static void touch_activity(const char *msg) {
    s_last_req_ms = (uint64_t)(esp_timer_get_time() / 1000LL);
    if (msg && msg[0]) {
        snprintf(s_status_msg, sizeof(s_status_msg), "%s", msg);
    }
}

/* ---- URL 解码与安全路径沙箱护栏 / URL Decode & Safe /sdcard Sandbox ---- */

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

static bool sanitize_sd_subpath(const char *rel, char *out_full, size_t cap) {
    if (!rel || !rel[0] || strstr(rel, "..") != NULL) return false;
    while (*rel == '/') rel++;
    if (!rel[0]) {
        snprintf(out_full, cap, "/sdcard/Books");
        return true;
    }
    snprintf(out_full, cap, "/sdcard/%s", rel);
    return true;
}

static void extract_json_field(const char *json, const char *key, char *out, size_t cap) {
    out[0] = '\0';
    char pat[48];
    snprintf(pat, sizeof(pat), "\"%s\"", key);
    const char *p = strstr(json, pat);
    if (!p) return;
    p = strchr(p + strlen(pat), ':');
    if (!p) return;
    p = strchr(p + 1, '"');
    if (!p) return;
    p++;
    size_t i = 0;
    while (*p && *p != '"' && i + 1 < cap) {
        if (*p == '\\' && p[1]) p++;
        out[i++] = *p++;
    }
    out[i] = '\0';
}

/* ---- HTTP REST 路由处理器 / HTTP REST Handlers ---- */

static esp_err_t handle_index(httpd_req_t *req) {
    touch_activity("手机已连接网页管理台");
    FILE *f = fopen("/assets/portal_ui.html.gz", "rb");
    if (!f) {
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "Missing UI asset");
        return ESP_FAIL;
    }
    httpd_resp_set_type(req, "text/html; charset=utf-8");
    httpd_resp_set_hdr(req, "Content-Encoding", "gzip");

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
    touch_activity(NULL);
    char qbuf[256] = { 0 }, raw_dir[160] = "/Books", dec_dir[160] = "/Books";
    if (httpd_req_get_url_query_str(req, qbuf, sizeof(qbuf)) == ESP_OK) {
        (void)httpd_query_key_value(qbuf, "dir", raw_dir, sizeof(raw_dir));
        url_decode(raw_dir, dec_dir, sizeof(dec_dir));
    }

    char full_dir[320];
    if (!sanitize_sd_subpath(dec_dir, full_dir, sizeof(full_dir))) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Invalid path");
        return ESP_FAIL;
    }

    httpd_resp_set_type(req, "application/json; charset=utf-8");
    char hdr[96];
    snprintf(hdr, sizeof(hdr), "{\"free_mb\":%u,\"items\":[", (unsigned)hal_storage_free_mb());
    httpd_resp_sendstr_chunk(req, hdr);

    DIR *d = opendir(full_dir);
    bool first = true;
    if (d) {
        struct dirent *ent;
        while ((ent = readdir(d)) != NULL) {
            if (ent->d_name[0] == '.') continue;
            char item_p[384];
            snprintf(item_p, sizeof(item_p), "%s/%s", full_dir, ent->d_name);
            struct stat st;
            if (stat(item_p, &st) != 0) continue;

            // Escape quotes in filename
            char safe_name[192];
            size_t si = 0;
            for (size_t k = 0; ent->d_name[k] && si + 2 < sizeof(safe_name); ++k) {
                if (ent->d_name[k] == '"' || ent->d_name[k] == '\\') safe_name[si++] = '\\';
                safe_name[si++] = ent->d_name[k];
            }
            safe_name[si] = '\0';

            char row[280];
            snprintf(row, sizeof(row), "%s{\"name\":\"%s\",\"is_dir\":%s,\"size\":%lu}",
                     first ? "" : ",", safe_name, S_ISDIR(st.st_mode) ? "true" : "false",
                     (unsigned long)st.st_size);
            httpd_resp_sendstr_chunk(req, row);
            first = false;
        }
        closedir(d);
    }
    httpd_resp_sendstr_chunk(req, "]}");
    httpd_resp_sendstr_chunk(req, NULL);
    return ESP_OK;
}

static esp_err_t handle_api_upload(httpd_req_t *req) {
    char qbuf[384] = { 0 }, raw_dir[160] = "/Books", raw_name[160] = { 0 };
    char dec_dir[160] = "/Books", dec_name[160] = { 0 };
    if (httpd_req_get_url_query_str(req, qbuf, sizeof(qbuf)) == ESP_OK) {
        (void)httpd_query_key_value(qbuf, "dir", raw_dir, sizeof(raw_dir));
        (void)httpd_query_key_value(qbuf, "name", raw_name, sizeof(raw_name));
        url_decode(raw_dir, dec_dir, sizeof(dec_dir));
        url_decode(raw_name, dec_name, sizeof(dec_name));
    }

    char base_dir[280];
    if (!dec_name[0] || strchr(dec_name, '/') || strstr(dec_name, "..") ||
        !sanitize_sd_subpath(dec_dir, base_dir, sizeof(base_dir))) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Bad upload target");
        return ESP_FAIL;
    }

    (void)mkdir(base_dir, 0777);
    char final_path[460], part_path[468];
    snprintf(final_path, sizeof(final_path), "%s/%s", base_dir, dec_name);
    snprintf(part_path, sizeof(part_path), "%s.part", final_path);

    const size_t buf_sz = 65536U;
    char *rx_buf = (char *)hal_psram_alloc(buf_sz);
    if (!rx_buf) {
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "No PSRAM");
        return ESP_FAIL;
    }

    FILE *fw = fopen(part_path, "wb");
    if (!fw) {
        hal_psram_free(rx_buf);
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "SD write failed");
        return ESP_FAIL;
    }

    size_t remaining = req->content_len;
    size_t received_total = 0;
    while (remaining > 0) {
        size_t to_recv = remaining > buf_sz ? buf_sz : remaining;
        int ret = httpd_req_recv(req, rx_buf, to_recv);
        if (ret <= 0) {
            if (ret == HTTPD_SOCK_ERR_TIMEOUT) continue;
            fclose(fw);
            unlink(part_path);
            hal_psram_free(rx_buf);
            return ESP_FAIL;
        }
        if (fwrite(rx_buf, 1, (size_t)ret, fw) != (size_t)ret) {
            fclose(fw);
            unlink(part_path);
            hal_psram_free(rx_buf);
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

    fclose(fw);
    hal_psram_free(rx_buf);
    unlink(final_path);
    if (rename(part_path, final_path) != 0) {
        unlink(part_path);
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "Rename failed");
        return ESP_FAIL;
    }

    char done_msg[128];
    snprintf(done_msg, sizeof(done_msg), "✓ 已接收《%s》", dec_name);
    touch_activity(done_msg);
    httpd_resp_sendstr(req, "{\"ok\":true}");
    return ESP_OK;
}

static esp_err_t handle_api_mkdir(httpd_req_t *req) {
    char body[384] = { 0 };
    int n = httpd_req_recv(req, body, sizeof(body) - 1);
    if (n <= 0) return ESP_FAIL;
    body[n] = '\0';

    char dir[160], name[128], base[280], full[420];
    extract_json_field(body, "dir", dir, sizeof(dir));
    extract_json_field(body, "name", name, sizeof(name));
    if (!name[0] || strchr(name, '/') || strstr(name, "..") ||
        !sanitize_sd_subpath(dir, base, sizeof(base))) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Invalid folder");
        return ESP_FAIL;
    }
    snprintf(full, sizeof(full), "%s/%s", base, name);
    (void)mkdir(full, 0777);
    touch_activity("✓ 已新建文件夹");
    httpd_resp_sendstr(req, "{\"ok\":true}");
    return ESP_OK;
}

static esp_err_t handle_api_rename(httpd_req_t *req) {
    char body[512] = { 0 };
    int n = httpd_req_recv(req, body, sizeof(body) - 1);
    if (n <= 0) return ESP_FAIL;
    body[n] = '\0';

    char rel_p[200], new_name[128], old_full[320], new_full[460];
    extract_json_field(body, "path", rel_p, sizeof(rel_p));
    extract_json_field(body, "new_name", new_name, sizeof(new_name));
    if (!new_name[0] || strchr(new_name, '/') || strstr(new_name, "..") ||
        !sanitize_sd_subpath(rel_p, old_full, sizeof(old_full))) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Invalid rename");
        return ESP_FAIL;
    }
    const char *slash = strrchr(old_full, '/');
    if (!slash) return ESP_FAIL;
    snprintf(new_full, sizeof(new_full), "%.*s/%s", (int)(slash - old_full), old_full, new_name);
    (void)rename(old_full, new_full);
    touch_activity("✓ 已修改文件名称");
    httpd_resp_sendstr(req, "{\"ok\":true}");
    return ESP_OK;
}

static esp_err_t handle_api_delete(httpd_req_t *req) {
    char body[384] = { 0 };
    int n = httpd_req_recv(req, body, sizeof(body) - 1);
    if (n <= 0) return ESP_FAIL;
    body[n] = '\0';

    char rel_p[200], full[320];
    extract_json_field(body, "path", rel_p, sizeof(rel_p));
    if (!sanitize_sd_subpath(rel_p, full, sizeof(full))) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Invalid path");
        return ESP_FAIL;
    }
    struct stat st;
    if (stat(full, &st) == 0) {
        if (S_ISDIR(st.st_mode)) (void)rmdir(full);
        else (void)unlink(full);
    }
    touch_activity("✓ 已删除指定项目");
    httpd_resp_sendstr(req, "{\"ok\":true}");
    return ESP_OK;
}

static esp_err_t handle_api_clippings(httpd_req_t *req) {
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

static esp_err_t handle_api_wifi_config(httpd_req_t *req) {
    char body[256] = { 0 };
    int n = httpd_req_recv(req, body, sizeof(body) - 1);
    if (n <= 0) return ESP_FAIL;
    body[n] = '\0';

    char ssid[33] = { 0 }, pwd[65] = { 0 };
    extract_json_field(body, "ssid", ssid, sizeof(ssid));
    extract_json_field(body, "password", pwd, sizeof(pwd));
    if (!ssid[0]) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Empty SSID");
        return ESP_FAIL;
    }

    nvs_handle_t h;
    if (nvs_open("pp_wifi", NVS_READWRITE, &h) == ESP_OK) {
        (void)nvs_set_str(h, "ssid", ssid);
        (void)nvs_set_str(h, "pwd", pwd);
        (void)nvs_commit(h);
        nvs_close(h);
    }
    touch_activity("✓ 已保存家庭 Wi-Fi 凭证");
    httpd_resp_sendstr(req, "{\"ok\":true}");
    return ESP_OK;
}

/* ---- Wi-Fi 事件监听与按需启停控制 / Wi-Fi Lifecycle ---- */

static void wifi_event_cb(void *arg, esp_event_base_t base, int32_t id, void *data) {
    (void)arg;
    if (base == WIFI_EVENT && id == WIFI_EVENT_STA_DISCONNECTED) {
        if (s_wifi_evg) xEventGroupSetBits(s_wifi_evg, WIFI_STA_FAIL_BIT);
    } else if (base == IP_EVENT && id == IP_EVENT_STA_GOT_IP) {
        ip_event_got_ip_t *ev = (ip_event_got_ip_t *)data;
        snprintf(s_sta_ip, sizeof(s_sta_ip), IPSTR, IP2STR(&ev->ip_info.ip));
        if (s_wifi_evg) xEventGroupSetBits(s_wifi_evg, WIFI_STA_CONNECTED_BIT);
    }
}

static esp_err_t handle_api_reading_data(httpd_req_t *req) {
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

static bool start_http_server(void) {
    httpd_config_t cfg = HTTPD_DEFAULT_CONFIG();
    cfg.max_uri_handlers = 12;
    cfg.stack_size       = 12288;
    cfg.lru_purge_enable = true;
    if (httpd_start(&s_httpd, &cfg) != ESP_OK) return false;

    static const httpd_uri_t uris[] = {
        { .uri = "/",                 .method = HTTP_GET,  .handler = handle_index },
        { .uri = "/api/list",         .method = HTTP_GET,  .handler = handle_api_list },
        { .uri = "/api/upload",       .method = HTTP_POST, .handler = handle_api_upload },
        { .uri = "/api/mkdir",        .method = HTTP_POST, .handler = handle_api_mkdir },
        { .uri = "/api/rename",       .method = HTTP_POST, .handler = handle_api_rename },
        { .uri = "/api/delete",       .method = HTTP_POST, .handler = handle_api_delete },
        { .uri = "/api/clippings",    .method = HTTP_GET,  .handler = handle_api_clippings },
        { .uri = "/api/reading_data", .method = HTTP_GET,  .handler = handle_api_reading_data },
        { .uri = "/api/wifi_config",  .method = HTTP_POST, .handler = handle_api_wifi_config },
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
        (void)esp_netif_init();
        esp_err_t ev_err = esp_event_loop_create_default();
        if (ev_err != ESP_OK && ev_err != ESP_ERR_INVALID_STATE) return false;
        s_wifi_evg = xEventGroupCreate();
        s_netif_inited = true;
    }

    if (!s_sta_netif) s_sta_netif = esp_netif_create_default_wifi_sta();
    if (!s_ap_netif)  s_ap_netif  = esp_netif_create_default_wifi_ap();

    wifi_init_config_t wcfg = WIFI_INIT_CONFIG_DEFAULT();
    if (esp_wifi_init(&wcfg) != ESP_OK) return false;

    (void)esp_event_handler_register(WIFI_EVENT, ESP_EVENT_ANY_ID, &wifi_event_cb, NULL);
    (void)esp_event_handler_register(IP_EVENT, IP_EVENT_STA_GOT_IP, &wifi_event_cb, NULL);

    // 1. 若 NVS 已保存家庭 Wi-Fi 凭证，优先尝试 3 秒重连同一局域网！
    // 1. Try 3-second fast STA reconnect if home Wi-Fi credentials exist in NVS.
    char saved_ssid[33] = { 0 }, saved_pwd[65] = { 0 };
    nvs_handle_t nh;
    if (nvs_open("pp_wifi", NVS_READONLY, &nh) == ESP_OK) {
        size_t l1 = sizeof(saved_ssid), l2 = sizeof(saved_pwd);
        (void)nvs_get_str(nh, "ssid", saved_ssid, &l1);
        (void)nvs_get_str(nh, "pwd", saved_pwd, &l2);
        nvs_close(nh);
    }

    bool connected_sta = false;
    if (saved_ssid[0]) {
        xEventGroupClearBits(s_wifi_evg, WIFI_STA_CONNECTED_BIT | WIFI_STA_FAIL_BIT);
        wifi_config_t sta_cfg = { 0 };
        strncpy((char *)sta_cfg.sta.ssid, saved_ssid, sizeof(sta_cfg.sta.ssid) - 1);
        strncpy((char *)sta_cfg.sta.password, saved_pwd, sizeof(sta_cfg.sta.password) - 1);
        (void)esp_wifi_set_mode(WIFI_MODE_STA);
        (void)esp_wifi_set_config(WIFI_IF_STA, &sta_cfg);
        if (esp_wifi_start() == ESP_OK && esp_wifi_connect() == ESP_OK) {
            EventBits_t bits = xEventGroupWaitBits(s_wifi_evg,
                                                   WIFI_STA_CONNECTED_BIT | WIFI_STA_FAIL_BIT,
                                                   pdTRUE, pdFALSE, pdMS_TO_TICKS(3000));
            if (bits & WIFI_STA_CONNECTED_BIT) {
                connected_sta = true;
            } else {
                (void)esp_wifi_stop();
            }
        }
    }

    // 2. 未配网或家庭 Wi-Fi 不在身边：自动建立本地轻量热点 PicoPure-XXXX！
    // 2. Fallback: Bring up local SoftAP PicoPure-XXXX at 192.168.4.1.
    if (connected_sta) {
        if (out_ssid) snprintf(out_ssid, ssid_cap, "%s", saved_ssid);
        if (out_pwd)  out_pwd[0] = '\0';
        if (out_url)  snprintf(out_url, url_cap, "http://%s", s_sta_ip);
        if (out_is_sta) *out_is_sta = true;
    } else {
        uint8_t mac[6] = { 0 };
        (void)esp_read_mac(mac, ESP_MAC_WIFI_SOFTAP);
        char ap_ssid[32];
        const char *ap_pwd = "picopure";
        snprintf(ap_ssid, sizeof(ap_ssid), "PicoPure-%02X%02X", mac[4], mac[5]);

        wifi_config_t ap_cfg = { 0 };
        strncpy((char *)ap_cfg.ap.ssid, ap_ssid, sizeof(ap_cfg.ap.ssid) - 1);
        ap_cfg.ap.ssid_len       = (uint8_t)strlen(ap_ssid);
        strncpy((char *)ap_cfg.ap.password, ap_pwd, sizeof(ap_cfg.ap.password) - 1);
        ap_cfg.ap.channel        = 6;
        ap_cfg.ap.max_connection = 2;
        ap_cfg.ap.authmode       = WIFI_AUTH_WPA_WPA2_PSK;

        (void)esp_wifi_set_mode(WIFI_MODE_AP);
        (void)esp_wifi_set_config(WIFI_IF_AP, &ap_cfg);
        if (esp_wifi_start() != ESP_OK) {
            (void)esp_event_handler_unregister(WIFI_EVENT, ESP_EVENT_ANY_ID, &wifi_event_cb);
            (void)esp_event_handler_unregister(IP_EVENT, IP_EVENT_STA_GOT_IP, &wifi_event_cb);
            (void)esp_wifi_deinit();
            return false;
        }
        if (out_ssid) snprintf(out_ssid, ssid_cap, "%s", ap_ssid);
        if (out_pwd)  snprintf(out_pwd, pwd_cap, "%s", ap_pwd);
        if (out_url)  snprintf(out_url, url_cap, "http://192.168.4.1");
        if (out_is_sta) *out_is_sta = false;
    }

    if (!start_http_server()) {
        (void)esp_event_handler_unregister(WIFI_EVENT, ESP_EVENT_ANY_ID, &wifi_event_cb);
        (void)esp_event_handler_unregister(IP_EVENT, IP_EVENT_STA_GOT_IP, &wifi_event_cb);
        (void)esp_wifi_stop();
        (void)esp_wifi_deinit();
        return false;
    }

    s_portal_up = true;
    touch_activity("等待手机扫码连接...");
    ESP_LOGI(TAG, "Portal started (%s)", connected_sta ? "STA" : "AP");
    return true;
}

bool pp_portal_impl_poll(uint32_t *out_idle_remain_sec, char *out_status, size_t status_cap) {
    if (!s_portal_up) return false;
    uint64_t now_ms = (uint64_t)(esp_timer_get_time() / 1000LL);
    uint64_t elapsed_sec = (now_ms >= s_last_req_ms) ? ((now_ms - s_last_req_ms) / 1000ULL) : 0;
    if (elapsed_sec >= PORTAL_IDLE_TIMEOUT_SEC) {
        return false;
    }
    if (out_idle_remain_sec) {
        *out_idle_remain_sec = PORTAL_IDLE_TIMEOUT_SEC - (uint32_t)elapsed_sec;
    }
    if (out_status && status_cap) {
        snprintf(out_status, status_cap, "%s", s_status_msg);
    }
    return true;
}

void pp_portal_impl_stop(void) {
    if (!s_portal_up) return;
    if (s_httpd) {
        (void)httpd_stop(s_httpd);
        s_httpd = NULL;
    }
    (void)esp_event_handler_unregister(WIFI_EVENT, ESP_EVENT_ANY_ID, &wifi_event_cb);
    (void)esp_event_handler_unregister(IP_EVENT, IP_EVENT_STA_GOT_IP, &wifi_event_cb);
    (void)esp_wifi_stop();
    (void)esp_wifi_deinit();
    s_portal_up = false;
    ESP_LOGI(TAG, "Portal stopped; Wi-Fi RF powered down and memory reclaimed");
}
