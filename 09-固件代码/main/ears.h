/*
 * ears.h —— 双舵机耳朵（SG90 x2，LEDC 50Hz/14bit）
 *
 * 依据：《05-固件方案.md》第 4.4 节与第 9 节动作映射表。
 * 角度约定：耳朵竖直 = 90°（中位），前倾减小、后倒增大；钳位 35~145°，
 * 中位偏移存 NVS（每台装配后微调）。动作走 50Hz 插值序列，禁止一步跳变。
 * 电源：动作前 SERVO_EN(GPIO40)=1，动作结束立即先停 PWM 再断电（无保持）。
 * 降峰：右耳轨迹滞后左耳 150ms 错峰启动、角速度钳 200°/s、flap/wiggle
 * 限幅、单次通电硬上限 1.2s 到限断电冷却 400ms（2026-12-27 评审 P0-2）。
 */
#ifndef EARS_H
#define EARS_H

#include <stdbool.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

/* 耳动作枚举：与云端 reply_meta.ear_action 对应（05 文档 6.3/9 节） */
typedef enum {
    EAR_ACTION_NONE = 0,
    EAR_ACTION_PERK,        /* 竖起：左 90->70、右 90->110，200ms 到位保持（聆听） */
    EAR_ACTION_DROOP_SLOW,  /* 耷拉：左->130、右->50，800ms 缓降（安慰/困） */
    EAR_ACTION_WIGGLE,      /* 抖动：90±8° 反相，小幅约 0.88s（开心/被摸） */
    EAR_ACTION_FLAP_HAPPY,  /* 扑扇：75<->105° 反相，2 周期约 1.04s（兴奋） */
    EAR_ACTION_TILT_LEFT,   /* 歪头左：一侧竖一侧倒，400ms（好奇） */
    EAR_ACTION_TILT_RIGHT,  /* 歪头右 */
    EAR_ACTION_SLEEP_FOLD,  /* 睡觉收耳：左->140、右->40，1.0s 缓慢 */
    EAR_ACTION_CENTER,      /* 回中位 90/90（本地用，云端不下发） */
    /* 简写别名（与 app_state/cloud_ws 的调用约定一致） */
    EAR_NONE = EAR_ACTION_NONE, EAR_PERK = EAR_ACTION_PERK,
    EAR_DROOP_SLOW = EAR_ACTION_DROOP_SLOW, EAR_WIGGLE = EAR_ACTION_WIGGLE,
    EAR_FLAP_HAPPY = EAR_ACTION_FLAP_HAPPY, EAR_TILT_LEFT = EAR_ACTION_TILT_LEFT,
    EAR_TILT_RIGHT = EAR_ACTION_TILT_RIGHT, EAR_SLEEP_FOLD = EAR_ACTION_SLEEP_FOLD
} ear_action_t;

/**
 * 初始化 LEDC 双通道、SERVO_EN（初始断电）、从 NVS 读中位偏移，启动插值任务。
 * 不自动上电动作；上层需要时 ears_do(EAR_ACTION_CENTER) 短暂使能回中。
 */
esp_err_t ears_init(void);

/**
 * 执行耳动作（异步）：新动作打断旧动作时从当前角度插值，不回中位。
 * 单次通电硬上限 1.2s 强制断电+冷却（堵转保护）；动作结束即断电。
 */
void ears_do(ear_action_t action);

/** 是否正在动作（通电动作期间返回 true，断电后 false）。 */
bool ears_is_moving(void);

/** 当前左右耳角度（度，钳位后）。 */
void ears_get_angles(float *left_deg, float *right_deg);

/**
 * 标定中位偏移（度，左右独立，建议范围 ±15），写入 NVS 持久化。
 * 装配后耳朵不正时用串口命令/工厂模式调用。
 */
esp_err_t ears_set_center_offset(float left_offset_deg, float right_offset_deg);

#ifdef __cplusplus
}
#endif

#endif /* EARS_H */
