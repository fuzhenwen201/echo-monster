/**
 * @file app_state.c
 * @brief 状态机实现（05-固件方案.md 第 5、12 节）
 *
 * 转移逻辑照文档第 5 节表格：
 *  IDLE   --短摸/敲击--> LISTEN；--长摸--> 上报 touch_long + REACT 安抚，
 *         等服务端 push 睡前故事（不进 LISTEN，否则 reply_meta/PCM 被吞，
 *         2026-12-27 评审 P0-3 修复）；--摇晃/拿起/倾斜/连摸--> REACT；
 *         无操作 10min --> SLEEP
 *  IDLE/LISTEN/THINK/REACT/SLEEP --reply_meta/首包 PCM--> SPEAK
 *         （服务端主动 push 在这些状态都能开口；OTA/PROVISION/LOWBAT 除外）
 *  LISTEN --VAD 断句--> THINK；摸头取消 --> IDLE；
 *         无语音 8s --> IDLE；说话超 60s 强制断句 --> THINK
 *  THINK  --首包音频/reply_meta--> SPEAK；云端报错 --> REACT(道歉)；
 *         15s 无响应 --> REACT(报错) --> IDLE
 *  SPEAK  --播放完且 reply_end--> IDLE，expect_reply 时 --> LISTEN(6s 窗口)；
 *         单轮最长 120s；说话中摸头/摇晃只做即时反应不打断播放，
 *         长摸打断回 IDLE
 *  REACT  --动画播完 1.5s--> 回之前状态（通常 IDLE）
 *  SLEEP  --短摸/摇晃/敲击/拿起--> IDLE；--长摸--> 上报 touch_long 等故事
 *  任意   --长摸5s--> PROVISION；--OTA(仅 IDLE 且电量>40%，云端 push
 *         kind=ota_check 或周期检查触发，状态内 180s 无进度超时退出)--> OTA；
 *         --低电量--> LOWBAT（忙时延后到回 IDLE 再进）
 *
 * enter_state() 集中切换表情/灯/耳朵/音频方向/背光/电源模式，
 * 杜绝各模块私自改表情打架（文档第 12 节）。
 *
 * 【接口假设】见 app_state.h 头注释。另假设 imu.h 的
 * imu_set_mask_ms(int) 可屏蔽舵机动作振动引起的摇晃误触发
 * （文档 4.3 第 5 点），耳朵动作后调用屏蔽 800ms。
 */
#include "app_state.h"

#include <string.h>
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/task.h"

#include "audio.h"
#include "cloud_ws.h"
#include "imu.h"
#include "ota.h"
#include "power.h"
#include "provision.h"

static const char *TAG = "app_state";

/* ---- 超时参数（文档第 5 节表格） ---- */
#define LISTEN_NO_SPEECH_MS   8000    /* LISTEN 无语音超时 */
#define LISTEN_EXPECT_MS      6000    /* 连续对话 expect_reply 窗口 */
#define LISTEN_MAX_MS         60000   /* 说话超 60s 强制断句 */
#define THINK_TIMEOUT_MS      15000   /* THINK 无响应超时 */
#define SPEAK_MAX_MS          120000  /* SPEAK 单轮最长（睡前故事） */
#define IDLE_TO_SLEEP_MS      600000  /* IDLE 无操作 10min 进 SLEEP */
#define REACT_MS              1500    /* REACT 动画时长 */
#define LOWBAT_SHOW_MS        8000    /* LOWBAT 提示后进 SLEEP */
#define LOWBAT_SUPPRESS_MS    600000  /* 用户确认低电后 10min 内不再打扰 */
#define SUPPRESS_REPLY_MS     15000   /* 取消后忽略迟到回复的窗口（过期自动解除，
                                       * 免得一次取消永久吞掉后续 push） */
#define OTA_STALL_TIMEOUT_MS  180000  /* OTA 无进度 180s 超时退出（防卡死） */

#define EV_QUEUE_LEN 16

/* ---- 状态机内部上下文（仅 app_state 任务修改） ---- */
typedef struct {
    app_state_t cur;
    app_state_t react_return;    /* REACT 播完回到的状态 */
    face_emotion_t react_emotion;
    ear_action_t react_ear;
    led_effect_t react_led;

    /* 本轮对话 */
    char trigger[16];            /* utterance_start 的 trigger */
    int64_t listen_start_us;
    bool speech_started;         /* LISTEN 中 VAD 已触发 */
    bool expect_window;          /* 本轮 LISTEN 是 expect_reply 窗口 */
    bool suppress_reply;         /* 用户取消后忽略云端迟到回复（带过期时间） */
    int64_t suppress_until_us;
    bool ota_periodic;           /* 本次 OTA 为周期检查（失败静默回 IDLE） */
    face_emotion_t speak_emotion;
    ear_action_t speak_ear;
    led_effect_t speak_led;
    bool speak_led_color;
    uint8_t speak_r, speak_g, speak_b;
    bool expect_reply;
    bool reply_end_seen;         /* SPEAK：已收到 reply_end */
    bool play_done_seen;         /* SPEAK：播放队列已空 */

    bool cloud_connected;
    bool pending_lowbat;         /* 忙时收到低电量，回 IDLE 再进 LOWBAT */
    int lowbat_percent;
    int64_t lowbat_suppress_until_us;

    uint32_t timer_gen;          /* 超时定时器代次，防过期 EV_TIMEOUT */
} ctx_t;

static ctx_t s_ctx;
static QueueHandle_t s_queue;
static esp_timer_handle_t s_timer;

const char *app_state_name(app_state_t s)
{
    static const char *names[APP_STATE_MAX] = {
        "IDLE", "LISTEN", "THINK", "SPEAK", "REACT",
        "SLEEP", "PROVISION", "OTA", "LOWBAT",
    };
    return (s >= 0 && s < APP_STATE_MAX) ? names[s] : "?";
}

static const char *ev_name(app_event_type_t t)
{
    static const char *names[EV_MAX] = {
        "NONE", "TOUCH_SHORT", "TOUCH_LONG", "SHAKE", "PICKUP", "TILT",
        "KNOCK", "VAD_START", "VAD_END", "CLOUD_AUDIO_START",
        "CLOUD_AUDIO_END", "CLOUD_ERROR", "BATTERY_LOW", "PROVISION_DONE",
        "OTA_START", "TOUCH_TRIPLE", "PROVISION_START", "FACTORY_RESET",
        "REPLY_META", "ASR_PARTIAL", "PUSH", "PLAY_DONE", "MIC_MUTED",
        "CLOUD_CONNECTED", "CLOUD_DISCONNECTED", "BATTERY_OK",
        "OTA_PROGRESS", "OTA_DONE", "OTA_FAIL", "TIMEOUT",
    };
    return (t >= 0 && t < EV_MAX) ? names[t] : "?";
}

app_state_t app_state_get(void)
{
    return s_ctx.cur;
}

esp_err_t app_state_post_event(const app_event_t *ev)
{
    if (!s_queue || !ev) return ESP_ERR_INVALID_STATE;
    if (xQueueSend(s_queue, ev, 0) != pdTRUE) {
        ESP_LOGW(TAG, "事件队列满，丢弃 %s", ev_name(ev->type));
        return ESP_ERR_TIMEOUT;
    }
    return ESP_OK;
}

esp_err_t app_state_post(app_event_type_t type, int32_t param)
{
    app_event_t ev = { .type = type, .param = param,
                       .emotion = FACE_NEUTRAL, .ear_action = EAR_NONE,
                       .led = LEDS_EFFECT_BREATHE };
    return app_state_post_event(&ev);
}

void app_state_on_mic_pcm(const int16_t *mono, size_t samples)
{
    /* 半双工：只有 LISTEN 上行，其余状态丢弃，防喇叭声回灌（文档 4.1） */
    if (s_ctx.cur != APP_STATE_LISTEN) return;
    if (s_ctx.suppress_reply &&
        esp_timer_get_time() < s_ctx.suppress_until_us) return;
    cloud_ws_send_pcm(mono, samples);
}

/* ================= 超时定时器 ================= */

static void timer_cb(void *arg)
{
    (void)arg;
    app_state_post(EV_TIMEOUT, (int32_t)s_ctx.timer_gen);
}

/** 设置当前状态的截止超时；ms<=0 表示无超时。每次设置代次+1 使旧事件失效。 */
static void set_deadline(int32_t ms)
{
    s_ctx.timer_gen++;
    esp_timer_stop(s_timer);
    if (ms > 0) {
        esp_timer_start_once(s_timer, (uint64_t)ms * 1000);
    }
}

/* ================= 进入/退出动作（集中切换） ================= */

static void do_ears(ear_action_t act)
{
    if (act == EAR_NONE) return;
    ears_do(act);
    /* 舵机振动屏蔽 IMU 摇晃判定（文档 4.3） */
    imu_set_mask_ms(800);
}

/**
 * 进入状态的统一动作：表情/灯/耳朵/音频方向/背光/电源模式记录。
 * LISTEN 的 utterance_start、THINK 前的 utterance_end 在转移处发送，
 * 因为它们依赖触发来源与录音时长。
 */
static void enter_state(app_state_t s)
{
    switch (s) {
    case APP_STATE_IDLE:
        face_set_emotion(FACE_NEUTRAL);
        face_set_mouth(0.0f);
        face_set_backlight(70);
        leds_set_effect(LEDS_EFFECT_BREATHE);          /* 慢呼吸 */
        audio_dir_set(AUDIO_DIR_OFF);
        power_set_keepalive(1);                /* 仅记录模式；真保活靠常开负载（见 power.h） */
        power_status_led(s_ctx.cloud_connected);
        set_deadline(IDLE_TO_SLEEP_MS);
        break;

    case APP_STATE_LISTEN:
        face_set_emotion(FACE_FOCUS);          /* 专注大眼 */
        face_set_backlight(80);
        leds_set_effect(LEDS_EFFECT_FLOW);             /* 流水 */
        do_ears(EAR_PERK);                     /* 耳朵竖起 */
        audio_dir_set(AUDIO_DIR_RX);           /* 开始上行 PCM */
        power_set_keepalive(1);
        s_ctx.speech_started = false;
        s_ctx.listen_start_us = esp_timer_get_time();
        set_deadline(s_ctx.expect_window ? LISTEN_EXPECT_MS
                                         : LISTEN_NO_SPEECH_MS);
        break;

    case APP_STATE_THINK:
        face_set_emotion(FACE_THINKING);
        face_set_mouth(0.0f);
        leds_set_effect(LEDS_EFFECT_BLINK);            /* 闪烁 */
        do_ears(EAR_TILT_LEFT);                /* 耳朵轻摆（歪头好奇） */
        audio_dir_set(AUDIO_DIR_OFF);          /* 半双工：停采等下行 */
        power_set_keepalive(1);
        set_deadline(THINK_TIMEOUT_MS);
        break;

    case APP_STATE_SPEAK:
        face_set_emotion(s_ctx.speak_emotion);
        face_set_backlight(60);        /* 从 SLEEP 被 push 唤醒说话也要看得见脸 */
        if (s_ctx.speak_led_color) {
            leds_set_color(s_ctx.speak_r, s_ctx.speak_g, s_ctx.speak_b);
        } else {
            leds_set_effect(s_ctx.speak_led);  /* 情绪色 */
        }
        do_ears(s_ctx.speak_ear);
        audio_dir_set(AUDIO_DIR_TX);           /* 停采麦克风防回声 */
        power_set_keepalive(1);
        s_ctx.reply_end_seen = false;
        s_ctx.play_done_seen = false;
        set_deadline(SPEAK_MAX_MS);
        break;

    case APP_STATE_REACT:
        face_set_emotion(s_ctx.react_emotion);
        leds_set_effect(s_ctx.react_led);
        do_ears(s_ctx.react_ear);
        audio_dir_set(AUDIO_DIR_OFF);
        power_set_keepalive(1);
        set_deadline(REACT_MS);
        break;

    case APP_STATE_SLEEP:
        face_set_emotion(FACE_SLEEPY);         /* 闭眼+呼吸起伏 */
        face_set_mouth(0.0f);
        face_set_backlight(5);                 /* 近关，留微光显示闭眼脸 */
        leds_set_effect(LEDS_EFFECT_OFF);
        do_ears(EAR_SLEEP_FOLD);               /* 收耳，动作后驱动关舵机电源 */
        audio_dir_set(AUDIO_DIR_OFF);
        power_set_keepalive(2);                /* 仅记录模式；靠常开负载，未实测（见 power.h） */
        power_status_led(false);
        set_deadline(0);                       /* 靠摸头/摇晃唤醒 */
        break;

    case APP_STATE_PROVISION:
        face_set_emotion(FACE_THINKING);       /* 配网动画（热点名由 face 层扩展） */
        face_set_backlight(80);
        leds_set_effect(LEDS_EFFECT_COOL);             /* 蓝色呼吸（文档 10.1） */
        do_ears(EAR_PERK);
        audio_dir_set(AUDIO_DIR_OFF);
        power_set_keepalive(1);
        set_deadline(0);                       /* 配网完成存 NVS 后重启 */
        provision_start();                     /* SoftAP + 网页 + DNS 劫持 */
        break;

    case APP_STATE_OTA:
        face_set_emotion(FACE_FOCUS);
        face_set_backlight(70);
        leds_set_effect(LEDS_EFFECT_RAINBOW);
        audio_dir_set(AUDIO_DIR_OFF);
        power_set_keepalive(1);
        set_deadline(OTA_STALL_TIMEOUT_MS);    /* 无进度超时退出，防卡死 */
        break;

    case APP_STATE_LOWBAT:
        face_set_emotion(FACE_SAD);            /* 表情提示充电（文档 4.4） */
        face_set_backlight(20);                /* 降背光省电 */
        leds_set_effect(LEDS_EFFECT_WARM);
        do_ears(EAR_DROOP_SLOW);
        audio_dir_set(AUDIO_DIR_OFF);
        power_set_keepalive(2);
        set_deadline(LOWBAT_SHOW_MS);          /* 提示后进 SLEEP */
        break;

    default:
        break;
    }
}

static void exit_state(app_state_t s)
{
    if (s == APP_STATE_LISTEN) {
        /* 离开 LISTEN 一律停采；utterance_end 只在转 THINK 时发（见转移处），
         * 取消路径不发 end 并置 suppress_reply 忽略迟到回复。 */
        audio_dir_set(AUDIO_DIR_OFF);
    }
    if (s == APP_STATE_SPEAK) {
        face_set_mouth(0.0f);
        audio_dir_set(AUDIO_DIR_OFF);
    }
}

/** 执行一次转移：打日志、exit、enter（文档第 12 节伪代码）。 */
static void transition(app_state_t next, const app_event_t *ev)
{
    if (next == s_ctx.cur) return;
    ESP_LOGI(TAG, "%s --%s--> %s", app_state_name(s_ctx.cur),
             ev_name(ev->type), app_state_name(next));
    exit_state(s_ctx.cur);
    s_ctx.cur = next;
    enter_state(next);
}

/** 进入 REACT：记录反应表情与回到的状态。 */
static void goto_react(face_emotion_t emo, ear_action_t ear,
                       led_effect_t led, app_state_t back,
                       const app_event_t *ev)
{
    s_ctx.react_emotion = emo;
    s_ctx.react_ear = ear;
    s_ctx.react_led = led;
    s_ctx.react_return = back;
    if (s_ctx.cur == APP_STATE_REACT) {
        /* 已在 REACT：只换表情并重置计时，不走完整转移 */
        face_set_emotion(emo);
        leds_set_effect(led);
        do_ears(ear);
        set_deadline(REACT_MS);
        return;
    }
    transition(APP_STATE_REACT, ev);
}

/** 进入 LISTEN 并发送 utterance_start。trigger 见文档 6.3。 */
static void goto_listen(const char *trigger, bool expect_window,
                        const app_event_t *ev)
{
    strncpy(s_ctx.trigger, trigger, sizeof(s_ctx.trigger) - 1);
    s_ctx.trigger[sizeof(s_ctx.trigger) - 1] = '\0';
    s_ctx.expect_window = expect_window;
    s_ctx.suppress_reply = false;
    transition(APP_STATE_LISTEN, ev);
    if (cloud_ws_send_utterance_start(trigger) != ESP_OK) {
        ESP_LOGW(TAG, "utterance_start 发送失败（云端未连接？）本地继续聆听");
    }
}

/** LISTEN 断句转 THINK：先发 utterance_end 再切状态。 */
static void listen_finish_to_think(const app_event_t *ev)
{
    uint32_t dur_ms =
        (uint32_t)((esp_timer_get_time() - s_ctx.listen_start_us) / 1000);
    cloud_ws_send_utterance_end(dur_ms);
    transition(APP_STATE_THINK, ev);
}

/** SPEAK 结束去向：expect_reply 回 LISTEN(6s)，否则 IDLE；低电量优先。 */
static void speak_finish(const app_event_t *ev)
{
    if (s_ctx.pending_lowbat) {
        s_ctx.pending_lowbat = false;
        transition(APP_STATE_LOWBAT, ev);
    } else if (s_ctx.expect_reply && s_ctx.cloud_connected) {
        s_ctx.expect_reply = false;
        goto_listen("expect_reply", true, ev);   /* 连续对话（文档第 5 节） */
    } else {
        transition(APP_STATE_IDLE, ev);
    }
}

/** 本地事件异步上报云端（不阻塞反应动画，文档 6.3）。 */
static void report_event(const char *name)
{
    if (s_ctx.cloud_connected) cloud_ws_send_event(name, -1);
}

/** 迟到回复抑制是否仍有效（过期自动解除）。 */
static bool reply_suppressed(void)
{
    if (!s_ctx.suppress_reply) return false;
    if (esp_timer_get_time() >= s_ctx.suppress_until_us) {
        s_ctx.suppress_reply = false;
        return false;
    }
    return true;
}

static void suppress_reply_now(void)
{
    s_ctx.suppress_reply = true;
    s_ctx.suppress_until_us =
        esp_timer_get_time() + (int64_t)SUPPRESS_REPLY_MS * 1000;
}

/**
 * 长摸头 = 安抚/睡前故事触发：只上报 touch_long 并做本地安抚反应，
 * 等服务端 push（push -> reply_meta -> PCM）转 SPEAK。
 * 绝不进 LISTEN：旧实现同时进 LISTEN，服务端 push 的 reply_meta 在
 * LISTEN 被忽略、下行 PCM 因音频方向为 RX 被播放任务丢弃，故事被吞
 * （2026-12-27 评审 P0-3）。离线时只做本地安抚，不假装有故事。
 */
static void goto_story(const app_event_t *ev)
{
    s_ctx.suppress_reply = false;
    if (s_ctx.cloud_connected) {
        report_event("touch_long");
        goto_react(FACE_COMFORT, EAR_DROOP_SLOW, LEDS_EFFECT_WARM,
                   APP_STATE_IDLE, ev);
    } else {
        ESP_LOGW(TAG, "长摸头但云端未连接：仅本地安抚，无睡前故事");
        goto_react(FACE_SAD, EAR_DROOP_SLOW, LEDS_EFFECT_WARM,
                   APP_STATE_IDLE, ev);
    }
}

/** reply_meta 到达：存说话演出参数并转 SPEAK（enter_state 切音频 TX）。 */
static void apply_reply_meta_to_speak(const app_event_t *ev)
{
    s_ctx.speak_emotion = ev->emotion;
    s_ctx.speak_ear = ev->ear_action;
    s_ctx.speak_led = ev->led;
    s_ctx.speak_led_color = ev->has_led_color;
    s_ctx.speak_r = ev->led_r;
    s_ctx.speak_g = ev->led_g;
    s_ctx.speak_b = ev->led_b;
    s_ctx.expect_reply = ev->expect_reply;
    ESP_LOGI(TAG, "reply_meta emotion=%d expect_reply=%d text=%s",
             ev->emotion, ev->expect_reply, ev->text);
    transition(APP_STATE_SPEAK, ev);
}

/* ================= OTA 执行（状态机拥有，独立任务跑下载） ================= */

static void ota_progress_cb(int percent, const char *stage)
{
    (void)stage;
    app_state_post(EV_OTA_PROGRESS, percent);
}

static void ota_task(void *arg)
{
    (void)arg;
    esp_err_t err = ota_check_and_update(ota_progress_cb);
    /* 成功时 ota_check_and_update 内部 esp_restart() 不返回；
     * ESP_ERR_NOT_FOUND = 已是最新版，按正常完成回 IDLE。 */
    if (err == ESP_ERR_NOT_FOUND) {
        app_state_post(EV_OTA_DONE, 0);
    } else {
        ESP_LOGW(TAG, "OTA 未完成：%s", esp_err_to_name(err));
        app_state_post(EV_OTA_FAIL, (int32_t)err);
    }
    vTaskDelete(NULL);
}

/* ================= 事件处理 ================= */

/** 特殊状态（配网/出厂/OTA/低电量）优先于普通转移，返回 true 表示已处理。 */
static bool handle_global(const app_event_t *ev)
{
    switch (ev->type) {
    case EV_PROVISION_START:
        if (s_ctx.cur == APP_STATE_OTA) return true;      /* OTA 中禁止打断 */
        if (s_ctx.cur != APP_STATE_PROVISION) {
            s_ctx.suppress_reply = true;
            transition(APP_STATE_PROVISION, ev);
        }
        return true;

    case EV_FACTORY_RESET:
        if (s_ctx.cur == APP_STATE_OTA) return true;
        ESP_LOGW(TAG, "恢复出厂：清 NVS 并重启");
        face_set_emotion(FACE_SAD);
        provision_factory_reset();   /* 内部清 NVS 后重启，不返回 */
        return true;

    case EV_OTA_START: {
        /* 触发方：云端 push kind=ota_check（param=0）或 main 周期检查
         * （param=1，仅 NVS 配了 ota_latest_url 时才投递）。只在 IDLE 且
         * 电量 >40% 才升级（power 层无充电信号，以电量为准）。 */
        bool periodic = ev->param != 0;
        if (s_ctx.cur != APP_STATE_IDLE) {
            ESP_LOGW(TAG, "OTA 拒绝：当前 %s 非 IDLE", app_state_name(s_ctx.cur));
            return true;
        }
        if (power_battery_percent() <= 40) {
            ESP_LOGW(TAG, "OTA 拒绝：电量 %d%% <= 40%%（未知按拒绝）",
                     power_battery_percent());
            if (!periodic) {
                goto_react(FACE_SAD, EAR_DROOP_SLOW, LEDS_EFFECT_WARM,
                           APP_STATE_IDLE, ev);
            }
            return true;
        }
        s_ctx.ota_periodic = periodic;
        transition(APP_STATE_OTA, ev);
        if (xTaskCreatePinnedToCore(ota_task, "ota", 16384, NULL, 5,
                                    NULL, 0) != pdPASS) {
            ESP_LOGE(TAG, "OTA 任务创建失败");
            goto_react(FACE_SAD, EAR_DROOP_SLOW, LEDS_EFFECT_WARM,
                       APP_STATE_IDLE, ev);
        }
        return true;
    }

    case EV_BATTERY_LOW: {
        s_ctx.lowbat_percent = (int)ev->param;
        if (esp_timer_get_time() < s_ctx.lowbat_suppress_until_us &&
            ev->param >= 5) {
            return true;             /* 用户已确认，暂不打扰（<5% 除外） */
        }
        if (s_ctx.cloud_connected) {
            cloud_ws_send_event("battery_low", (int)ev->param);
        }
        if (s_ctx.cur == APP_STATE_SPEAK || s_ctx.cur == APP_STATE_LISTEN ||
            s_ctx.cur == APP_STATE_THINK || s_ctx.cur == APP_STATE_OTA ||
            s_ctx.cur == APP_STATE_PROVISION) {
            s_ctx.pending_lowbat = true;   /* 忙完回 IDLE 再提示，不打断对话 */
            ESP_LOGW(TAG, "低电量 %d%%，延后提示", (int)ev->param);
        } else if (s_ctx.cur != APP_STATE_LOWBAT) {
            transition(APP_STATE_LOWBAT, ev);
        }
        return true;
    }

    case EV_BATTERY_OK:
        s_ctx.pending_lowbat = false;
        s_ctx.lowbat_suppress_until_us = 0;
        if (s_ctx.cur == APP_STATE_LOWBAT) transition(APP_STATE_IDLE, ev);
        return true;

    case EV_CLOUD_CONNECTED:
        s_ctx.cloud_connected = true;
        if (s_ctx.cur == APP_STATE_IDLE) power_status_led(true);
        return true;

    case EV_CLOUD_DISCONNECTED:
        s_ctx.cloud_connected = false;
        power_status_led(false);
        /* 断线表情小图标由 face 层按连接状态叠加（待驱动层扩展）；
         * 本地 REACT 仍可用（文档 6.1）。对话中途断线则收尾回 IDLE。 */
        if (s_ctx.cur == APP_STATE_THINK) {
            goto_react(FACE_SAD, EAR_DROOP_SLOW, LEDS_EFFECT_WARM, APP_STATE_IDLE, ev);
        } else if (s_ctx.cur == APP_STATE_SPEAK) {
            transition(APP_STATE_IDLE, ev);
        }
        return true;

    case EV_REPLY_META:
    case EV_CLOUD_AUDIO_START:
        /* 服务端主动 push（睡前故事等）的 reply_meta/首包 PCM 必须能开口：
         * IDLE/REACT/SLEEP 是 push 的正常落点，LISTEN/THINK 是被 push
         * 抢占/正常回复。SPEAK 内 meta 更新走 SPEAK 分支；OTA/PROVISION/
         * LOWBAT 明确拒绝（升级/配网/低电保护优先，此时 PCM 会被丢弃，
         * 属有意行为）。用户刚取消的迟到回复在抑制窗口内忽略。 */
        if (s_ctx.cur == APP_STATE_SPEAK || s_ctx.cur == APP_STATE_OTA ||
            s_ctx.cur == APP_STATE_PROVISION ||
            s_ctx.cur == APP_STATE_LOWBAT) {
            return false;   /* 交给各状态分支（SPEAK 更新演出，其余忽略） */
        }
        if (reply_suppressed()) {
            ESP_LOGI(TAG, "忽略被取消轮次的迟到 %s", ev_name(ev->type));
            return true;
        }
        if (ev->type == EV_REPLY_META) {
            apply_reply_meta_to_speak(ev);
        } else {
            transition(APP_STATE_SPEAK, ev);   /* meta 丢失时靠首包 PCM 开口 */
        }
        return true;

    case EV_PUSH:
        if (!strcmp(ev->code, "ota_check")) {
            app_event_t ota_ev = *ev;
            ota_ev.type = EV_OTA_START;
            ota_ev.param = 0;
            return handle_global(&ota_ev);
        }
        if (s_ctx.cur == APP_STATE_IDLE || s_ctx.cur == APP_STATE_REACT ||
            s_ctx.cur == APP_STATE_SLEEP) {
            /* push 预告（如睡前故事）：先演情绪，随后 reply_meta 转 SPEAK；
             * REACT 播完回 IDLE，reply_meta 在 IDLE 同样可转 SPEAK，
             * 服务端生成慢也不会把故事吞掉。 */
            s_ctx.suppress_reply = false;
            goto_react(ev->emotion, EAR_PERK, LEDS_EFFECT_WARM,
                       APP_STATE_IDLE, ev);
            return true;
        }
        return false;   /* LISTEN/THINK/SPEAK 中只等随后的 reply_meta */

    case EV_CLOUD_ERROR:
        /* 故事 push 生成失败时设备多在 IDLE/REACT：给个道歉反应，
         * 不要让用户对着沉默等。THINK/SPEAK 的错误走各自分支。 */
        if (s_ctx.cur == APP_STATE_IDLE || s_ctx.cur == APP_STATE_REACT) {
            ESP_LOGW(TAG, "云端错误 %s: %s", ev->code, ev->text);
            goto_react(FACE_COMFORT, EAR_DROOP_SLOW, LEDS_EFFECT_WARM,
                       APP_STATE_IDLE, ev);
            return true;
        }
        return false;

    default:
        return false;
    }
}

static void handle_event(const app_event_t *ev)
{
    if (handle_global(ev)) return;

    switch (s_ctx.cur) {
    /* ---------------- IDLE ---------------- */
    case APP_STATE_IDLE:
        switch (ev->type) {
        case EV_TOUCH_SHORT:
            goto_listen("touch", false, ev);
            break;
        case EV_TOUCH_LONG:
            goto_story(ev);   /* 上报 touch_long 等 push，不进 LISTEN */
            break;
        case EV_KNOCK:
            report_event("knock");
            goto_listen("knock", false, ev);
            break;
        case EV_SHAKE:
            report_event("shake");
            goto_react(FACE_DIZZY, EAR_WIGGLE, LEDS_EFFECT_RAINBOW, APP_STATE_IDLE, ev);
            break;
        case EV_TOUCH_TRIPLE:
            goto_react(FACE_HAPPY, EAR_FLAP_HAPPY, LEDS_EFFECT_RAINBOW, APP_STATE_IDLE, ev);
            break;
        case EV_PICKUP:
            report_event("pickup");
            goto_react(FACE_SURPRISED, EAR_PERK, LEDS_EFFECT_BREATHE, APP_STATE_IDLE, ev);
            break;
        case EV_TILT:
            report_event(ev->param < 0 ? "tilt_left" : "tilt_right");
            goto_react(FACE_NEUTRAL,
                       ev->param < 0 ? EAR_TILT_LEFT : EAR_TILT_RIGHT,
                       LEDS_EFFECT_BREATHE, APP_STATE_IDLE, ev);
            break;
        case EV_TIMEOUT:
            transition(APP_STATE_SLEEP, ev);       /* 无操作 10min */
            break;
        default:
            break;  /* VAD/云端迟到事件等忽略 */
        }
        break;

    /* ---------------- LISTEN ---------------- */
    case APP_STATE_LISTEN:
        switch (ev->type) {
        case EV_VAD_START:
            if (!s_ctx.speech_started) {
                s_ctx.speech_started = true;
                set_deadline(LISTEN_MAX_MS);       /* 改为 60s 强制断句上限 */
            }
            break;
        case EV_VAD_END:
            if (s_ctx.speech_started) {
                listen_finish_to_think(ev);        /* 断句 -> THINK */
            }
            break;
        case EV_TOUCH_SHORT:
        case EV_TOUCH_LONG:
            /* 摸头取消：不发 utterance_end，抑制窗口内忽略迟到回复 */
            suppress_reply_now();
            transition(APP_STATE_IDLE, ev);
            break;
        case EV_MIC_MUTED:
            ESP_LOGW(TAG, "麦克风物理静音，取消聆听");
            suppress_reply_now();
            goto_react(FACE_SAD, EAR_DROOP_SLOW, LEDS_EFFECT_WARM, APP_STATE_IDLE, ev);
            break;
        case EV_TIMEOUT:
            if (s_ctx.speech_started) {
                listen_finish_to_think(ev);        /* 60s 强制断句 */
            } else {
                /* 无语音 8s（或连续对话 6s 窗口）回 IDLE */
                suppress_reply_now();
                goto_react(FACE_SLEEPY, EAR_DROOP_SLOW, LEDS_EFFECT_BREATHE,
                           APP_STATE_IDLE, ev);
            }
            break;
        default:
            break;  /* 聆听中摇晃/倾斜只上报不打断 */
        }
        if (ev->type == EV_SHAKE) report_event("shake");
        break;

    /* ---------------- THINK ---------------- */
    case APP_STATE_THINK:
        switch (ev->type) {
        /* EV_REPLY_META / EV_CLOUD_AUDIO_START 由 handle_global 转 SPEAK */
        case EV_ASR_PARTIAL:
            ESP_LOGI(TAG, "asr_partial: %s", ev->text);
            break;
        case EV_CLOUD_ERROR:
            ESP_LOGW(TAG, "云端错误 %s: %s (retry=%d)",
                     ev->code, ev->text, (int)ev->param);
            goto_react(FACE_COMFORT, EAR_DROOP_SLOW, LEDS_EFFECT_WARM,
                       APP_STATE_IDLE, ev);        /* 道歉表情 */
            break;
        case EV_TOUCH_SHORT:
        case EV_TOUCH_LONG:
            suppress_reply_now();                  /* 取消等待 */
            transition(APP_STATE_IDLE, ev);
            break;
        case EV_TIMEOUT:
            ESP_LOGW(TAG, "THINK 15s 无响应");
            goto_react(FACE_SAD, EAR_DROOP_SLOW, LEDS_EFFECT_WARM, APP_STATE_IDLE, ev);
            break;
        default:
            break;
        }
        break;

    /* ---------------- SPEAK ---------------- */
    case APP_STATE_SPEAK:
        switch (ev->type) {
        case EV_REPLY_META:
            /* meta 伴随音频下发：即时更新表情/耳朵/灯（文档 6.3） */
            s_ctx.speak_emotion = ev->emotion;
            s_ctx.expect_reply = ev->expect_reply;
            face_set_emotion(ev->emotion);
            if (ev->has_led_color) {
                leds_set_color(ev->led_r, ev->led_g, ev->led_b);
            } else {
                leds_set_effect(ev->led);
            }
            do_ears(ev->ear_action);
            break;
        case EV_CLOUD_AUDIO_END:
            s_ctx.reply_end_seen = true;
            if (s_ctx.play_done_seen) speak_finish(ev);
            break;
        case EV_PLAY_DONE:
            s_ctx.play_done_seen = true;
            if (s_ctx.reply_end_seen) speak_finish(ev);
            break;
        case EV_CLOUD_ERROR:
            goto_react(FACE_COMFORT, EAR_DROOP_SLOW, LEDS_EFFECT_WARM,
                       APP_STATE_IDLE, ev);
            break;
        case EV_TOUCH_SHORT:
        case EV_SHAKE:
        case EV_KNOCK:
            /* 说话时摸头/摇晃即时反应但不打断播放（文档第 13 节验收） */
            report_event(ev->type == EV_SHAKE ? "shake" :
                         ev->type == EV_KNOCK ? "knock" : "touch");
            do_ears(EAR_WIGGLE);
            break;
        case EV_TOUCH_LONG:
            /* 长摸打断说话（barge-in 取消） */
            audio_stop_playback();
            suppress_reply_now();
            s_ctx.expect_reply = false;
            transition(APP_STATE_IDLE, ev);
            break;
        case EV_TIMEOUT:
            ESP_LOGW(TAG, "SPEAK 达 120s 上限，强制结束");
            s_ctx.expect_reply = false;
            speak_finish(ev);
            break;
        default:
            break;
        }
        break;

    /* ---------------- REACT ---------------- */
    case APP_STATE_REACT:
        switch (ev->type) {
        case EV_TIMEOUT:
            if (s_ctx.pending_lowbat) {
                s_ctx.pending_lowbat = false;
                transition(APP_STATE_LOWBAT, ev);
            } else {
                transition(s_ctx.react_return, ev);
            }
            break;
        case EV_TOUCH_SHORT:
            /* 反应中摸头直接开聊，不等动画播完 */
            goto_listen("touch", false, ev);
            break;
        case EV_TOUCH_LONG:
            goto_story(ev);   /* 反应中长摸同样触发故事 */
            break;
        case EV_SHAKE:
            report_event("shake");
            goto_react(FACE_DIZZY, EAR_WIGGLE, LEDS_EFFECT_RAINBOW,
                       s_ctx.react_return, ev);
            break;
        default:
            break;
        }
        break;

    /* ---------------- SLEEP ---------------- */
    case APP_STATE_SLEEP:
        switch (ev->type) {
        case EV_TOUCH_LONG:
            goto_story(ev);   /* 睡着时长摸：醒来听故事（REACT 后回 IDLE） */
            break;
        case EV_TOUCH_SHORT:
        case EV_SHAKE:
        case EV_KNOCK:
        case EV_PICKUP:
            transition(APP_STATE_IDLE, ev);        /* 先醒到 IDLE（文档图） */
            break;
        /* EV_PUSH / EV_REPLY_META 由 handle_global 处理（push 唤醒讲故事） */
        default:
            break;
        }
        break;

    /* ---------------- PROVISION ---------------- */
    case APP_STATE_PROVISION:
        if (ev->type == EV_PROVISION_DONE) {
            transition(APP_STATE_IDLE, ev);        /* 通常已重启，此为兜底 */
        }
        break;  /* 其余事件排队忽略，配网不被打断 */

    /* ---------------- OTA ---------------- */
    case APP_STATE_OTA:
        switch (ev->type) {
        case EV_OTA_PROGRESS:
            ESP_LOGI(TAG, "OTA 进度 %d%%", (int)ev->param);
            set_deadline(OTA_STALL_TIMEOUT_MS);    /* 有进度就续命 */
            break;
        case EV_OTA_DONE:
            transition(APP_STATE_IDLE, ev);        /* 已是最新版（成功升级已重启） */
            break;
        case EV_OTA_FAIL:
            if (s_ctx.ota_periodic) {
                transition(APP_STATE_IDLE, ev);    /* 周期检查失败静默，不打扰 */
            } else {
                goto_react(FACE_SAD, EAR_DROOP_SLOW, LEDS_EFFECT_WARM,
                           APP_STATE_IDLE, ev);
            }
            break;
        case EV_TIMEOUT:
            /* 180s 无进度：退出 OTA 状态防卡死。下载任务可能仍阻塞在
             * HTTPS 里（其内部超时会让它最终返回并投递 FAIL，届时不在
             * OTA 状态会被忽略；若它最终成功则照常重启升级）。 */
            ESP_LOGW(TAG, "OTA 180s 无进度，超时退出（防卡死）");
            if (s_ctx.ota_periodic) {
                transition(APP_STATE_IDLE, ev);
            } else {
                goto_react(FACE_SAD, EAR_DROOP_SLOW, LEDS_EFFECT_WARM,
                           APP_STATE_IDLE, ev);
            }
            break;
        default:
            break;  /* 升级中禁止摸头打断（文档 10.2） */
        }
        break;

    /* ---------------- LOWBAT ---------------- */
    case APP_STATE_LOWBAT:
        switch (ev->type) {
        case EV_TIMEOUT:
            transition(APP_STATE_SLEEP, ev);       /* 睡眠防过放 */
            break;
        case EV_TOUCH_SHORT:
            /* 用户确认：回 IDLE，10min 内不再打扰（<5% 仍会再报） */
            s_ctx.lowbat_suppress_until_us =
                esp_timer_get_time() + (int64_t)LOWBAT_SUPPRESS_MS * 1000;
            transition(APP_STATE_IDLE, ev);
            break;
        default:
            break;
        }
        break;

    default:
        break;
    }
}

static void app_state_task(void *arg)
{
    (void)arg;
    enter_state(APP_STATE_IDLE);
    while (1) {
        app_event_t ev;
        if (xQueueReceive(s_queue, &ev, portMAX_DELAY) != pdTRUE) continue;
        /* 过期超时事件（代次不符）直接丢弃 */
        if (ev.type == EV_TIMEOUT &&
            (uint32_t)ev.param != s_ctx.timer_gen) {
            continue;
        }
        handle_event(&ev);
    }
}

esp_err_t app_state_init(void)
{
    memset(&s_ctx, 0, sizeof(s_ctx));
    s_ctx.cur = APP_STATE_IDLE;
    s_ctx.react_return = APP_STATE_IDLE;
    s_ctx.speak_emotion = FACE_NEUTRAL;
    s_ctx.speak_led = LEDS_EFFECT_BREATHE;

    s_queue = xQueueCreate(EV_QUEUE_LEN, sizeof(app_event_t));
    if (!s_queue) return ESP_ERR_NO_MEM;

    const esp_timer_create_args_t targs = {
        .callback = timer_cb,
        .name = "app_state_timeout",
    };
    esp_err_t err = esp_timer_create(&targs, &s_timer);
    if (err != ESP_OK) return err;

    /* 文档第 3 节：app_state 任务核心 0、优先级 9、栈 8KB */
    BaseType_t ok = xTaskCreatePinnedToCore(app_state_task, "app_state",
                                            8192, NULL, 9, NULL, 0);
    return ok == pdPASS ? ESP_OK : ESP_ERR_NO_MEM;
}
