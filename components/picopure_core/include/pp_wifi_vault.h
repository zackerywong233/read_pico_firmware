/*
 * SPDX-FileCopyrightText: 2026 mindreset
 * SPDX-License-Identifier: MIT
 *
 * 中文：多 Wi-Fi 凭证管理、2.4GHz 扫描结果匹配排序，以及硬件 UID 绑定的 AES-256-GCM
 *       加密保险库（用于 /sdcard/.picopure/wifi.enc 同步备份，与 ORD-1 阅读数据彻底隔离）。
 *
 * English: Multi-network Wi-Fi credential store, 2.4GHz scan matching/ranking, and
 * hardware-UID-bound AES-256-GCM encrypted vault for /sdcard/.picopure/wifi.enc
 * (strictly isolated from plain-text ORD-1 /ReadingData).
 *
 * 冻结：绝不将 Wi-Fi 凭证写入 /ReadingData/ (ORD-1)；绝不以明文落盘至 TF 卡。
 * Frozen: Never store Wi-Fi credentials inside /ReadingData/ (ORD-1) or in plaintext on SD.
 */

#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define PP_WIFI_MAX_SAVED         10U
#define PP_WIFI_SSID_MAX_LEN      32U
#define PP_WIFI_PWD_MAX_LEN       64U
#define PP_WIFI_VAULT_NONCE_LEN   12U
#define PP_WIFI_VAULT_TAG_LEN     16U
#define PP_WIFI_VAULT_HDR_LEN     18U
#define PP_WIFI_VAULT_MAX_BLOB    1536U
#define PP_WALLPAPER_MAX_BYTES    (1536U * 1024U)

/// 单条已保存 Wi-Fi 凭证 / Single saved Wi-Fi credential
typedef struct {
    char     ssid[PP_WIFI_SSID_MAX_LEN + 1U];     ///< UTF-8 SSID (1..32 字节)
    char     password[PP_WIFI_PWD_MAX_LEN + 1U];  ///< 密码（开放网络可为空串）
    uint32_t last_ok_seq;                         ///< 单调递增使用/保存序号（越大越优先）
} pp_wifi_cred_t;

/// 多 Wi-Fi 凭证表（最多 10 组，满额按 LRU 淘汰） / Multi-Wi-Fi credential table (max 10, LRU eviction)
typedef struct {
    uint8_t        count;                         ///< 当前有效条数 0..PP_WIFI_MAX_SAVED
    uint32_t       next_seq;                      ///< 下一次更新分配的单调序号
    pp_wifi_cred_t items[PP_WIFI_MAX_SAVED];      ///< 凭证数组
} pp_wifi_store_t;

/// 扫描到的单个 2.4GHz AP 条目 / Scanned 2.4GHz AP descriptor
typedef struct {
    char    ssid[PP_WIFI_SSID_MAX_LEN + 1U];      ///< 热点名称
    uint8_t bssid[6];                             ///< AP MAC 地址（供直连提速）
    uint8_t channel;                              ///< 2.4GHz 信道 1..14
    int8_t  rssi;                                 ///< 信号强度 dBm（越大越强）
    bool    has_auth;                             ///< 是否加密（false 为开放热点）
} pp_wifi_scan_ap_t;

/// 匹配并排序后的候选连接目标 / Ranked connection candidate matching saved store & live scan
typedef struct {
    int     cred_index;                           ///< 对应 pp_wifi_store_t.items 下标
    int     scan_index;                           ///< 对应扫描列表下标
    int8_t  rssi;                                 ///< 该 SSID 最强信号 dBm
    uint8_t channel;                              ///< 目标 AP 信道
    uint8_t bssid[6];                             ///< 目标 AP BSSID
} pp_wifi_candidate_t;

/// 防编译器优化的敏感内存安全清零（供密码/密钥/PIN 退出路径复用）。
/// Compiler-barrier-protected zeroization for passwords, keys, and session PINs.
void pp_secure_zero(void *ptr, size_t len);

/// 恒定时间字节序列比较（防侧信道时序泄露）。
/// Constant-time byte comparison to prevent timing side-channels.
bool pp_ct_equal(const uint8_t *a, const uint8_t *b, size_t len);

/// 初始化空 Wi-Fi 凭证表。/ Initialize an empty Wi-Fi credential store.
void pp_wifi_store_init(pp_wifi_store_t *store);

/// 新增或更新 Wi-Fi 凭证（同名覆盖密码，满 10 条淘汰最久未使用项）。
/// Upsert Wi-Fi credential by SSID (updates existing, evicts LRU entry when full).
bool pp_wifi_store_upsert(pp_wifi_store_t *store, const char *ssid, const char *password);

/// 按 SSID 删除一条已保存凭证。/ Delete a saved credential by exact SSID.
bool pp_wifi_store_delete(pp_wifi_store_t *store, const char *ssid);

/// 标记某 SSID 最近一次连接成功，刷新其优先级与 LRU 序号。
/// Bump sequence number when a saved SSID connects successfully.
void pp_wifi_store_mark_connected(pp_wifi_store_t *store, const char *ssid);

/// 查找某 SSID 在表中的下标，未找到返回 -1。/ Find credential index by SSID, or -1.
int pp_wifi_store_find(const pp_wifi_store_t *store, const char *ssid);

/// 对扫描到的 2.4GHz AP 列表按 SSID 去重（保留最强 RSSI）并按信号强弱降序排序。
/// Deduplicate scanned APs by SSID (keeping strongest RSSI) and sort strongest-first.
int pp_wifi_dedup_scan_list(const pp_wifi_scan_ap_t *in_aps, int in_count,
                            pp_wifi_scan_ap_t *out_aps, int max_out);

/// 将已保存凭证与现场扫描结果求交集，按信号最强（同信号按最近成功优先）输出候选连接队列。
/// Match saved credentials against live 2.4GHz scan results and rank by RSSI then recency.
int pp_wifi_match_and_rank(const pp_wifi_store_t *store,
                           const pp_wifi_scan_ap_t *scans, int scan_count,
                           pp_wifi_candidate_t *out_cands, int max_cands);

/// 将凭证表序列化为紧凑二进制明文缓冲区，返回写入字节数（失败返回 0）。
/// Serialize credential store to compact binary plaintext; returns byte length or 0 on error.
size_t pp_wifi_store_serialize(const pp_wifi_store_t *store, uint8_t *out_buf, size_t out_cap);

/// 从紧凑二进制缓冲区反序列化凭证表。/ Deserialize credential store from binary plaintext.
bool pp_wifi_store_deserialize(const uint8_t *buf, size_t len, pp_wifi_store_t *out_store);

/// 流式 FIPS 180-4 SHA-256 上下文（供无线 OTA 分块端到端校验复用）。
/// Streaming FIPS 180-4 SHA-256 context (reused by LAN OTA chunked verification).
typedef struct {
    uint32_t state[8];
    uint64_t total_len;
    uint8_t  buf[64];
    size_t   buf_len;
} pp_sha256_ctx_t;

/// 初始化流式 SHA-256 上下文。/ Initialize streaming SHA-256 context.
void pp_sha256_init(pp_sha256_ctx_t *ctx);

/// 追加任意长度数据到流式 SHA-256 上下文。/ Feed arbitrary chunk into streaming SHA-256.
void pp_sha256_update(pp_sha256_ctx_t *ctx, const uint8_t *data, size_t len);

/// 结束流式 SHA-256 并输出 32 字节摘要。/ Finalize streaming SHA-256 into 32-byte digest.
void pp_sha256_final(pp_sha256_ctx_t *ctx, uint8_t out_digest[32]);

/// 标准 FIPS 180-4 SHA-256 哈希。/ Standard FIPS 180-4 SHA-256 hash.
void pp_sha256(const uint8_t *data, size_t len, uint8_t out_digest[32]);

/// 校验外置字体文件头魔数（接受 TTF/OTF/TTC，拒绝 WOFF/WOFF2/过小或损坏文件）。
/// Validate external font file magic bytes (accept TTF/OTF/TTC, reject WOFF/WOFF2/corrupt files).
bool pp_validate_font_magic(const uint8_t *hdr, size_t hdr_len, size_t file_size);

/// 判断文件名是否为受支持的锁屏壁纸图片后缀（.jpg/.jpeg/.png/.bmp，忽略大小写）。
/// Check whether filename has a supported lockscreen wallpaper extension (.jpg/.jpeg/.png/.bmp).
bool pp_is_wallpaper_filename(const char *filename);

/// 校验锁屏壁纸文件名后缀、文件大小上限（<= 1.5 MB）及 JPG/PNG/BMP 魔数。
/// Validate lockscreen wallpaper filename extension, <= 1.5 MB size cap, and JPG/PNG/BMP magic bytes.
bool pp_validate_wallpaper_file(const char *filename, const uint8_t *hdr, size_t hdr_len, size_t file_size);

/// 标准 NIST SP 800-38D AES-256-GCM 认证加解密（encrypt=true 加密生成 tag；false 验签解密）。
/// Standard NIST SP 800-38D AES-256-GCM authenticated encryption / decryption.
bool pp_aes256_gcm_crypt(bool encrypt,
                         const uint8_t key[32],
                         const uint8_t iv[12],
                         const uint8_t *aad, size_t aad_len,
                         const uint8_t *in, size_t len,
                         uint8_t *out,
                         uint8_t tag[16]);

/// 由 6 字节设备硬件 UID（如 ESP32-S3 eFuse Factory MAC）派生 256-bit 保险库密钥。
/// Derive a 256-bit vault key bound to the 6-byte hardware UID (e.g. eFuse Factory MAC).
void pp_wifi_derive_device_key(const uint8_t hw_uid[6], uint8_t out_key[32]);

/// 将多 Wi-Fi 凭证表封装为带认证标签的硬件绑定密文块（PPW1 格式）。
/// Seal credential store into an authenticated hardware-bound ciphertext blob (PPW1 format).
size_t pp_wifi_vault_seal(const pp_wifi_store_t *store,
                          const uint8_t hw_uid[6],
                          const uint8_t nonce[12],
                          uint8_t *out_blob, size_t out_cap);

/// 使用本机硬件 UID 验签并解密 PPW1 密文块；若换机/被篡改/损坏返回 false 并清零输出。
/// Authenticate and open a PPW1 vault blob with the device UID; fails cleanly on mismatch/tamper.
bool pp_wifi_vault_open(const uint8_t *blob, size_t blob_len,
                        const uint8_t hw_uid[6],
                        pp_wifi_store_t *out_store);

/// 以 .tmp -> rename 原子方式将加密保险库保存至文件（如 /sdcard/.picopure/wifi.enc）。
/// Atomically write the encrypted vault to a file via .tmp + rename.
bool pp_wifi_vault_save_file(const char *path,
                             const pp_wifi_store_t *store,
                             const uint8_t hw_uid[6],
                             const uint8_t nonce[12]);

/// 从加密文件加载并验签解密多 Wi-Fi 凭证表。
/// Load, verify, and decrypt a multi-Wi-Fi credential store from a vault file.
bool pp_wifi_vault_load_file(const char *path,
                             const uint8_t hw_uid[6],
                             pp_wifi_store_t *out_store);

#ifdef __cplusplus
}
#endif
