/**
 * @file main.c
 * @brief app_main：启动顺序与事件桥接（05-固件方案.md 第 3 节）
 *
 * 启动顺序：NVS → 电源/电池采样 → 屏幕点亮启动脸 → I2C/IMU/触摸 →
 * I2S 音频（先静音功放）→ 舵机/耳朵回中位 → 灯 → 人设缓存 →
 * 状态机 → WiFi（有凭据连 STA，无凭据进配网）→ 云端连接 → 待机。
 * 任何一步失败不阻塞启动：屏幕失败靠状态 LED 闪码报错，
 * IMU/触摸失败降级纯语音，WiFi 失败进配网或离线待机。
 *
 * 本文件只做「驱动事件 -> app_event」「云端事件 -> app_event」的
 * 桥接，不直接改状态/表情（状态机是唯一状态源，文档第 3、5 节）。
 *
 * 【驱动层接口假设】（头文件由驱动层提供，详见 app_state.h 头注释）
 *  - 各 init 返回 esp_err_t；audio_dir_set(AUDIO_DIR_OFF) 同时静音功放
 *  - 回调均带 ctx 参数：audio_event_cb_t(ev,ctx) /
 *    audio_pcm_cb_t(pcm,samples,ctx) 经 audio_set_pcm_cb 注册 /
 *    imu_event_cb_t(ev,sample,ctx) / touch_event_cb_t(ev,duration_ms,ctx) /
 *    power_event_cb_t(ev,percent,mv,ctx)，事件 POWER_EV_LOW_BATTERY/
 *    CRITICAL_BATTERY/BATTERY_OK（已与驱动层头文件对齐）
 *  - ears_init() 不自动动作，main 调 ears_do(EAR_ACTION_CENTER) 回中位
 */
#include <string.h>
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "nvs_flash.h"

#include "app_state.h"
#include "audio.h"
#include "cloud_ws.h"
#include "ears.h"
#include "face.h"
#include "imu.h"
#include "leds.h"
#include "ota.h"
#include "persona_cache.h"
#include "power.h"
#include "provision.h"
#include "touch.h"

static const char *TAG = "main";

/* 关键模块自检结果（OTA 新固件确认用，文档 10.2） */
static bool s_critical_ok;
static bool s_ota_confirm_done;

/* ================= 驱动事件 -> app_event ================= */

static void on_audio_event(audio_event_t ev, void *ctx)
{
    (void)ctx;
    switch (ev) {
    case AUDIO_EV_VAD_START: app_state_post(EV_VAD_START, 0); break;
    case AUDIO_EV_VAD_END:   app_state_post(EV_VAD_END, 0); break;
    case AUDIO_EV_PLAY_DONE: app_state_post(EV_PLAY_DONE, 0); break;
    case AUDIO_EV_MIC_MUTED: app_state_post(EV_MIC_MUTED, 0); break;
    default: break;
    }
}

static void on_mic_pcm(const int16_t *mono, size_t samples, void *ctx)
{
    (void)ctx;
    app_state_on_mic_pcm(mono, samples);
}

static void on_imu_event(imu_event_t ev, const imu_sample_t *sample, void *ctx)
{
    (void)sample; (void)ctx;
    switch (ev) {
    case IMU_EV_SHAKE:      app_state_post(EV_SHAKE, 0); break;
    case IMU_EV_PICKUP:     app_state_post(EV_PICKUP, 0); break;
    case IMU_EV_TILT_LEFT:  app_state_post(EV_TILT, -1); break;
    case IMU_EV_TILT_RIGHT: app_state_post(EV_TILT, 1); break;
    case IMU_EV_KNOCK:      app_state_post(EV_KNOCK, 0); break;
    default: break;
    }
}

static void on_touch_event(touch_event_t ev, uint32_t duration_ms, void *ctx)
{
    (void)duration_ms; (void)ctx;
    switch (ev) {
    case TOUCH_EV_SHORT:     app_state_post(EV_TOUCH_SHORT, 0); break;
    case TOUCH_EV_LONG:      app_state_post(EV_TOUCH_LONG, 0); break;
    case TOUCH_EV_TRIPLE:    app_state_post(EV_TOUCH_TRIPLE, 0); break;
    case TOUCH_EV_PROVISION: app_state_post(EV_PROVISION_START, 0); break;
    case TOUCH_EV_FACTORY:   app_state_post(EV_FACTORY_RESET, 0); break;
    default: break;
    }
}

static void on_power_event(power_event_t ev, int percent, int mv, void *ctx)
{
    (void)mv; (void)ctx;
    switch (ev) {
    case POWER_EV_LOW_BATTERY:
    case POWER_EV_CRITICAL_BATTERY:
        app_state_post(EV_BATTERY_LOW, percent);
        break;
    case POWER_EV_BATTERY_OK:
        app_state_post(EV_BATTERY_OK, percent);
        break;
    default: break;
    }
}

/* ================= 云端事件 -> app_event ================= */

static void on_cloud_event(const cloud_event_t *cev)
{
    app_event_t ev;
    memset(&ev, 0, sizeof(ev));
    ev.emotion = cev->emotion;
    ev.ear_action = cev->ear_action;
    ev.led = cev->led;
    ev.has_led_color = cev->has_led_color;
    ev.led_r = cev->led_r;
    ev.led_g = cev->led_g;
    ev.led_b = cev->led_b;
    ev.expect_reply = cev->expect_reply;
    strncpy(ev.text, cev->text, sizeof(ev.text) - 1);
    strncpy(ev.code, cev->code, sizeof(ev.code) - 1);

    switch (cev->type) {
    case CLOUD_EV_CONNECTED:
        app_state_post(EV_CLOUD_CONNECTED, 0);
        /* 新固件自检确认：关键模块正常 + 云端连通才 mark valid */
        if (!s_ota_confirm_done) {
            s_ota_confirm_done = true;
            ota_self_test_and_confirm(s_critical_ok);
        }
        break;
    case CLOUD_EV_DISCONNECTED:
        app_state_post(EV_CLOUD_DISCONNECTED, 0);
        break;
    case CLOUD_EV_REPLY_META:
        ev.type = EV_REPLY_META;
        app_state_post_event(&ev);
        break;
    case CLOUD_EV_ASR_PARTIAL:
        ev.type = EV_ASR_PARTIAL;
        app_state_post_event(&ev);
        break;
    case CLOUD_EV_AUDIO_START:
        app_state_post(EV_CLOUD_AUDIO_START, 0);
        break;
    case CLOUD_EV_REPLY_END:
        app_state_post(EV_CLOUD_AUDIO_END, 0);
        break;
    case CLOUD_EV_PUSH:
        if (!strcmp(cev->code, "ota_check")) {
            /* 云端触发 OTA 检查（状态机再验 IDLE/电量并起下载任务） */
            app_state_post(EV_OTA_START, 0);
        } else {
            ev.type = EV_PUSH;
            app_state_post_event(&ev);
        }
        break;
    case CLOUD_EV_ERROR:
        ev.type = EV_CLOUD_ERROR;
        ev.param = cev->retry ? 1 : 0;
        app_state_post_event(&ev);
        break;
    }
}

/** 状态 LED 闪码报错（屏幕失败时靠它，文档第 3 节）：闪 n 次。 */
/**
 * OTA 周期检查：开机约 90s 后首次、之后每 24h，仅 NVS 显式配了
 * ota_latest_url 才投递 EV_OTA_START(param=1，失败静默)；非 IDLE 时
 * 10 分钟后重试。未配 OTA 地址的设备完全不触发（不做假功能）。
 */
static void ota_periodic_task(void *arg)
{
    (void)arg;
    vTaskDelay(pdMS_TO_TICKS(90000));
    while (1) {
        if (!ota_is_configured()) {
            vTaskDelay(pdMS_TO_TICKS(24 * 3600 * 1000));
            continue;
        }
        if (app_state_get() != APP_STATE_IDLE) {
            vTaskDelay(pdMS_TO_TICKS(10 * 60 * 1000));
            continue;
        }
        ESP_LOGI(TAG, "OTA 周期检查触发");
        app_state_post(EV_OTA_START, 1);
        vTaskDelay(pdMS_TO_TICKS(24 * 3600 * 1000));
    }
}

/**
 * 新固件自检确认兜底：云端连通时立即确认（on_cloud_event）；若 60s 内
 * 云端没连上（断网/云端宕机），只凭本地关键模块自检结果确认，
 * 避免好固件因云端问题在下次重启被回滚（评审 P1-1）。
 */
static void ota_confirm_task(void *arg)
{
    (void)arg;
    vTaskDelay(pdMS_TO_TICKS(60000));
    if (!s_ota_confirm_done) {
        s_ota_confirm_done = true;
        ESP_LOGI(TAG, "OTA 确认兜底：本地自检 critical_ok=%d", s_critical_ok);
        ota_self_test_and_confirm(s_critical_ok);
    }
    vTaskDelete(NULL);
}

static void status_led_blink_code(int n)
{
    for (int i = 0; i < n; i++) {
        power_status_led(true);
        vTaskDelay(pdMS_TO_TICKS(200));
        power_status_led(false);
        vTaskDelay(pdMS_TO_TICKS(200));
    }
}

void app_main(void)
{
    ESP_LOGI(TAG, "回声小怪兽启动，固件版本 %s", ota_current_version());
    bool face_ok = false, audio_ok = false, power_ok = false;

    /* 1. NVS（凭据/配置/记忆缓存索引） */
    esp_err_t err = nvs_flash_init();
    if (err == ESP_ERR_NVS_NO_FREE_PAGES ||
        err == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_LOGW(TAG, "NVS 需擦除重建：%s", esp_err_to_name(err));
        nvs_flash_erase();
        err = nvs_flash_init();
    }
    if (err != ESP_OK) ESP_LOGE(TAG, "NVS 初始化失败 %s，继续降级启动",
                                esp_err_to_name(err));

    /* 2. 电源/电池采样 */
    power_ok = (power_init() == ESP_OK);
    if (!power_ok) ESP_LOGW(TAG, "power 初始化失败，电量未知降级");
    power_register_cb(on_power_event);
    ESP_LOGI(TAG, "电池电量 %d%%", power_battery_percent());

    /* 3. 屏幕点亮启动脸（冷启动 3s 内点亮，文档第 13 节） */
    face_ok = (face_init() == ESP_OK);
    if (face_ok) {
        face_set_backlight(80);
        face_set_emotion(FACE_HAPPY);   /* 启动脸 */
    } else {
        ESP_LOGE(TAG, "屏幕初始化失败，状态 LED 闪码 3 次");
        status_led_blink_code(3);
    }

    /* 4. IMU / 触摸（失败降级纯语音，不阻塞） */
    if (imu_init() == ESP_OK) {
        imu_register_cb(on_imu_event);
    } else {
        ESP_LOGW(TAG, "IMU 初始化失败，降级为无体感");
    }
    if (touch_init() == ESP_OK) {
        touch_register_cb(on_touch_event);
    } else {
        ESP_LOGW(TAG, "触摸初始化失败，降级为无摸头");
    }

    /* 5. 音频（先静音功放防爆音，文档第 3、4.1 节） */
    audio_ok = (audio_init() == ESP_OK);
    if (audio_ok) {
        audio_dir_set(AUDIO_DIR_OFF);
        audio_set_volume(0.7f);         /* 默认音量（文档 4.1 限幅） */
        audio_register_cb(on_audio_event);
        audio_set_pcm_cb(on_mic_pcm, NULL);
    } else {
        ESP_LOGE(TAG, "音频初始化失败，语音链路不可用");
        status_led_blink_code(5);
    }

    /* 6. 耳朵回中位（短暂使能动作后驱动自动关电源）+ 氛围灯 */
    if (ears_init() == ESP_OK) {
        ears_do(EAR_ACTION_CENTER);
    } else {
        ESP_LOGW(TAG, "耳朵初始化失败，降级无耳动");
    }
    if (leds_init() != ESP_OK) ESP_LOGW(TAG, "氛围灯初始化失败");
    leds_set_effect(LEDS_EFFECT_BREATHE);

    /* 7. 人设/碎片缓存（失败不阻塞，云端为准） */
    if (persona_cache_init() == ESP_OK) {
        cloud_ws_set_persona_ver(persona_cache_persona_ver());
    } else {
        ESP_LOGW(TAG, "人设缓存不可用，persona_ver 按 0 上报");
    }

    s_critical_ok = face_ok && audio_ok && power_ok;

    /* 8. 状态机（进入 IDLE，集中切换表情/灯/音频方向） */
    cloud_ws_register_cb(on_cloud_event);
    err = app_state_init();
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "状态机初始化失败 %s", esp_err_to_name(err));
        status_led_blink_code(7);
        return;   /* 无状态机无法运行，停在此处等看门狗/人工排查 */
    }

    /* 9. WiFi：有凭据连 STA，无凭据进配网（文档第 3、10.1 节） */
    if (provision_has_credentials()) {
        err = wifi_connect_sta(15000);
        if (err != ESP_OK) {
            /* 连不上不阻塞：后台退避重连，本地 REACT 可用；
             * 用户长摸 5s 可重新配网。 */
            ESP_LOGW(TAG, "WiFi 首连失败 %s，后台重连/离线待机",
                     esp_err_to_name(err));
            if (face_ok) face_set_emotion(FACE_SLEEPY);
        }
        /* 10. 云端连接（管理任务内等 WiFi 就绪+退避重连） */
        cloud_ws_start();
    } else {
        ESP_LOGI(TAG, "无 WiFi 凭据，进入配网");
        app_state_post(EV_PROVISION_START, 0);
    }

    /* OTA 触发：云端 push kind=ota_check，或周期检查任务（仅 NVS 配了
     * ota_latest_url 时）；状态机验 IDLE/电量后起下载任务，180s 无
     * 进度超时退出。确认兜底任务防好固件被云端宕机拖到回滚。 */
    xTaskCreatePinnedToCore(ota_periodic_task, "ota_periodic", 4096,
                            NULL, 3, NULL, 0);
    xTaskCreatePinnedToCore(ota_confirm_task, "ota_confirm", 4096,
                            NULL, 3, NULL, 0);
    ESP_LOGI(TAG, "启动完成，进入待机（critical_ok=%d）", s_critical_ok);
}
