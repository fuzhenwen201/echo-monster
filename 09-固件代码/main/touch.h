/*
 * touch.h —— TTP223 摸头触摸（GPIO16 中断 + 消抖）
 *
 * 依据：《05-固件方案.md》第 4.4 节与第 10 节（配网/恢复出厂手势）。
 * 短摸 <600ms = 打招呼/唤醒；长摸 >=1.2s = 安抚；长摸 5s = 配网；
 * 长摸 10s = 恢复出厂；连摸 3 次 = 开心。启动忽略前 1s（TTP223 校准期）。
 */
#ifndef TOUCH_H
#define TOUCH_H

#include <stdint.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    TOUCH_EV_SHORT = 0,     /* 短摸 <600ms（松手时上报） */
    TOUCH_EV_LONG,          /* 长摸 >=1.2s（达到阈值即上报，不等松手） */
    TOUCH_EV_TRIPLE,        /* 1.5s 窗口内连摸 3 次短摸 */
    TOUCH_EV_PROVISION,     /* 长摸满 5s：进入配网（达到即上报） */
    TOUCH_EV_FACTORY_RESET, /* 长摸满 10s：恢复出厂（达到即上报） */
    TOUCH_EV_PRESS,         /* 按下（消抖后，可选用于即时眯眼反应） */
    TOUCH_EV_RELEASE,       /* 松开，附带本次持续时长 */
    TOUCH_EV_FACTORY = TOUCH_EV_FACTORY_RESET  /* 别名 */
} touch_event_t;

typedef void (*touch_event_cb_t)(touch_event_t ev, uint32_t duration_ms, void *ctx);

/** 初始化 GPIO16 双边沿中断 + 消抖任务。启动后 1s 内的触摸被忽略。 */
esp_err_t touch_init(void);

/** 注册事件回调（回调在 touch 任务上下文，勿阻塞）。 */
void touch_set_event_cb(touch_event_cb_t cb, void *ctx);

/** touch_set_event_cb 的别名（ctx=NULL）。 */
void touch_register_cb(touch_event_cb_t cb);

#ifdef __cplusplus
}
#endif

#endif /* TOUCH_H */
