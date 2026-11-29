/*
 * SPDX-FileCopyrightText: 2026 mindreset
 * SPDX-License-Identifier: Apache-2.0
 *
 * 中文：按需启停的手机扫码无线传书/传字体/文件管理服务（平时 0mA 彻底断电，5 分钟闲置自动关闭）。
 *       支持最多 10 组 2.4GHz Wi-Fi 自动扫描择优直连、手机端扫描/管理列表，以及机身 NVS +
 *       TF 卡硬件绑定 AES-256-GCM 加密备份（/sdcard/.picopure/wifi.enc）。
 *
 * English: On-demand QR-code wireless book/font/dict transfer and file management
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
#include <sys/stat.h>
#include <unistd.h>

#include "esp_event.h"
#include "esp_http_server.h"
#include "esp_log.h"
#include "esp_mac.h"
#include "esp_netif.h"
#include "esp_random.h"
#include "esp_timer.h"
#include "esp_wifi.h"
#include "freertos/FreeRTOS.h"
#include "freertos/event_groups.h"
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
static bool                s_portal_is_sta    = false;
static bool                s_scan_busy        = false;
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
    for (size_t i = 0; src && src[i] && o + 2 < cap; ++i) {
        unsigned char c = (unsigned char)src[i];
        if (c == '"' || c == '\\') {
            dst[o++] = '\\';
            dst[o++] = (char)c;
        } else if (c < 0x20U) {
            dst[o++] = ' ';
        } else {
            dst[o++] = (char)c;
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

// 禁止通过 HTTP 文件管理接口删除/改名系统根目录、Wi-Fi 密文库与 ORD-1 阅读数据目录。
// Protect top-level system directories, encrypted Wi-Fi vault (.picopure), and ORD-1 data from HTTP mutation.
static bool is_protected_sd_subpath(const char *rel) {
    if (!rel) return true;
    while (*rel == '/') rel++;
    if (!rel[0]) return true;
    if (rel[0] == '.') return true; // .picopure/* 等隐藏系统目录
    if (strncasecmp(rel, "ReadingData", 11) == 0 && (rel[11] == '\0' || rel[11] == '/')) return true;
    // 禁止直接删除或重命名顶级系统目录本身（允许操作其子项）
    // Forbid deleting/renaming top-level root directories themselves (children remain manageable).
    if (strcasecmp(rel, "Books") == 0 || strcasecmp(rel, "Fonts") == 0 ||
        strcasecmp(rel, "Dicts") == 0 || strcasecmp(rel, "Lockscreen") == 0) {
        return true;
    }
    return false;
}

static int recv_small_body(httpd_req_t *req, char *buf, size_t cap) {
    if (!req || !buf || cap < 2U) return -1;
    size_t want = req->content_len;
    if (want == 0U || want >= cap) return -1;
    size_t got = 0;
    while (got < want) {
        int r = httpd_req_recv(req, buf + got, want - got);
        if (r <= 0) {
            if (r == HTTPD_SOCK_ERR_TIMEOUT) continue;
            return -1;
        }
        got += (size_t)r;
    }
    buf[got] = '\0';
    return (int)got;
}

static void extract_json_field(const char *json, const char *key, char *out, size_t cap) {
    if (!out || cap == 0) return;
    out[0] = '\0';
    if (!json || !key) return;
    char pat[48];
    snprintf(pat, sizeof(pat), "\"%s\"", key);
    const char *p = strstr(json, pat);
    if (!p) return;
    p = strchr(p + strlen(pat), ':');
    if (!p) return;
    p++;
    while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n') p++;
    if (*p != '"') return;
    p++;
    size_t i = 0;
    while (*p && *p != '"' && i + 1 < cap) {
        if (*p == '\\' && p[1]) {
            p++;
            if (*p == 'n')      out[i++] = '\n';
            else if (*p == 'r') out[i++] = '\r';
            else if (*p == 't') out[i++] = '\t';
            else                out[i++] = *p;
            p++;
        } else {
            out[i++] = *p++;
        }
    }
    out[i] = '\0';
}

/* ---- 方案 B：NVS 主存 + TF 卡硬件绑定加密双写 / Dual NVS + Encrypted SD Vault ---- */

static void get_device_hw_uid(uint8_t out_uid[6]) {
    memset(out_uid, 0, 6U);
    if (esp_efuse_mac_get_default(out_uid) != ESP_OK) {
        (void)esp_read_mac(out_uid, ESP_MAC_WIFI_STA);
    }
}

static bool save_store_to_nvs(const pp_wifi_store_t *store) {
    uint8_t raw[1200];
    size_t len = pp_wifi_store_serialize(store, raw, sizeof(raw));
    if (len == 0U) return false;

    nvs_handle_t h;
    if (nvs_open("pp_wifi", NVS_READWRITE, &h) != ESP_OK) return false;
    esp_err_t e1 = nvs_set_blob(h, "list_v1", raw, len);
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
    get_device_hw_uid(uid);
    esp_fill_random(nonce, sizeof(nonce));
    return pp_wifi_vault_save_file(WIFI_VAULT_SD_PATH, store, uid, nonce);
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
        }
        nvs_close(h);
    }

    // 仅当 NVS 完全缺失凭证键（例如刚执行整片擦除重刷固件）时，才尝试用本机硬件 UID 从 TF 卡密文恢复；
    // 若 NVS 已存在显式空列表（用户主动删光全部 Wi-Fi），则不再从旧卡密文复活已删条目。
    // Only recover from hardware-bound SD vault when NVS has no saved list at all (e.g. clean flash),
    // never resurrecting networks when the user intentionally deleted all profiles in NVS.
    if (!loaded_nvs && hal_storage_is_mounted()) {
        uint8_t uid[6];
        get_device_hw_uid(uid);
        pp_wifi_store_t sd_store;
        if (pp_wifi_vault_load_file(WIFI_VAULT_SD_PATH, uid, &sd_store) && sd_store.count > 0U) {
            *store = sd_store;
            (void)save_store_to_nvs(store);
            ESP_LOGI(TAG, "Recovered %u Wi-Fi profile(s) from encrypted SD vault", (unsigned)store->count);
            return;
        }
    }

    if (migrated) {
        (void)save_wifi_credentials(store, NULL);
    } else if (store->count > 0U && hal_storage_is_mounted()) {
        struct stat st;
        if (stat(WIFI_VAULT_SD_PATH, &st) != 0) {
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

            char safe_name[192];
            json_escape(ent->d_name, safe_name, sizeof(safe_name));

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
    if (recv_small_body(req, body, sizeof(body)) <= 0) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Bad body");
        return ESP_FAIL;
    }

    char dir[160], name[128], base[280], full[420];
    extract_json_field(body, "dir", dir, sizeof(dir));
    extract_json_field(body, "name", name, sizeof(name));
    if (!name[0] || name[0] == '.' || strchr(name, '/') || strstr(name, "..") ||
        !sanitize_sd_subpath(dir, base, sizeof(base))) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Invalid folder");
        return ESP_FAIL;
    }
    snprintf(full, sizeof(full), "%s/%s", base, name);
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
    char body[512] = { 0 };
    if (recv_small_body(req, body, sizeof(body)) <= 0) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Bad body");
        return ESP_FAIL;
    }

    char rel_p[200], new_name[128], old_full[320], new_full[460];
    extract_json_field(body, "path", rel_p, sizeof(rel_p));
    extract_json_field(body, "new_name", new_name, sizeof(new_name));
    if (!new_name[0] || new_name[0] == '.' || strchr(new_name, '/') || strstr(new_name, "..") ||
        is_protected_sd_subpath(rel_p) || !sanitize_sd_subpath(rel_p, old_full, sizeof(old_full))) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Invalid rename");
        return ESP_FAIL;
    }
    const char *slash = strrchr(old_full, '/');
    if (!slash) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Invalid path");
        return ESP_FAIL;
    }
    snprintf(new_full, sizeof(new_full), "%.*s/%s", (int)(slash - old_full), old_full, new_name);
    if (rename(old_full, new_full) != 0) {
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "Rename failed");
        return ESP_FAIL;
    }
    touch_activity("✓ 已修改文件名称");
    httpd_resp_set_type(req, "application/json; charset=utf-8");
    httpd_resp_sendstr(req, "{\"ok\":true}");
    return ESP_OK;
}

static esp_err_t handle_api_delete(httpd_req_t *req) {
    char body[384] = { 0 };
    if (recv_small_body(req, body, sizeof(body)) <= 0) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Bad body");
        return ESP_FAIL;
    }

    char rel_p[200], full[320];
    extract_json_field(body, "path", rel_p, sizeof(rel_p));
    if (is_protected_sd_subpath(rel_p) || !sanitize_sd_subpath(rel_p, full, sizeof(full))) {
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

static esp_err_t handle_api_wifi_list(httpd_req_t *req) {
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
    httpd_resp_sendstr_chunk(req, hdr);

    for (int i = 0; i < n; ++i) {
        char esc_ssid[96], row[128];
        json_escape(s_wifi_store.items[order[i]].ssid, esc_ssid, sizeof(esc_ssid));
        snprintf(row, sizeof(row), "%s\"%s\"", i == 0 ? "" : ",", esc_ssid);
        httpd_resp_sendstr_chunk(req, row);
    }
    httpd_resp_sendstr_chunk(req, "]}");
    httpd_resp_sendstr_chunk(req, NULL);
    return ESP_OK;
}

static esp_err_t handle_api_wifi_scan(httpd_req_t *req) {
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
    httpd_resp_sendstr_chunk(req, "{\"aps\":[");
    for (int i = 0; i < s_cached_scan_cnt; ++i) {
        char esc_ssid[96], row[192];
        json_escape(s_cached_scans[i].ssid, esc_ssid, sizeof(esc_ssid));
        snprintf(row, sizeof(row), "%s{\"ssid\":\"%s\",\"rssi\":%d,\"ch\":%u,\"auth\":%s}",
                 i == 0 ? "" : ",", esc_ssid, (int)s_cached_scans[i].rssi,
                 (unsigned)s_cached_scans[i].channel,
                 s_cached_scans[i].has_auth ? "true" : "false");
        httpd_resp_sendstr_chunk(req, row);
    }
    httpd_resp_sendstr_chunk(req, "]}");
    httpd_resp_sendstr_chunk(req, NULL);
    return ESP_OK;
}

static esp_err_t handle_api_wifi_config(httpd_req_t *req) {
    char body[512] = { 0 };
    if (recv_small_body(req, body, sizeof(body)) <= 0) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Bad body");
        return ESP_FAIL;
    }

    char ssid[PP_WIFI_SSID_MAX_LEN + 1U] = { 0 };
    char pwd[PP_WIFI_PWD_MAX_LEN + 1U]   = { 0 };
    extract_json_field(body, "ssid", ssid, sizeof(ssid));
    extract_json_field(body, "password", pwd, sizeof(pwd));
    if (!ssid[0]) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Empty SSID");
        return ESP_FAIL;
    }

    if (!pp_wifi_store_upsert(&s_wifi_store, ssid, pwd)) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Invalid SSID or password length");
        return ESP_FAIL;
    }

    bool sd_ok = false;
    if (!save_wifi_credentials(&s_wifi_store, &sd_ok)) {
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "Failed to persist Wi-Fi");
        return ESP_FAIL;
    }

    touch_activity("✓ 已保存 Wi-Fi 凭证");
    httpd_resp_set_type(req, "application/json; charset=utf-8");
    char resp[96];
    snprintf(resp, sizeof(resp), "{\"ok\":true,\"count\":%u,\"sd_backed\":%s}",
             (unsigned)s_wifi_store.count, sd_ok ? "true" : "false");
    httpd_resp_sendstr(req, resp);
    return ESP_OK;
}

static esp_err_t handle_api_wifi_delete(httpd_req_t *req) {
    char body[256] = { 0 };
    if (recv_small_body(req, body, sizeof(body)) <= 0) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Bad body");
        return ESP_FAIL;
    }

    char ssid[PP_WIFI_SSID_MAX_LEN + 1U] = { 0 };
    extract_json_field(body, "ssid", ssid, sizeof(ssid));
    if (!ssid[0] || !pp_wifi_store_delete(&s_wifi_store, ssid)) {
        httpd_resp_send_err(req, HTTPD_404_NOT_FOUND, "SSID not found");
        return ESP_FAIL;
    }

    bool sd_ok = false;
    if (!save_wifi_credentials(&s_wifi_store, &sd_ok)) {
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "Failed to persist delete");
        return ESP_FAIL;
    }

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
        strncpy((char *)sta_cfg.sta.ssid, cred->ssid, sizeof(sta_cfg.sta.ssid) - 1);
        strncpy((char *)sta_cfg.sta.password, cred->password, sizeof(sta_cfg.sta.password) - 1);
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
        if (esp_wifi_set_config(WIFI_IF_STA, &sta_cfg) != ESP_OK ||
            esp_wifi_connect() != ESP_OK) {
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
    cfg.max_uri_handlers = 16;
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
        { .uri = "/api/wifi_list",    .method = HTTP_GET,  .handler = handle_api_wifi_list },
        { .uri = "/api/wifi_scan",    .method = HTTP_GET,  .handler = handle_api_wifi_scan },
        { .uri = "/api/wifi_config",  .method = HTTP_POST, .handler = handle_api_wifi_config },
        { .uri = "/api/wifi_delete",  .method = HTTP_POST, .handler = handle_api_wifi_delete },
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

    s_cached_scan_cnt = 0;
    s_active_ssid[0]  = '\0';
    s_sta_ip[0]       = '\0';
    s_portal_is_sta   = false;
    load_wifi_credentials(&s_wifi_store);

    wifi_init_config_t wcfg = WIFI_INIT_CONFIG_DEFAULT();
    if (esp_wifi_init(&wcfg) != ESP_OK) return false;

    (void)esp_event_handler_register(WIFI_EVENT, ESP_EVENT_ANY_ID, &wifi_event_cb, NULL);
    (void)esp_event_handler_register(IP_EVENT, IP_EVENT_STA_GOT_IP, &wifi_event_cb, NULL);

    // 1. 先按规范等待 WIFI_EVENT_STA_START，再执行一次 2.4GHz 主动扫描（缓存给网页点选，并按信号择优直连）！
    // 1. Wait for WIFI_EVENT_STA_START, run one 2.4GHz active scan (cached for portal UI), then join best match.
    bool connected_sta = false;
    int  cand_count    = 0;
    xEventGroupClearBits(s_wifi_evg, WIFI_STA_STARTED_BIT | WIFI_STA_CONNECTED_BIT |
                                     WIFI_STA_DISCONN_BIT | WIFI_SCAN_DONE_BIT);
    (void)esp_wifi_set_mode(WIFI_MODE_STA);
    if (esp_wifi_start() == ESP_OK) {
        EventBits_t st = xEventGroupWaitBits(s_wifi_evg, WIFI_STA_STARTED_BIT,
                                             pdTRUE, pdFALSE, pdMS_TO_TICKS(2000));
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
        const char *ap_pwd = "picopure";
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
        if (esp_wifi_start() != ESP_OK) {
            (void)esp_event_handler_unregister(WIFI_EVENT, ESP_EVENT_ANY_ID, &wifi_event_cb);
            (void)esp_event_handler_unregister(IP_EVENT, IP_EVENT_STA_GOT_IP, &wifi_event_cb);
            (void)esp_wifi_deinit();
            return false;
        }
        s_portal_is_sta = false;
        snprintf(s_active_ssid, sizeof(s_active_ssid), "%s", ap_ssid);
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
    char status_copy[128] = { 0 };
    portENTER_CRITICAL(&s_portal_mux);
    last_ms = s_last_req_ms;
    if (out_status && status_cap) {
        memcpy(status_copy, s_status_msg, sizeof(status_copy));
        status_copy[sizeof(status_copy) - 1U] = '\0';
    }
    portEXIT_CRITICAL(&s_portal_mux);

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
    if (s_httpd) {
        (void)httpd_stop(s_httpd);
        s_httpd = NULL;
    }
    (void)esp_event_handler_unregister(WIFI_EVENT, ESP_EVENT_ANY_ID, &wifi_event_cb);
    (void)esp_event_handler_unregister(IP_EVENT, IP_EVENT_STA_GOT_IP, &wifi_event_cb);
    (void)esp_wifi_stop();
    (void)esp_wifi_deinit();
    s_portal_up       = false;
    s_portal_is_sta   = false;
    s_scan_busy       = false;
    s_cached_scan_cnt = 0;
    ESP_LOGI(TAG, "Portal stopped; Wi-Fi RF powered down and memory reclaimed");
}
