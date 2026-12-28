/**
 * @file ota.c
 * @brief HTTPS OTA 实现（05-固件方案.md 第 10.2 节）
 *
 * 双分区 + 回滚（partitions.csv ota_0/ota_1 + otadata）。
 * 安全底线：只走 HTTPS（证书包校验）+ latest.json 的 sha256
 * 与下载后分区镜像哈希比对，不符则切回原分区不重启；
 * 禁止明文 HTTP OTA。原型期未开 Secure Boot V2（文档 10.2，
 * 量产前评估），sha256 只防传输损坏/串包，不防服务端被攻破。
 *
 * 【接口假设】power.h: power_battery_percent() 0~100/未知 -1。
 */
#include "ota.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "cJSON.h"
#include "esp_app_desc.h"
#include "esp_crt_bundle.h"
#include "esp_http_client.h"
#include "esp_https_ota.h"
#include "esp_log.h"
#include "esp_ota_ops.h"
#include "esp_partition.h"
#include "esp_system.h"
#include "nvs.h"

#include "power.h"

static const char *TAG = "ota";
#define NVS_NS "echo"
static volatile bool s_ota_running;

const char *ota_current_version(void)
{
    const esp_app_desc_t *desc = esp_app_get_description();
    return desc ? desc->version : "0.0.0";
}

/** 解析 "1.2.3" 形式版本号，失败返回 false。 */
static bool parse_semver(const char *s, int v[3])
{
    v[0] = v[1] = v[2] = 0;
    if (!s) return false;
    if (s[0] == 'v' || s[0] == 'V') s++;
    return sscanf(s, "%d.%d.%d", &v[0], &v[1], &v[2]) >= 1;
}

/** a 是否比 b 新。无法解析时保守返回 false（不升级）。 */
static bool version_newer(const char *a, const char *b)
{
    int va[3], vb[3];
    if (!parse_semver(a, va) || !parse_semver(b, vb)) return false;
    for (int i = 0; i < 3; i++) {
        if (va[i] != vb[i]) return va[i] > vb[i];
    }
    return false;
}

static bool nvs_read_str(const char *key, char *buf, size_t cap)
{
    nvs_handle_t h;
    if (nvs_open(NVS_NS, NVS_READONLY, &h) != ESP_OK) return false;
    size_t len = cap;
    esp_err_t err = nvs_get_str(h, key, buf, &len);
    nvs_close(h);
    return err == ESP_OK && buf[0] != '\0';
}

/**
 * latest.json 地址：NVS ota_latest_url 优先；否则由 server_url 推导
 * wss://host[:port]/v1/device -> https://host[:port]/fw/latest.json。
 */
static bool get_latest_url(char *buf, size_t cap)
{
    if (nvs_read_str("ota_latest_url", buf, cap)) return true;
    char server[256];
    if (!nvs_read_str("server_url", server, sizeof(server))) return false;
    const char *host = strstr(server, "://");
    if (!host) return false;
    host += 3;
    const char *slash = strchr(host, '/');
    size_t host_len = slash ? (size_t)(slash - host) : strlen(host);
    snprintf(buf, cap, "https://%.*s/fw/latest.json", (int)host_len, host);
    return true;
}

/** HTTPS GET 小文件（latest.json）到堆缓冲，调用方 free。 */
static char *https_get_text(const char *url)
{
    esp_http_client_config_t cfg = {
        .url = url,
        .crt_bundle_attach = esp_crt_bundle_attach,
        .timeout_ms = 15000,
    };
    esp_http_client_handle_t client = esp_http_client_init(&cfg);
    if (!client) return NULL;
    char *buf = NULL;
    if (esp_http_client_open(client, 0) != ESP_OK) goto out;
    int content_len = esp_http_client_fetch_headers(client);
    if (esp_http_client_get_status_code(client) != 200) {
        ESP_LOGW(TAG, "latest.json HTTP %d",
                 esp_http_client_get_status_code(client));
        goto out;
    }
    size_t cap = content_len > 0 && content_len < 8192 ? content_len + 1 : 8192;
    buf = malloc(cap);
    if (!buf) goto out;
    int total = 0, n;
    while (total < (int)cap - 1 &&
           (n = esp_http_client_read(client, buf + total,
                                     cap - 1 - total)) > 0) {
        total += n;
    }
    buf[total] = '\0';
    if (total == 0) { free(buf); buf = NULL; }
out:
    esp_http_client_close(client);
    esp_http_client_cleanup(client);
    return buf;
}

bool ota_is_configured(void)
{
    char url[320];
    return nvs_read_str("ota_latest_url", url, sizeof(url));
}

esp_err_t ota_check_and_update(ota_progress_cb_t progress_cb)
{
    if (s_ota_running) return ESP_ERR_INVALID_STATE;

    /* 电量门槛（文档 10.2：>40% 或充电中；power 层无充电信号，
     * 电量未知时拒绝，避免升级中途掉电变砖——双分区虽可回滚，
     * 但 otadata 写入瞬间掉电仍有风险）。 */
    int batt = power_battery_percent();
    if (batt <= 40) {
        ESP_LOGW(TAG, "OTA 拒绝：电量 %d%%（需 >40%%）", batt);
        return ESP_ERR_INVALID_STATE;
    }

    char latest_url[320];
    if (!get_latest_url(latest_url, sizeof(latest_url))) {
        ESP_LOGW(TAG, "无 OTA 地址（NVS ota_latest_url/server_url 均缺）");
        return ESP_ERR_NOT_FOUND;
    }
    ESP_LOGI(TAG, "检查更新：%s（当前 %s）", latest_url, ota_current_version());
    if (progress_cb) progress_cb(0, "检查更新");

    char *json_txt = https_get_text(latest_url);
    if (!json_txt) return ESP_FAIL;
    cJSON *root = cJSON_Parse(json_txt);
    free(json_txt);
    if (!root) return ESP_FAIL;

    cJSON *jver = cJSON_GetObjectItemCaseSensitive(root, "version");
    cJSON *jurl = cJSON_GetObjectItemCaseSensitive(root, "url");
    cJSON *jsha = cJSON_GetObjectItemCaseSensitive(root, "sha256");
    char version[32] = {0}, fw_url[320] = {0}, sha_hex[65] = {0};
    if (cJSON_IsString(jver)) strncpy(version, jver->valuestring, sizeof(version) - 1);
    if (cJSON_IsString(jurl)) strncpy(fw_url, jurl->valuestring, sizeof(fw_url) - 1);
    if (cJSON_IsString(jsha)) strncpy(sha_hex, jsha->valuestring, sizeof(sha_hex) - 1);
    cJSON_Delete(root);

    if (!version[0] || !fw_url[0]) {
        ESP_LOGW(TAG, "latest.json 缺 version/url");
        return ESP_FAIL;
    }
    if (strncmp(fw_url, "https://", 8) != 0) {
        ESP_LOGE(TAG, "拒绝明文 HTTP OTA：%s", fw_url);
        return ESP_ERR_INVALID_ARG;
    }
    if (!version_newer(version, ota_current_version())) {
        ESP_LOGI(TAG, "已是最新版（云端 %s）", version);
        return ESP_ERR_NOT_FOUND;
    }
    ESP_LOGI(TAG, "发现新版本 %s，开始下载", version);

    s_ota_running = true;
    esp_http_client_config_t http_cfg = {
        .url = fw_url,
        .crt_bundle_attach = esp_crt_bundle_attach,
        .timeout_ms = 30000,
        .keep_alive_enable = true,
    };
    esp_https_ota_config_t ota_cfg = {
        .http_config = &http_cfg,
        .partial_http_download = true,
        .max_http_request_size = 4096,
    };
    esp_https_ota_handle_t handle = NULL;
    esp_err_t err = esp_https_ota_begin(&ota_cfg, &handle);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "esp_https_ota_begin 失败 %s", esp_err_to_name(err));
        s_ota_running = false;
        return err;
    }

    int last_percent = -1;
    while (1) {
        err = esp_https_ota_perform(handle);
        if (err != ESP_ERR_HTTPS_OTA_IN_PROGRESS) break;
        int size = esp_https_ota_get_image_size(handle);
        int read = esp_https_ota_get_image_len_read(handle);
        int percent = size > 0 ? (int)((int64_t)read * 100 / size) : 0;
        if (progress_cb && percent != last_percent) {
            last_percent = percent;
            progress_cb(percent, "下载中");
        }
    }
    if (!esp_https_ota_is_complete_data_received(handle)) {
        ESP_LOGE(TAG, "OTA 数据不完整，中止");
        esp_https_ota_abort(handle);
        s_ota_running = false;
        return ESP_FAIL;
    }
    /* finish 校验镜像并切换启动分区；此后失败需手动切回 */
    const esp_partition_t *running = esp_ota_get_running_partition();
    err = esp_https_ota_finish(handle);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "esp_https_ota_finish 失败 %s", esp_err_to_name(err));
        s_ota_running = false;
        return err;
    }

    /* sha256 校验：latest.json 提供时与新分区镜像哈希比对 */
    if (strlen(sha_hex) == 64) {
        const esp_partition_t *next = esp_ota_get_next_update_partition(NULL);
        uint8_t digest[32];
        if (next && esp_partition_get_sha256(next, digest) == ESP_OK) {
            char actual[65];
            for (int i = 0; i < 32; i++) {
                snprintf(actual + i * 2, 3, "%02x", digest[i]);
            }
            if (strcasecmp(actual, sha_hex) != 0) {
                ESP_LOGE(TAG, "sha256 不符，切回原分区不升级");
                esp_ota_set_boot_partition(running);
                s_ota_running = false;
                return ESP_ERR_INVALID_CRC;
            }
            ESP_LOGI(TAG, "sha256 校验通过");
        }
    }
    if (progress_cb) progress_cb(100, "完成，即将重启");
    ESP_LOGI(TAG, "OTA 完成，重启进新固件 %s（首次启动待自检确认）", version);
    esp_restart();
    return ESP_OK;   /* 不会执行到 */
}

esp_err_t ota_self_test_and_confirm(bool critical_ok)
{
    const esp_partition_t *running = esp_ota_get_running_partition();
    esp_ota_img_states_t state;
    if (esp_ota_get_state_partition(running, &state) != ESP_OK) {
        return ESP_OK;   /* 非 OTA 启动（如串口烧录），无需确认 */
    }
    if (state != ESP_OTA_IMG_PENDING_VERIFY) return ESP_OK;

    if (critical_ok) {
        ESP_LOGI(TAG, "新固件自检通过，确认有效（取消回滚）");
        return esp_ota_mark_app_valid_cancel_rollback();
    }
    ESP_LOGE(TAG, "新固件自检失败，回滚到上一版本");
    esp_ota_mark_app_invalid_rollback_and_reboot();   /* 不返回 */
    return ESP_FAIL;
}
