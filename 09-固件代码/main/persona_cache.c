/**
 * @file persona_cache.c
 * @brief SPIFFS 人设/碎片缓存实现（05-固件方案.md 第 2.3、7 节）
 *
 * 分区表（文档 2.3）：storage, data, spiffs, 0x620000, 0x1E0000。
 * 挂载点 /spiffs。写入原子化：先写 .tmp 再 rename 覆盖，
 * 掉电最多丢本次更新，不写坏旧缓存。
 */
#include "persona_cache.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include "cJSON.h"
#include "esp_log.h"
#include "esp_spiffs.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"

static const char *TAG = "persona_cache";

#define MOUNT_POINT     "/spiffs"
#define PERSONA_PATH    MOUNT_POINT "/persona.json"
#define FRAGMENTS_PATH  MOUNT_POINT "/fragments.json"
#define MAX_FRAGMENTS   64
#define MAX_FILE_BYTES  (64 * 1024)

static bool s_mounted;
static SemaphoreHandle_t s_mutex;

bool persona_cache_is_mounted(void) { return s_mounted; }

esp_err_t persona_cache_init(void)
{
    if (s_mounted) return ESP_OK;
    if (!s_mutex) s_mutex = xSemaphoreCreateMutex();

    esp_vfs_spiffs_conf_t conf = {
        .base_path = MOUNT_POINT,
        .partition_label = "storage",
        .max_files = 5,
        /* 首次上电分区未格式化时自动格式化：本地仅缓存，
         * 权威副本在云端（文档第 7 节），格式化无数据风险。 */
        .format_if_mount_failed = true,
    };
    esp_err_t err = esp_vfs_spiffs_register(&conf);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "SPIFFS 挂载失败 %s（检查 partitions.csv storage 分区）",
                 esp_err_to_name(err));
        return err;
    }
    size_t total = 0, used = 0;
    esp_spiffs_info("storage", &total, &used);
    ESP_LOGI(TAG, "SPIFFS 已挂载：%u/%u 字节", (unsigned)used, (unsigned)total);
    s_mounted = true;
    return ESP_OK;
}

/** 原子写文件：path.tmp 写完后 rename 覆盖 path。调用方持锁。 */
static esp_err_t write_file_atomic(const char *path, const char *data)
{
    char tmp[64];
    snprintf(tmp, sizeof(tmp), "%s.tmp", path);
    FILE *f = fopen(tmp, "w");
    if (!f) return ESP_FAIL;
    size_t len = strlen(data);
    bool ok = fwrite(data, 1, len, f) == len;
    if (fclose(f) != 0) ok = false;
    if (!ok) {
        remove(tmp);
        return ESP_FAIL;
    }
    if (rename(tmp, path) != 0) {
        remove(tmp);
        return ESP_FAIL;
    }
    return ESP_OK;
}

/** 读文件到 buf。调用方持锁。 */
static esp_err_t read_file(const char *path, char *buf, size_t cap)
{
    FILE *f = fopen(path, "r");
    if (!f) return ESP_ERR_NOT_FOUND;
    size_t n = fread(buf, 1, cap - 1, f);
    bool more = fgetc(f) != EOF;   /* buf 装不下 */
    fclose(f);
    if (more) return ESP_ERR_INVALID_SIZE;
    buf[n] = '\0';
    return ESP_OK;
}

static esp_err_t save_json(const char *path, const char *json, bool want_array)
{
    if (!s_mounted || !json) return ESP_ERR_INVALID_STATE;
    if (strlen(json) > MAX_FILE_BYTES) return ESP_ERR_INVALID_SIZE;
    cJSON *parsed = cJSON_Parse(json);
    if (!parsed || (want_array && !cJSON_IsArray(parsed))) {
        ESP_LOGW(TAG, "拒绝保存非法 JSON 到 %s", path);
        cJSON_Delete(parsed);
        return ESP_ERR_INVALID_ARG;
    }
    cJSON_Delete(parsed);
    xSemaphoreTake(s_mutex, portMAX_DELAY);
    esp_err_t err = write_file_atomic(path, json);
    xSemaphoreGive(s_mutex);
    return err;
}

static esp_err_t load_json(const char *path, char *buf, size_t cap)
{
    if (!s_mounted || !buf || cap < 2) return ESP_ERR_INVALID_STATE;
    xSemaphoreTake(s_mutex, portMAX_DELAY);
    esp_err_t err = read_file(path, buf, cap);
    xSemaphoreGive(s_mutex);
    return err;
}

esp_err_t persona_cache_save_persona(const char *json)
{
    return save_json(PERSONA_PATH, json, false);
}

esp_err_t persona_cache_load_persona(char *buf, size_t cap)
{
    return load_json(PERSONA_PATH, buf, cap);
}

int persona_cache_persona_ver(void)
{
    char buf[2048];
    if (persona_cache_load_persona(buf, sizeof(buf)) != ESP_OK) return 0;
    cJSON *root = cJSON_Parse(buf);
    if (!root) return 0;
    cJSON *ver = cJSON_GetObjectItemCaseSensitive(root, "persona_ver");
    if (!ver) ver = cJSON_GetObjectItemCaseSensitive(root, "version");
    int v = (ver && cJSON_IsNumber(ver)) ? ver->valueint : 0;
    cJSON_Delete(root);
    return v;
}

esp_err_t persona_cache_save_fragments(const char *json_array)
{
    return save_json(FRAGMENTS_PATH, json_array, true);
}

esp_err_t persona_cache_load_fragments(char *buf, size_t cap)
{
    esp_err_t err = load_json(FRAGMENTS_PATH, buf, cap);
    if (err == ESP_ERR_NOT_FOUND && cap >= 3) {
        /* 无缓存时返回空数组，调用方无需特判 */
        memcpy(buf, "[]", 3);
        return ESP_OK;
    }
    return err;
}

esp_err_t persona_cache_append_fragment(const char *kind, const char *text)
{
    if (!s_mounted || !text) return ESP_ERR_INVALID_STATE;

    char *buf = malloc(MAX_FILE_BYTES);
    if (!buf) return ESP_ERR_NO_MEM;
    cJSON *arr = NULL;
    if (persona_cache_load_fragments(buf, MAX_FILE_BYTES) == ESP_OK) {
        arr = cJSON_Parse(buf);
    }
    free(buf);
    if (!arr || !cJSON_IsArray(arr)) {
        cJSON_Delete(arr);
        arr = cJSON_CreateArray();
    }

    cJSON *item = cJSON_CreateObject();
    cJSON_AddNumberToObject(item, "ts", (double)time(NULL));
    cJSON_AddStringToObject(item, "kind", kind ? kind : "fragment");
    cJSON_AddStringToObject(item, "text", text);
    cJSON_AddItemToArray(arr, item);
    while (cJSON_GetArraySize(arr) > MAX_FRAGMENTS) {
        cJSON_DeleteItemFromArray(arr, 0);   /* 超限丢最旧 */
    }

    char *out = cJSON_PrintUnformatted(arr);
    cJSON_Delete(arr);
    if (!out) return ESP_ERR_NO_MEM;
    esp_err_t err = persona_cache_save_fragments(out);
    free(out);
    if (err == ESP_OK) ESP_LOGI(TAG, "碎片已缓存：%s", text);
    return err;
}

esp_err_t persona_cache_clear_fragments(void)
{
    return persona_cache_save_fragments("[]");
}
