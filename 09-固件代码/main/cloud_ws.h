/**
 * @file cloud_ws.h
 * @brief 云端 WebSocket 流式音频链路（05-固件方案.md 第 6 节）
 *
 * 传输：wss，文本帧 = JSON 控制消息，二进制帧 = PCM
 * （16kHz/16bit/单声道小端；上行 20ms/640 字节一帧，
 *   下行服务端 40~100ms 切分，设备端 300ms 抖动缓冲起播）。
 * 鉴权：HTTP 头 Authorization: Bearer <device_token> + X-Device-Id。
 * 心跳 ping 20s；断线指数退避重连 1/2/5/10/30s 封顶。
 *
 * 配置从 NVS 命名空间 "echo" 读取（配网时写入，禁止硬编码 token）：
 *   server_url   如 wss://example.com/v1/device
 *   device_token 设备令牌
 *   device_id    可选；缺省用 MAC 后 6 位十六进制（文档 6.1）
 *
 * 【驱动层接口假设】audio.h: audio_play_pcm(const int16_t*, size_t)
 * 非阻塞入队播放；face.h: face_set_mouth(float 0~1) 驱动口型；
 * power.h: power_battery_percent() 返回 0~100，未知返回 -1。
 * 解析结果（reply_meta/asr_partial/reply_end/push/error/连接状态）
 * 通过注册回调通知上层（main 转发为 app_event 给状态机）。
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "esp_err.h"
#include "face.h"  /* face_emotion_t */
#include "ears.h"  /* ear_action_t   */
#include "leds.h"  /* led_effect_t   */

#ifdef __cplusplus
extern "C" {
#endif

/** 云端事件类型（回调通知上层） */
typedef enum {
    CLOUD_EV_CONNECTED = 0, /**< 已连接且 hello 已发送 */
    CLOUD_EV_DISCONNECTED,  /**< 断开（重连由本模块退避处理） */
    CLOUD_EV_REPLY_META,    /**< reply_meta：情绪/耳朵/灯/expect_reply/text */
    CLOUD_EV_ASR_PARTIAL,   /**< asr_partial：text 为中间识别结果 */
    CLOUD_EV_AUDIO_START,   /**< 本轮首包下行 PCM 到达 */
    CLOUD_EV_REPLY_END,     /**< reply_end：本轮回复结束 */
    CLOUD_EV_PUSH,          /**< push：code=kind，text/emotion 有效 */
    CLOUD_EV_ERROR,         /**< error：code/message(text)/retry(param) */
} cloud_event_type_t;

typedef struct {
    cloud_event_type_t type;
    face_emotion_t emotion;  /**< 未知情绪已容错为 FACE_NEUTRAL */
    ear_action_t ear_action; /**< 未知动作已容错为 EAR_NONE */
    led_effect_t led;        /**< 未知灯效已容错为 LEDS_EFFECT_BREATHE */
    bool has_led_color;      /**< led 字段为 #RRGGBB 时为 true */
    uint8_t led_r, led_g, led_b;
    bool expect_reply;       /**< 说完是否直接回 LISTEN 连续对话 */
    bool retry;              /**< error 是否可重试 */
    char text[128];          /**< 回复/推送/ASR 文本或错误 message */
    char code[32];           /**< error code 或 push kind */
    char utt_id[40];         /**< 本轮对话 id（若有） */
} cloud_event_t;

/** 回调在 WebSocket 任务上下文执行：只应投递事件，禁止阻塞。 */
typedef void (*cloud_event_cb_t)(const cloud_event_t *ev);

/** 注册云端事件回调（cloud_ws_start 前调用）。 */
void cloud_ws_register_cb(cloud_event_cb_t cb);

/**
 * @brief 启动云端连接管理任务：读 NVS 配置、连接、心跳、退避重连。
 *        WiFi 未就绪时任务内等待（查询 provision 的 wifi_is_connected），
 *        故可在 WiFi 连接前调用。无 server_url/token 时只打日志不连接，
 *        本地 REACT 不受影响（离线降级，文档第 3 节）。
 */
esp_err_t cloud_ws_start(void);

/** @brief 停止连接与重连（配网/OTA 前可调用）。 */
void cloud_ws_stop(void);

/** @brief 当前是否已连接。 */
bool cloud_ws_is_connected(void);

/**
 * @brief 一轮对话开始（唤醒后、发音频前）：生成 utt_id 并发送
 *        {"type":"utterance_start","utt_id":...,"trigger":...}
 * @param trigger touch/touch_long/knock/expect_reply/bedtime 等
 */
esp_err_t cloud_ws_send_utterance_start(const char *trigger);

/** @brief 一轮对话结束（VAD 断句后），duration_ms 为本轮录音时长。 */
esp_err_t cloud_ws_send_utterance_end(uint32_t duration_ms);

/**
 * @brief 上行一帧 PCM：samples 应为 320（20ms/640 字节）；
 *        非 320 时内部拼帧/拆帧，保证每帧恰好 640 字节。
 *        未连接时丢弃并返回 ESP_ERR_INVALID_STATE。
 */
esp_err_t cloud_ws_send_pcm(const int16_t *mono, size_t samples);

/**
 * @brief 本地事件异步上报：{"type":"event","event":name,"ts":...}
 *        name 如 shake/touch_long/knock/pickup/tilt_left/battery_low。
 * @param battery >=0 时附带 "battery" 字段（battery_low 用），否则传 -1。
 */
esp_err_t cloud_ws_send_event(const char *name, int battery);

/** @brief 设置 hello 中上报的 persona_ver（persona_cache 读出后注入）。 */
void cloud_ws_set_persona_ver(int ver);

#ifdef __cplusplus
}
#endif
