/**
 * @file persona_cache.h
 * @brief 人设/当天碎片本地缓存（05-固件方案.md 第 2.3、7 节）
 *
 * SPIFFS 挂载 storage 分区（partitions.csv 中 label=storage，约 1.9MB）
 * 到 /spiffs。记忆权威副本在云端，本地只是缓存：断网时用缓存的人设
 * 参数维持基本反应。文件：
 *   /spiffs/persona.json    人设参数（persona_ver/性格/称呼等，云端下发）
 *   /spiffs/fragments.json  当天碎片数组 [{"ts":..,"kind":..,"text":..}]
 * 写入走临时文件+重命名，避免掉电写坏；保存前 cJSON 校验合法性。
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief 挂载 SPIFFS（storage 分区）。首次上电未格式化时自动格式化
 *        （缓存可丢、云端为准）。失败返回错误码，调用方降级不阻塞启动。
 */
esp_err_t persona_cache_init(void);

/** @brief SPIFFS 是否已挂载。 */
bool persona_cache_is_mounted(void);

/** @brief 保存人设 JSON（整串覆盖，须为合法 JSON）。 */
esp_err_t persona_cache_save_persona(const char *json);

/**
 * @brief 读取人设 JSON 到 buf（NUL 结尾）。
 * @return ESP_OK 成功；ESP_ERR_NOT_FOUND 无缓存；ESP_ERR_INVALID_SIZE buf 太小。
 */
esp_err_t persona_cache_load_persona(char *buf, size_t cap);

/** @brief 人设版本号（persona.json 的 persona_ver/version 字段），无缓存返回 0。 */
int persona_cache_persona_ver(void);

/** @brief 保存当天碎片 JSON 数组（整串覆盖，须为合法 JSON 数组）。 */
esp_err_t persona_cache_save_fragments(const char *json_array);

/** @brief 读取当天碎片 JSON 数组到 buf。 */
esp_err_t persona_cache_load_fragments(char *buf, size_t cap);

/**
 * @brief 追加一条碎片（读-改-写，上限 64 条，超限丢最旧）。
 * @param kind fragment/catchphrase/preference（文档第 7 节）
 * @param text 碎片文本，如「开会累」「楼下新面馆」
 */
esp_err_t persona_cache_append_fragment(const char *kind, const char *text);

/** @brief 清空当天碎片（跨天/恢复出厂时调用）。 */
esp_err_t persona_cache_clear_fragments(void);

#ifdef __cplusplus
}
#endif
