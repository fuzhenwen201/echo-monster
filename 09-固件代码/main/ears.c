/*
 * ears.c —— 双舵机耳朵实现
 *
 * 依据：《05-固件方案.md》4.4 节与第 9 节动作映射表：
 *  LEDC 50Hz/14bit，脉宽 500~2500us 对应 0~180°，角度钳位 35~145°，
 *  中位偏移存 NVS；动作前 SERVO_EN(GPIO40)=1，动作结束立即先停 PWM 再断电
 *  （无保持通电）；50Hz 插值执行关键帧序列，新动作从当前角度打断插值。
 *
 * 降峰（2026-12-27 评审 P0-2，软包最大放电 2.0A 是瓶颈）：
 *  - 双舵机错峰：右耳轨迹整体滞后左耳 150ms，双启动峰值不再叠加；
 *  - 限幅/限速：flap 幅度 60°->30° 摆幅、wiggle ±12°->±8°，
 *    运行时角速度硬钳 200°/s；
 *  - 单次通电硬上限 1.2s（连续动作链共享同一通电窗口），到限强制断电
 *    并冷却 400ms，堵转不再靠 3s 超时硬扛；
 *  - 动作结束即断电（旧版静止保持 800ms 已去掉，卡耳时那是持续堵转）。
 * 以上只降峰、不解决堵转电流本身：无电流采样，堵转仍是开环保护，
 * 峰值是否压进 2.0A 必须上板用示波器/电流探头实测。
 *
 * 角度约定：竖直=90°，前倾减小、后倒增大；右耳镜像（perk 左 70 / 右 110）。
 */
#include "ears.h"
#include "board.h"

#include <limits.h>
#include <math.h>
#include <string.h>

#include "driver/gpio.h"
#include "driver/ledc.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "nvs.h"

static const char *TAG = "ears";

#define NVS_NAMESPACE   "ears"
#define STAGGER_MS      150         /* 右耳轨迹滞后左耳（双舵机错峰启动） */
#define MAX_POWER_MS    1200        /* 单次通电硬上限（堵转保护） */
#define MAX_SLEW_DEG_S  200.0f      /* 角速度硬钳（降启动峰值） */
#define COOLDOWN_MS     400         /* 通电到限断电后的冷却，防立即再上电 */
#define TICK_MS         20          /* 50Hz 插值 */

/* 动作关键帧：目标角（左右）+ 到达时长 ms。序列以 {0,0,0} 结尾。
 * 周期性动作（wiggle/flap）用多帧展开一个完整过程。 */
typedef struct {
    float left_deg, right_deg;
    uint32_t duration_ms;
} keyframe_t;

/* 各动作总时长 + STAGGER_MS 必须 <= MAX_POWER_MS，否则会被硬上限截断。
 * 角速度峰值 = 1.5 * 摆幅 / 时长（smoothstep），均压在 MAX_SLEW_DEG_S 内。 */
static const keyframe_t KF_PERK[]       = { {70, 110, 200}, {0, 0, 0} };
static const keyframe_t KF_DROOP[]      = { {130, 50, 800}, {0, 0, 0} };
static const keyframe_t KF_TILT_LEFT[]  = { {65, 55, 400}, {0, 0, 0} };   /* 左竖右倒 */
static const keyframe_t KF_TILT_RIGHT[] = { {125, 115, 400}, {0, 0, 0} }; /* 左倒右竖 */
static const keyframe_t KF_SLEEP[]      = { {140, 40, 1000}, {0, 0, 0} }; /* 1.5s->1.0s 适配通电上限 */
static const keyframe_t KF_CENTER[]     = { {90, 90, 500}, {0, 0, 0} };
/* wiggle：90±8° 反相（旧 ±12°），小幅约 0.88s 后回中（峰值角速度约 150°/s） */
static const keyframe_t KF_WIGGLE[] = {
    {98, 82, 160}, {82, 98, 240}, {98, 82, 240}, {82, 98, 160}, {90, 90, 80}, {0, 0, 0}
};
/* flap_happy：75<->105° 反相（旧 60<->120°，摆幅减半），2 周期后回中，
 * 总时长 1040ms + 错峰 150ms = 1190ms，贴着 1.2s 通电上限。 */
static const keyframe_t KF_FLAP[] = {
    {75, 105, 230}, {105, 75, 230}, {75, 105, 230},
    {105, 75, 230}, {90, 90, 120}, {0, 0, 0}
};

static const keyframe_t *keyframes_for(ear_action_t action)
{
    switch (action) {
    case EAR_ACTION_PERK:       return KF_PERK;
    case EAR_ACTION_DROOP_SLOW: return KF_DROOP;
    case EAR_ACTION_WIGGLE:     return KF_WIGGLE;
    case EAR_ACTION_FLAP_HAPPY: return KF_FLAP;
    case EAR_ACTION_TILT_LEFT:  return KF_TILT_LEFT;
    case EAR_ACTION_TILT_RIGHT: return KF_TILT_RIGHT;
    case EAR_ACTION_SLEEP_FOLD: return KF_SLEEP;
    case EAR_ACTION_CENTER:     return KF_CENTER;
    default:                    return NULL;
    }
}

static QueueHandle_t s_action_queue;
static SemaphoreHandle_t s_lock;
static float s_cur_l = SERVO_ANGLE_CENTER, s_cur_r = SERVO_ANGLE_CENTER;
static float s_offset_l, s_offset_r;        /* NVS 中位偏移 */
static volatile bool s_moving;
static bool s_powered;
static bool s_inited;

static float clamp_angle(float deg)
{
    if (deg < SERVO_ANGLE_MIN) deg = SERVO_ANGLE_MIN;
    if (deg > SERVO_ANGLE_MAX) deg = SERVO_ANGLE_MAX;
    return deg;
}

/* 角度 -> LEDC duty：50Hz 周期 20000us，14bit 满量程 16383 */
static uint32_t angle_to_duty(float deg)
{
    float pulse_us = SERVO_PULSE_MIN_US +
        (SERVO_PULSE_MAX_US - SERVO_PULSE_MIN_US) * deg / 180.0f;
    return (uint32_t)(pulse_us / 20000.0f * ((1u << 14) - 1));
}

static void servo_write(float left_deg, float right_deg)
{
    ledc_set_duty(BOARD_LEDC_MODE, BOARD_LEDC_CH_SERVO_L,
                  angle_to_duty(clamp_angle(left_deg + s_offset_l)));
    ledc_update_duty(BOARD_LEDC_MODE, BOARD_LEDC_CH_SERVO_L);
    ledc_set_duty(BOARD_LEDC_MODE, BOARD_LEDC_CH_SERVO_R,
                  angle_to_duty(clamp_angle(right_deg + s_offset_r)));
    ledc_update_duty(BOARD_LEDC_MODE, BOARD_LEDC_CH_SERVO_R);
}

static void servo_channels_config(void)
{
    ledc_channel_config_t ch_l = {
        .speed_mode = BOARD_LEDC_MODE, .channel = BOARD_LEDC_CH_SERVO_L,
        .timer_sel = BOARD_LEDC_TIMER_SERVO, .intr_type = LEDC_INTR_DISABLE,
        .gpio_num = PIN_SERVO_L, .duty = 0, .hpoint = 0,
    };
    ledc_channel_config_t ch_r = ch_l;
    ch_r.channel = BOARD_LEDC_CH_SERVO_R;
    ch_r.gpio_num = PIN_SERVO_R;
    ledc_channel_config(&ch_l);
    ledc_channel_config(&ch_r);
}

static void servo_power(bool on)
{
    if (on == s_powered) return;
    if (on) {
        /* ledc_stop 后仅 set_duty/update 未必恢复输出（评审指出、未上板
         * 验证），每次上电先重配通道，再给当前角度 PWM，最后上电。 */
        servo_channels_config();
        servo_write(s_cur_l, s_cur_r);
        gpio_set_level(PIN_SERVO_EN, 1);
    } else {
        /* 先停 PWM 输出再断电（05 文档 4.4） */
        ledc_stop(BOARD_LEDC_MODE, BOARD_LEDC_CH_SERVO_L, 0);
        ledc_stop(BOARD_LEDC_MODE, BOARD_LEDC_CH_SERVO_R, 0);
        gpio_set_level(PIN_SERVO_EN, 0);
    }
    s_powered = on;
}

/* 缓动：smoothstep，起止柔和 */
static inline float ease(float t)
{
    return t * t * (3.0f - 2.0f * t);
}

/* 轨迹求值：t_ms 时刻单耳角度（关键帧分段 smoothstep 插值）。
 * from_deg 为动作开始时该耳角度；t_ms<=0 返回 from，超总时长返回末帧。 */
static float eval_ear(const keyframe_t *kf, bool left, float from_deg,
                      int32_t t_ms)
{
    if (t_ms <= 0) return from_deg;
    float prev = from_deg;
    int32_t acc = 0;
    for (int i = 0; kf[i].duration_ms > 0; i++) {
        float target = clamp_angle(left ? kf[i].left_deg : kf[i].right_deg);
        if (t_ms < acc + (int32_t)kf[i].duration_ms) {
            float t = (float)(t_ms - acc) / (float)kf[i].duration_ms;
            return prev + (target - prev) * ease(t);
        }
        acc += (int32_t)kf[i].duration_ms;
        prev = target;
    }
    return prev;
}

static uint32_t total_duration_ms(const keyframe_t *kf)
{
    uint32_t total = 0;
    for (int i = 0; kf[i].duration_ms > 0; i++) total += kf[i].duration_ms;
    return total;
}

/* 角速度钳位：单 tick 最大变化量 */
static float slew_clamp(float cur, float target)
{
    float max_step = MAX_SLEW_DEG_S * TICK_MS / 1000.0f;
    if (target > cur + max_step) return cur + max_step;
    if (target < cur - max_step) return cur - max_step;
    return target;
}

static void ears_task(void *arg)
{
    (void)arg;
    ear_action_t action;
    int64_t powered_since_us = 0;   /* 本次连续通电的起点（动作链共享） */
    while (1) {
        if (xQueueReceive(s_action_queue, &action, portMAX_DELAY) != pdTRUE) {
            continue;
        }
        const keyframe_t *kf = keyframes_for(action);
        if (!kf) continue;

        if (!s_powered) {
            servo_power(true);
            powered_since_us = esp_timer_get_time();
        }
        s_moving = true;
        float from_l = s_cur_l, from_r = s_cur_r;
        uint32_t total_ms = total_duration_ms(kf);
        int64_t action_start = esp_timer_get_time();
        bool interrupted = false, power_capped = false;

        while (1) {
            int64_t now = esp_timer_get_time();
            /* 单次通电硬上限：连续动作链也共享同一窗口，堵转到限必断电 */
            if (now - powered_since_us > (int64_t)MAX_POWER_MS * 1000) {
                ESP_LOGW(TAG, "舵机通电达 %dms 硬上限，强制断电（堵转保护）",
                         MAX_POWER_MS);
                power_capped = true;
                break;
            }
            /* 新动作打断：从当前角度接续（不断电，通电窗口不重置） */
            if (uxQueueMessagesWaiting(s_action_queue) > 0) {
                interrupted = true;
                break;
            }
            int32_t elapsed_ms = (int32_t)((now - action_start) / 1000);
            /* 错峰：右耳轨迹整体滞后 STAGGER_MS，双启动峰值不叠加 */
            float target_l = eval_ear(kf, true, from_l, elapsed_ms);
            float target_r = eval_ear(kf, false, from_r,
                                      elapsed_ms - STAGGER_MS);
            xSemaphoreTake(s_lock, portMAX_DELAY);
            s_cur_l = slew_clamp(s_cur_l, target_l);
            s_cur_r = slew_clamp(s_cur_r, target_r);
            servo_write(s_cur_l, s_cur_r);
            xSemaphoreGive(s_lock);

            bool traj_done = elapsed_ms >= (int32_t)(total_ms + STAGGER_MS);
            float final_l = eval_ear(kf, true, from_l, INT32_MAX / 2);
            float final_r = eval_ear(kf, false, from_r, INT32_MAX / 2);
            bool settled = fabsf(s_cur_l - final_l) < 0.5f &&
                           fabsf(s_cur_r - final_r) < 0.5f;
            if (traj_done && settled) break;
            vTaskDelay(pdMS_TO_TICKS(TICK_MS));     /* 50Hz 更新 */
        }

        if (power_capped) {
            servo_power(false);
            s_moving = false;
            /* 冷却：防队列里下一个动作立即再上电把堵转续上 */
            vTaskDelay(pdMS_TO_TICKS(COOLDOWN_MS));
        } else if (!interrupted && uxQueueMessagesWaiting(s_action_queue) == 0) {
            /* 动作结束即断电（无保持通电）；队列里还有动作则无缝接续，
             * 但通电窗口继续累计、受 MAX_POWER_MS 硬上限约束。 */
            servo_power(false);
            s_moving = false;
        }
    }
}

esp_err_t ears_init(void)
{
    if (s_inited) return ESP_OK;
    s_lock = xSemaphoreCreateMutex();
    s_action_queue = xQueueCreate(4, sizeof(ear_action_t));
    if (!s_lock || !s_action_queue) return ESP_ERR_NO_MEM;

    /* SERVO_EN 初始断电 */
    gpio_config_t en_cfg = {
        .pin_bit_mask = 1ULL << PIN_SERVO_EN,
        .mode = GPIO_MODE_OUTPUT,
        .pull_up_en = GPIO_PULLUP_DISABLE,
        .pull_down_en = GPIO_PULLDOWN_ENABLE,
        .intr_type = GPIO_INTR_DISABLE,
    };
    ESP_ERROR_CHECK(gpio_config(&en_cfg));
    gpio_set_level(PIN_SERVO_EN, 0);

    /* LEDC 50Hz / 14bit 双通道 */
    ledc_timer_config_t timer = {
        .speed_mode = BOARD_LEDC_MODE, .timer_num = BOARD_LEDC_TIMER_SERVO,
        .duty_resolution = SERVO_PWM_RES, .freq_hz = SERVO_PWM_FREQ_HZ,
        .clk_cfg = LEDC_AUTO_CLK,
    };
    ESP_ERROR_CHECK(ledc_timer_config(&timer));
    servo_channels_config();

    /* 从 NVS 读中位偏移（无记录则 0）。NVS 需上层先 nvs_flash_init。 */
    nvs_handle_t nvs;
    if (nvs_open(NVS_NAMESPACE, NVS_READONLY, &nvs) == ESP_OK) {
        int32_t v;
        if (nvs_get_i32(nvs, "off_l_x10", &v) == ESP_OK) s_offset_l = v / 10.0f;
        if (nvs_get_i32(nvs, "off_r_x10", &v) == ESP_OK) s_offset_r = v / 10.0f;
        nvs_close(nvs);
    }
    ESP_LOGI(TAG, "舵机就绪（断电），中位偏移 L=%.1f R=%.1f 度", s_offset_l, s_offset_r);

    /* ears 任务：核 0，优先级 6，栈 4KB（05 文档任务表） */
    xTaskCreatePinnedToCore(ears_task, "ears", 4096, NULL, 6, NULL, 0);
    s_inited = true;
    return ESP_OK;
}

void ears_do(ear_action_t action)
{
    if (!s_inited || action == EAR_ACTION_NONE) return;
    /* 队列满则丢最旧，保证最新动作优先 */
    if (xQueueSend(s_action_queue, &action, 0) != pdTRUE) {
        ear_action_t junk;
        xQueueReceive(s_action_queue, &junk, 0);
        xQueueSend(s_action_queue, &action, 0);
    }
}

bool ears_is_moving(void) { return s_moving; }

void ears_get_angles(float *left_deg, float *right_deg)
{
    if (left_deg) *left_deg = s_cur_l;
    if (right_deg) *right_deg = s_cur_r;
}

esp_err_t ears_set_center_offset(float left_offset_deg, float right_offset_deg)
{
    if (left_offset_deg < -15 || left_offset_deg > 15 ||
        right_offset_deg < -15 || right_offset_deg > 15) {
        return ESP_ERR_INVALID_ARG;
    }
    s_offset_l = left_offset_deg;
    s_offset_r = right_offset_deg;
    nvs_handle_t nvs;
    esp_err_t err = nvs_open(NVS_NAMESPACE, NVS_READWRITE, &nvs);
    if (err != ESP_OK) return err;
    nvs_set_i32(nvs, "off_l_x10", (int32_t)lroundf(left_offset_deg * 10));
    nvs_set_i32(nvs, "off_r_x10", (int32_t)lroundf(right_offset_deg * 10));
    err = nvs_commit(nvs);
    nvs_close(nvs);
    if (s_powered) servo_write(s_cur_l, s_cur_r);   /* 立即生效便于标定观察 */
    return err;
}
