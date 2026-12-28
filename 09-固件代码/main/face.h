/*
 * face.h —— ST7789 表情渲染（esp_lcd + PSRAM 帧缓冲自绘，无 LVGL）
 *
 * 依据：《05-固件方案.md》第 4.2 节（屏幕驱动）与第 8 节（表情动画）。
 * 所有表情参数化绘制，不用图片资源；face 任务 30fps 只重绘脏区（眼+嘴矩形）。
 */
#ifndef FACE_H
#define FACE_H

#include <stdbool.h>
#include <stdint.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

/* 情绪眼枚举：与云端 reply_meta.emotion 对应（05 文档 6.3/8 节），
 * FOCUS 为本地 LISTEN 状态专用（专注大眼）。未知枚举上层按 NEUTRAL 处理。 */
typedef enum {
    FACE_EMO_NEUTRAL = 0,
    FACE_EMO_HAPPY,      /* 弯月眼 + 嘴角上扬 */
    FACE_EMO_EXCITED,    /* 大圆眼 + 星星瞳孔 + 张口笑 */
    FACE_EMO_COMFORT,    /* 眼睑下垂 + 眉毛内高外低（安慰） */
    FACE_EMO_SAD,        /* 同 comfort 更垂 + 撇嘴 */
    FACE_EMO_SURPRISED,  /* 瞳孔缩小 + 嘴成 O */
    FACE_EMO_SLEEPY,     /* 眼皮 70% 垂 + 慢呼吸缩放 */
    FACE_EMO_DIZZY,      /* 螺旋/蚊香眼（被摇后约 1.5s） */
    FACE_EMO_LOVE,       /* 心形瞳孔（被长摸） */
    FACE_EMO_THINKING,   /* 瞳孔左右游移 + 头顶省略号 */
    FACE_EMO_FOCUS,      /* 专注大眼（LISTEN） */
    FACE_EMO_COUNT,
    /* 简写别名（与 app_state/cloud_ws 的调用约定一致） */
    FACE_NEUTRAL = FACE_EMO_NEUTRAL, FACE_HAPPY = FACE_EMO_HAPPY,
    FACE_EXCITED = FACE_EMO_EXCITED, FACE_COMFORT = FACE_EMO_COMFORT,
    FACE_SAD = FACE_EMO_SAD, FACE_SURPRISED = FACE_EMO_SURPRISED,
    FACE_SLEEPY = FACE_EMO_SLEEPY, FACE_DIZZY = FACE_EMO_DIZZY,
    FACE_LOVE = FACE_EMO_LOVE, FACE_THINKING = FACE_EMO_THINKING,
    FACE_FOCUS = FACE_EMO_FOCUS
} face_emotion_t;

/* 表情参数（05 文档第 8 节原样定义） */
typedef struct {
    float eye_open;         /* 0=闭眼 1=全睁 */
    float eye_w, eye_h;     /* 眼睛宽高（相对值，1.0 = 基准尺寸） */
    float pupil_dx, pupil_dy; /* 瞳孔偏移 -1..1 */
    float brow_angle;       /* 眉毛倾角（弧度，正 = 内高外低/忧伤） */
    float mouth_curve;      /* -1 撇嘴 .. 1 大笑 */
    float mouth_open;       /* 说话张口 0..1 */
    uint16_t bg, fg;        /* 背景/前景色 RGB565 */
} face_params_t;

/* RGB565 颜色构造（普通字节序数值；写帧缓冲时内部做字节交换适配 ST7789） */
#define FACE_RGB565(r, g, b) \
    ((uint16_t)((((r) & 0xF8) << 8) | (((g) & 0xFC) << 3) | ((b) >> 3)))

/**
 * 初始化 SPI 总线、ST7789 面板、背光 LEDC、PSRAM 帧缓冲，并启动 30fps 渲染任务。
 * 失败时返回错误码，调用方应降级（状态 LED 闪码报错），不要阻塞启动。
 */
esp_err_t face_init(void);

/** 切换情绪（150~300ms 缓动插值，先眨眼再变）；线程安全，可任意任务调用。 */
void face_set_emotion(face_emotion_t emo);

/** 设置说话口型 0..1（SPEAK 时按播放 RMS 每 40ms 更新，内部平滑系数 0.5）。 */
void face_set_mouth(float open01);

/** 设置瞳孔偏移 -1..1（待机东张西望 / 思考游移时上层也可直接驱动）。 */
void face_set_pupil(float dx, float dy);

/** 背光亮度 0~100（%）。夜间建议 20，SLEEP 建议 0~5。 */
void face_set_backlight(int pct);

/** 立即眨一次眼（double_blink=true 连眨两次，表示好奇/开心）。 */
void face_blink(bool double_blink);

/** 当前情绪（只读查询）。 */
face_emotion_t face_get_emotion(void);

#ifdef __cplusplus
}
#endif

#endif /* FACE_H */
