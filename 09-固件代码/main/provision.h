/**
 * @file provision.h
 * @brief 配网与 STA 连接（05-固件方案.md 第 10.1 节）
 *
 * 无凭据或长摸头 5s 进配网：SoftAP `EchoMonster-XXXX`（MAC 后四位），
 * IP 192.168.4.1，captive portal（DNS 劫持 + HTTP 重定向）弹配网页，
 * 页面列扫描到的 WiFi、输入密码与云端 device_token（可选 server_url），
 * 存 NVS 后重启连 STA。长摸 10s 恢复出厂清 NVS。
 *
 * NVS 命名空间 "echo" 键：wifi_ssid / wifi_pass / device_token /
 * server_url / device_id（与 cloud_ws.c 共用同一命名空间）。
 */
#pragma once

#include <stdbool.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

/** @brief NVS 中是否已有 WiFi 凭据（wifi_ssid 非空）。 */
bool provision_has_credentials(void);

/**
 * @brief 进入配网：开 SoftAP + HTTP 配网页 + DNS 劫持任务。
 *        重复调用安全（已启动则直接返回）。保存成功后自动重启。
 */
esp_err_t provision_start(void);

/** @brief 恢复出厂：清 NVS "echo" 命名空间并重启（不返回）。 */
void provision_factory_reset(void);

/** WiFi 连接状态回调：true=已拿到 IP，false=断开。 */
typedef void (*wifi_status_cb_t)(bool connected);

/** 注册 WiFi 状态回调（wifi_connect_sta 前调用）。 */
void provision_register_wifi_cb(wifi_status_cb_t cb);

/**
 * @brief STA 连接：读 NVS 凭据连接 WiFi，等待拿到 IP。
 * @param timeout_ms 等待 IP 超时；超时返回 ESP_ERR_TIMEOUT，
 *                   后台仍按退避自动重连（1/2/5/10/30s）。
 *        无凭据返回 ESP_ERR_NOT_FOUND，调用方应转配网/离线待机。
 */
esp_err_t wifi_connect_sta(int timeout_ms);

/** @brief STA 当前是否已连接并拿到 IP（cloud_ws 重连判断用）。 */
bool wifi_is_connected(void);

#ifdef __cplusplus
}
#endif
