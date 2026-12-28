/*
 * leds.c —— WS2812B x4 氛围灯实现（led_strip 组件，RMT 驱动）
 *
 * 依据：《05-固件方案.md》4.4 节：GPIO21、GRB 顺序、亮度上限 40%。
 * 效果：呼吸（待机）、流水（聆听）、闪烁（思考）、情绪色（说话）、
 * warm/cool/rainbow（云端 led 字段）。内部任务 30fps 驱动动画。
 * 依赖组件：espressif/led_strip ^2.5（main/idf_component.yml）。
 */
#include "leds.h"
#include "board.h"

#include <math.h>
#include <string.h>

#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "led_strip.h"

static const char *TAG = "leds";

static led_strip_handle_t s_strip;
static SemaphoreHandle_t s_lock;
static leds_effect_t s_effect = LEDS_EFFECT_OFF;
static uint8_t s_r, s_g, s_b;           /* 基础色 */
static bool s_inited;

/* 亮度上限缩放：40%（4 颗全亮电流数百 mA，且给 IP5306 负载留余量） */
static inline uint8_t scale(uint8_t v, float level01)
{
    float f = (float)v * level01 * (LED_BRIGHTNESS_MAX_PCT / 100.0f);
    return (uint8_t)(f > 255 ? 255 : f);
}

static void set_all(uint8_t r, uint8_t g, uint8_t b, float level)
{
    for (int i = 0; i < LED_STRIP_COUNT; i++) {
        led_strip_set_pixel(s_strip, i, scale(r, level), scale(g, level), scale(b, level));
    }
}

/* HSV->RGB（rainbow 用），h 0~360，s/v 0~1 */
static void hsv_to_rgb(float h, float s, float v, uint8_t *r, uint8_t *g, uint8_t *b)
{
    float c = v * s;
    float x = c * (1.0f - fabsf(fmodf(h / 60.0f, 2.0f) - 1.0f));
    float m = v - c, rr = 0, gg = 0, bb = 0;
    if (h < 60)       { rr = c; gg = x; }
    else if (h < 120) { rr = x; gg = c; }
    else if (h < 180) { gg = c; bb = x; }
    else if (h < 240) { gg = x; bb = c; }
    else if (h < 300) { rr = x; bb = c; }
    else              { rr = c; bb = x; }
    *r = (uint8_t)((rr + m) * 255);
    *g = (uint8_t)((gg + m) * 255);
    *b = (uint8_t)((bb + m) * 255);
}

static void leds_task(void *arg)
{
    (void)arg;
    while (1) {
        int64_t now_ms = esp_timer_get_time() / 1000;
        xSemaphoreTake(s_lock, portMAX_DELAY);
        leds_effect_t effect = s_effect;
        uint8_t r = s_r, g = s_g, b = s_b;
        xSemaphoreGive(s_lock);

        switch (effect) {
        case LEDS_EFFECT_OFF:
            led_strip_clear(s_strip);
            break;
        case LEDS_EFFECT_SOLID:
            set_all(r, g, b, 1.0f);
            break;
        case LEDS_EFFECT_BREATHE:
        case LEDS_EFFECT_WARM:
        case LEDS_EFFECT_COOL: {
            /* 呼吸：4s 周期正弦，亮度 8%~100%（不全灭；灯电流是常开负载的一部分，但单靠它跨不过 IP5306 45mA 阈值） */
            float ph = (float)(now_ms % 4000) / 4000.0f * 2.0f * (float)M_PI;
            float level = 0.08f + 0.92f * (0.5f - 0.5f * cosf(ph));
            uint8_t rr = r, gg = g, bb = b;
            if (effect == LEDS_EFFECT_WARM) { rr = 255; gg = 150; bb = 60; }
            if (effect == LEDS_EFFECT_COOL) { rr = 60; gg = 140; bb = 255; }
            set_all(rr, gg, bb, level);
            break;
        }
        case LEDS_EFFECT_FLOW: {
            /* 流水：亮点沿 4 颗灯移动，尾部渐暗（聆听） */
            float pos = (float)(now_ms % 1200) / 1200.0f * LED_STRIP_COUNT;
            for (int i = 0; i < LED_STRIP_COUNT; i++) {
                float d = fabsf(pos - i);
                if (d > LED_STRIP_COUNT / 2.0f) d = LED_STRIP_COUNT - d;
                float level = d < 1.0f ? 1.0f - d * 0.75f : 0.08f;
                led_strip_set_pixel(s_strip, i,
                                    scale(r, level), scale(g, level), scale(b, level));
            }
            break;
        }
        case LEDS_EFFECT_BLINK: {
            /* 闪烁：600ms 周期，50% 占空，柔和边沿（思考） */
            float ph = (float)(now_ms % 600) / 600.0f;
            float level = ph < 0.5f ? 1.0f : 0.05f;
            set_all(r, g, b, level);
            break;
        }
        case LEDS_EFFECT_RAINBOW: {
            float base_hue = fmodf((float)now_ms * 0.06f, 360.0f);
            for (int i = 0; i < LED_STRIP_COUNT; i++) {
                uint8_t rr, gg, bb;
                hsv_to_rgb(fmodf(base_hue + i * 45.0f, 360.0f), 0.85f, 1.0f, &rr, &gg, &bb);
                led_strip_set_pixel(s_strip, i, scale(rr, 1), scale(gg, 1), scale(bb, 1));
            }
            break;
        }
        }
        led_strip_refresh(s_strip);
        vTaskDelay(pdMS_TO_TICKS(33));      /* 30fps 动画 */
    }
}

esp_err_t leds_init(void)
{
    if (s_inited) return ESP_OK;
    s_lock = xSemaphoreCreateMutex();
    if (!s_lock) return ESP_ERR_NO_MEM;

    led_strip_config_t strip_cfg = {
        .strip_gpio_num = PIN_LED_DATA,
        .max_leds = LED_STRIP_COUNT,
        .led_model = LED_MODEL_WS2812,
        .led_pixel_format = LED_PIXEL_FORMAT_GRB,  /* led_strip 2.5.x 字段名（3.x 才叫 color_component_format），2026-12-27 真编译修复 */
        .flags.invert_out = false,
    };
    led_strip_rmt_config_t rmt_cfg = {
        .clk_src = RMT_CLK_SRC_DEFAULT,
        .resolution_hz = 10 * 1000 * 1000,  /* 10MHz，WS2812B 时序分辨率 */
        .mem_block_symbols = 64,
        .flags.with_dma = false,
    };
    ESP_ERROR_CHECK(led_strip_new_rmt_device(&strip_cfg, &rmt_cfg, &s_strip));
    led_strip_clear(s_strip);

    xTaskCreatePinnedToCore(leds_task, "leds", 4096, NULL, 4, NULL, 0);
    s_inited = true;
    ESP_LOGI(TAG, "WS2812B x%d 就绪（GRB，亮度上限 %d%%）",
             LED_STRIP_COUNT, LED_BRIGHTNESS_MAX_PCT);
    return ESP_OK;
}

void leds_set_effect_color(leds_effect_t effect, uint8_t r, uint8_t g, uint8_t b)
{
    if (!s_inited) return;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    s_effect = effect;
    s_r = r; s_g = g; s_b = b;
    xSemaphoreGive(s_lock);
}

void leds_set_effect(leds_effect_t effect)
{
    /* 各效果预设基础色 */
    switch (effect) {
    case LEDS_EFFECT_FLOW:  leds_set_effect_color(effect, 60, 200, 255); break;  /* 青 */
    case LEDS_EFFECT_BLINK: leds_set_effect_color(effect, 180, 120, 255); break; /* 紫 */
    default:                leds_set_effect_color(effect, 255, 190, 130); break; /* 暖白 */
    }
}

void leds_set_color(uint8_t r, uint8_t g, uint8_t b)
{
    leds_set_effect_color(LEDS_EFFECT_SOLID, r, g, b);
}

void leds_off(void)
{
    leds_set_effect_color(LEDS_EFFECT_OFF, 0, 0, 0);
}
