/**
 * @file app_state.h
 * @brief 回声小怪兽全局状态机（05-固件方案.md 第 5 节）
 *
 * 全局状态只有一份，由 app_state 任务独占修改；其他模块只发事件
 * （app_state_post_event），禁止直接改状态或私自切换表情/灯/耳朵，
 * 所有进入动作集中在 app_state.c 的 enter_state()（文档第 12 节）。
 *
 * 【驱动层接口假设】以下头文件由驱动层（并行编写）提供，本文件按约定调用：
 *  - board.h : 引脚宏 PIN_*（文档第 1 节）
 *  - face.h  : face_init(), face_set_emotion(face_emotion_t),
 *              face_set_mouth(float), face_set_backlight(int percent)
 *              枚举 FACE_NEUTRAL/HAPPY/EXCITED/COMFORT/SAD/SURPRISED/
 *                   SLEEPY/DIZZY/LOVE/THINKING/FOCUS
 *  - audio.h : audio_init(), audio_dir_set(AUDIO_DIR_RX/TX/OFF),
 *              audio_play_pcm(const int16_t*, size_t), audio_set_volume(float),
 *              audio_register_cb(cb) 事件 AUDIO_EV_VAD_START/VAD_END/
 *              PLAY_DONE/MIC_MUTED；采集 PCM 经 audio_pcm_cb 回调
 *              (const int16_t* mono, size_t samples)，20ms/320 样本
 *  - imu.h   : imu_init(), imu_register_cb, 事件 IMU_EV_SHAKE/PICKUP/
 *              TILT_LEFT/TILT_RIGHT/KNOCK, imu_set_mask_ms(int)
 *  - touch.h : touch_init(), touch_register_cb, 事件 TOUCH_EV_SHORT/LONG/
 *              PROVISION(5s)/FACTORY(10s)/TRIPLE
 *  - leds.h  : leds_init(), leds_set_effect(led_effect_t) 枚举 LEDS_EFFECT_OFF/
 *              BREATHE/FLOW/BLINK/WARM/COOL/RAINBOW, leds_set_color(r,g,b)
 *  - ears.h  : ears_init(), ears_do(ear_action_t) 枚举 EAR_NONE/PERK/
 *              DROOP_SLOW/WIGGLE/FLAP_HAPPY/TILT_LEFT/TILT_RIGHT/SLEEP_FOLD,
 *              ears_is_moving()
 *  - power.h : power_init(), power_battery_percent(), power_register_cb
 *              低电量事件, power_set_keepalive(int 0关/1待机/2睡眠),
 *              power_status_led(bool)
 * 约定各驱动 init/动作函数返回 esp_err_t；若驱动层实际为 void，
 * 只需删去本层对返回值的判断，不影响逻辑。
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "esp_err.h"
#include "face.h"   /* face_emotion_t */
#include "ears.h"   /* ear_action_t   */
#include "leds.h"   /* led_effect_t   */

#ifdef __cplusplus
extern "C" {
#endif

/** 全局状态（文档第 5 节 + 特殊状态 PROVISION/OTA/LOWBAT） */
typedef enum {
    APP_STATE_IDLE = 0,  /**< 待机：平静表情、慢呼吸灯 */
    APP_STATE_LISTEN,    /**< 聆听：专注大眼、流水灯、上行 PCM */
    APP_STATE_THINK,     /**< 思考：等云端首包 */
    APP_STATE_SPEAK,     /**< 说话：按情绪动画、停采麦克风 */
    APP_STATE_REACT,     /**< 即时反应：本地动画 1~2s 后回原状态 */
    APP_STATE_SLEEP,     /**< 睡觉：背光微光、灯灭、舵机断电（靠常开负载防 IP5306 休眠） */
    APP_STATE_PROVISION, /**< 配网：SoftAP + 网页 */
    APP_STATE_OTA,       /**< OTA 升级中：禁止打断 */
    APP_STATE_LOWBAT,    /**< 低电量提示 */
    APP_STATE_MAX
} app_state_t;

/**
 * 事件类型。前半段为文档第 5 节所列全部事件，后半段为实现
 * 超时/连续对话/特殊状态所需的内部事件。
 */
typedef enum {
    EV_NONE = 0,
    /* ---- 文档第 5 节所列 ---- */
    EV_TOUCH_SHORT,        /**< 短摸 <600ms */
    EV_TOUCH_LONG,         /**< 长摸 >=1.2s */
    EV_SHAKE,              /**< 摇晃 */
    EV_PICKUP,             /**< 拿起/放下 */
    EV_TILT,               /**< 倾斜，param: -1 左 / +1 右 */
    EV_KNOCK,              /**< 敲击桌面 */
    EV_VAD_START,          /**< 本地 VAD 判定开始说话 */
    EV_VAD_END,            /**< VAD 静音 700ms 断句 */
    EV_CLOUD_AUDIO_START,  /**< 云端首包下行 PCM */
    EV_CLOUD_AUDIO_END,    /**< 云端 reply_end */
    EV_CLOUD_ERROR,        /**< 云端 error，param: retry?1:0 */
    EV_BATTERY_LOW,        /**< 低电量，param: 电量百分比 */
    EV_PROVISION_DONE,     /**< 配网完成（通常随后重启） */
    EV_OTA_START,          /**< 请求 OTA：param=0 云端 push，param=1 周期检查 */
    /* ---- 内部/扩展事件 ---- */
    EV_TOUCH_TRIPLE,       /**< 连摸 3 次 */
    EV_PROVISION_START,    /**< 长摸 5s / 无凭据进配网 */
    EV_FACTORY_RESET,      /**< 长摸 10s 恢复出厂 */
    EV_REPLY_META,         /**< 云端 reply_meta（带情绪/耳朵/灯负载） */
    EV_ASR_PARTIAL,        /**< 云端 asr_partial（text 负载） */
    EV_PUSH,               /**< 云端主动推送（text/emotion 负载） */
    EV_PLAY_DONE,          /**< 播放队列播完（audio AUDIO_EV_PLAY_DONE） */
    EV_MIC_MUTED,          /**< 物理静音开关关麦（长时间全零） */
    EV_CLOUD_CONNECTED,    /**< WebSocket 已连接 */
    EV_CLOUD_DISCONNECTED, /**< WebSocket 断开（本地 REACT 仍可用） */
    EV_BATTERY_OK,         /**< 电量恢复（充电中） */
    EV_OTA_PROGRESS,       /**< OTA 进度，param: 0~100 */
    EV_OTA_DONE,           /**< OTA 成功（通常随后重启） */
    EV_OTA_FAIL,           /**< OTA 失败 */
    EV_TIMEOUT,            /**< 状态超时，param: 定时器代次（防过期） */
    EV_MAX
} app_event_type_t;

/**
 * 事件消息（队列传递，按值拷贝）。
 * 普通事件只填 type/param；EV_REPLY_META/EV_PUSH 另填情绪等负载。
 */
typedef struct {
    app_event_type_t type;
    int32_t param;          /**< 通用参数（方向/电量/进度/代次等） */
    face_emotion_t emotion; /**< REPLY_META/PUSH 的情绪 */
    ear_action_t ear_action;/**< REPLY_META 的耳朵动作 */
    led_effect_t led;       /**< REPLY_META 的灯效 */
    bool has_led_color;     /**< led 为 #RRGGBB 直给颜色时为 true */
    uint8_t led_r, led_g, led_b;
    bool expect_reply;      /**< REPLY_META：说完直接回 LISTEN */
    char text[96];          /**< 回复文本/推送文本/ASR 中间结果（截断） */
    char code[32];          /**< 错误码 / push kind */
} app_event_t;

/**
 * @brief 初始化状态机：建事件队列与 app_state 任务（核心 0、优先级 9、
 *        栈 8KB，见文档第 3 节任务表），初始状态 IDLE。
 *        调用前应已初始化 face/leds/ears/audio/power 驱动。
 */
esp_err_t app_state_init(void);

/** @brief 投递事件（任意任务/回调可调用，非阻塞，队列满时丢弃并打日志）。 */
esp_err_t app_state_post_event(const app_event_t *ev);

/** @brief 便捷投递：只带 type 与 param。 */
esp_err_t app_state_post(app_event_type_t type, int32_t param);

/** @brief 当前状态（只读快照，供 main/调试判断）。 */
app_state_t app_state_get(void);

/** @brief 状态名（日志用）。 */
const char *app_state_name(app_state_t s);

/**
 * @brief 麦克风 PCM 入口：main 把 audio_pcm_cb 的 20ms/320 样本帧转到这里，
 *        仅 LISTEN 状态转发云端上行，其余状态直接丢弃（半双工防回声）。
 */
void app_state_on_mic_pcm(const int16_t *mono, size_t samples);

#ifdef __cplusplus
}
#endif
