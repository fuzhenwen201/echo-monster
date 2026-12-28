/*
 * power.h —— 电池采样、电量估算、电源模式记录、状态 LED
 *
 * 依据：《05-固件方案.md》第 4.4 节（电池）与第 11 节（IP5306 轻载休眠应对）。
 * 硬件事实：GPIO1 ADC1，470k/470k 分压（电池电压 = ADC x2），100nF 滤波；
 * IP5306 负载 <45mA 约 32s 自动休眠关断 5V。状态 LED 脉冲只有约 1~2mA，
 * 不能重置休眠计时（旧版假保活已移除，2026-12-27 评审 P0-4）：本机靠
 * 整机常开负载（WiFi 不进 modem sleep、背光、灯效、CPU 常跑）维持在
 * 阈值之上，电流未上板实测；真保活需硬件假负载/KEY 模拟预留。
 */
#ifndef POWER_H
#define POWER_H

#include <stdbool.h>
#include <stdint.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

/* 电源模式记录（与状态机对应；仅记录，不产生负载，见文件头。
 * 枚举名保留 keepalive 是为兼容既有调用方，不代表有保活电流。） */
typedef enum {
    POWER_KEEPALIVE_OFF = 0, /* 活跃状态 */
    POWER_KEEPALIVE_IDLE,    /* IDLE 待机 */
    POWER_KEEPALIVE_SLEEP,   /* SLEEP：背光微光、灯灭，靠常开负载防休眠 */
} power_keepalive_mode_t;

typedef enum {
    POWER_EV_LOW_BATTERY = 0,   /* 电量 <15%（降背光/灯亮度、舵机减幅） */
    POWER_EV_CRITICAL_BATTERY,  /* 电量 <5% / 电压 <3.40V（提示充电进 SLEEP） */
    POWER_EV_BATTERY_OK,        /* 电量恢复到 >=20%（充电中） */
} power_event_t;

typedef void (*power_event_cb_t)(power_event_t ev, int percent, int mv, void *ctx);

/**
 * 初始化 ADC1(GPIO1) + eFuse 校准（adc_cali）、状态 LED(GPIO2)，
 * 启动电池采样任务（每 10s 采 16 次取中值）与状态 LED 任务。
 */
esp_err_t power_init(void);

/** 注册低电量事件回调（回调在 power 任务上下文，勿阻塞）。 */
void power_set_event_cb(power_event_cb_t cb, void *ctx);

/** power_set_event_cb 的别名（ctx=NULL）。 */
void power_register_cb(power_event_cb_t cb);

/** 最近一次电池电压 mV（未采样完成返回 -1）。 */
int power_battery_mv(void);
/** 最近一次电量百分比 0~100（电压曲线粗映射，未采样返回 -1）。 */
int power_battery_percent(void);
/** 立即采样一次并更新缓存，返回电压 mV（失败 -1）。 */
int power_battery_sample_now(void);

/**
 * 记录电源模式（状态机切换时调用）。不产生任何负载电流：
 * 防 IP5306 休眠靠整机常开负载，LED 脉冲保活是假的、已移除。
 */
void power_set_keepalive(power_keepalive_mode_t mode);
/** 当前记录的电源模式。 */
power_keepalive_mode_t power_keepalive_mode(void);

/** 状态 LED 常亮/熄灭。 */
void power_status_led(bool on);

/**
 * 状态 LED 闪码报错（如屏幕初始化失败）：闪烁 code 次后停 1s，重复 cycles 轮；
 * cycles=0 表示持续重复直到 power_status_led() 被调用。异步执行不阻塞。
 */
void power_status_led_blink_code(int code, int cycles);

#ifdef __cplusplus
}
#endif

#endif /* POWER_H */
