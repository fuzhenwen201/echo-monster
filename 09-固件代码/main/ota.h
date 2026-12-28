/**
 * @file ota.h
 * @brief HTTPS OTA（05-固件方案.md 第 10.2 节）
 *
 * 流程：拉 latest.json（version/url/sha256）→ 版本高于当前才升级 →
 * esp_https_ota 下载写备用分区（进度回调）→ sha256 校验 →
 * 重启进新固件 → 首次启动自检通过后 esp_ota_mark_app_valid 确认，
 * 失败 esp_ota_mark_app_invalid_rollback_and_reboot 回滚。
 *
 * 触发路径（2026-12-27 评审 P1-1 修复，旧版无调用方、进 OTA 状态卡死）：
 *  1. 云端 push {"type":"push","kind":"ota_check"}（main/app_state 转发）；
 *  2. main 周期检查：开机约 90s 后首次、之后每 24h，仅当 NVS 显式配了
 *     ota_latest_url 才投递（未配则完全不打扰，不拿推导地址乱试）。
 * 状态机保证只在 IDLE 且电量 >40% 时进入 OTA 状态并在独立任务里调用
 * ota_check_and_update()；OTA 状态 180s 无进度超时退出，不再卡死。
 * 边界：下载任务阻塞在 HTTPS 时状态超时只能退出状态、杀不掉任务，
 * 其内部 HTTP 超时返回后投递的失败事件会被忽略，成功则照常重启。
 *
 * latest.json 地址：NVS "echo"/ota_latest_url 优先；缺省由
 * server_url 推导（wss://host/... -> https://host/fw/latest.json）。
 * 禁止明文 HTTP OTA：url 必须 https。
 */
#pragma once

#include <stdbool.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

/** OTA 进度回调：percent 0~100，stage 为阶段说明（下载/校验/完成）。 */
typedef void (*ota_progress_cb_t)(int percent, const char *stage);

/**
 * @brief 检查并执行 OTA（阻塞调用，应在独立任务中跑，勿在状态机任务里）。
 * @return ESP_OK 已升级并即将重启（实际不返回）；
 *         ESP_ERR_NOT_FOUND 已是最新版；
 *         其他错误码为失败原因（已回滚/未切换分区，可安全继续运行）。
 */
esp_err_t ota_check_and_update(ota_progress_cb_t progress_cb);

/**
 * @brief 新固件首次启动自检确认：若当前分区处于 PENDING_VERIFY，
 *        critical_ok=true 时 mark_app_valid 取消回滚，
 *        false 时 mark_app_invalid 并回滚重启（不返回）。
 *        main 在关键模块初始化 + 云端连接成功后调用（文档 10.2）。
 * @return ESP_OK 无需确认或已确认；ESP_FAIL 已触发回滚。
 */
esp_err_t ota_self_test_and_confirm(bool critical_ok);

/** @brief NVS 是否显式配置了 ota_latest_url（周期检查的开关）。 */
bool ota_is_configured(void);

/** @brief 当前固件版本（esp_app_desc version）。 */
const char *ota_current_version(void);

#ifdef __cplusplus
}
#endif
