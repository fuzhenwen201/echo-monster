/*
 * leds.h —— WS2812B x4 氛围灯（led_strip 组件，RMT 驱动）
 *
 * 依据：《05-固件方案.md》第 4.4 节与第 8 节情绪色。
 * GPIO21，GRB 顺序，亮度上限 40%（电流约束 + IP5306 负载余量）。
 * 内部任务驱动动画，接口只设效果/颜色，不阻塞调用方。
 */
#ifndef LEDS_H
#define LEDS_H

#include <stdint.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    LEDS_EFFECT_OFF = 0,  /* 灭（SLEEP） */
    LEDS_EFFECT_BREATHE,  /* 慢呼吸（IDLE 待机） */
    LEDS_EFFECT_FLOW,     /* 流水（LISTEN 聆听） */
    LEDS_EFFECT_BLINK,    /* 闪烁（THINK 思考） */
    LEDS_EFFECT_SOLID,    /* 常亮指定颜色（情绪色，SPEAK） */
    LEDS_EFFECT_WARM,     /* 暖色呼吸（云端 led=warm） */
    LEDS_EFFECT_COOL,     /* 冷色呼吸（云端 led=cool / 配网蓝呼吸） */
    LEDS_EFFECT_RAINBOW,  /* 彩虹流动（云端 led=rainbow / 开心） */
} leds_effect_t;
typedef leds_effect_t led_effect_t;   /* 别名（app_state/cloud_ws 用此名） */
enum {
    LED_OFF = LEDS_EFFECT_OFF, LED_BREATHE = LEDS_EFFECT_BREATHE,
    LED_FLOW = LEDS_EFFECT_FLOW, LED_BLINK = LEDS_EFFECT_BLINK,
    LED_SOLID = LEDS_EFFECT_SOLID, LED_WARM = LEDS_EFFECT_WARM,
    LED_COOL = LEDS_EFFECT_COOL, LED_RAINBOW = LEDS_EFFECT_RAINBOW
};

/** 初始化 led_strip（RMT，GRB）与动画任务，初始熄灭。 */
esp_err_t leds_init(void);

/** 设置效果（使用各效果预设基础色：呼吸暖白/流水青/闪烁紫/warm 橙/cool 蓝）。 */
void leds_set_effect(leds_effect_t effect);

/** 设置效果并指定基础色（0~255，内部按 40% 上限缩放）。 */
void leds_set_effect_color(leds_effect_t effect, uint8_t r, uint8_t g, uint8_t b);

/** 常亮指定颜色（情绪色）。 */
void leds_set_color(uint8_t r, uint8_t g, uint8_t b);

/** 熄灭。 */
void leds_off(void);

#ifdef __cplusplus
}
#endif

#endif /* LEDS_H */
