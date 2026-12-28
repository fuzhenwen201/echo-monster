/*
 * face.c —— ST7789 表情渲染实现
 *
 * 依据：《05-固件方案.md》4.2（esp_lcd + SPI 40MHz + invert_color + 背光 LEDC）
 *       与第 8 节（PSRAM 帧缓冲 RGB565、参数化表情、眨眼、30fps 脏区刷新）。
 * 绘制全部用自写图元（填充圆/椭圆/弧/线段/圆角矩形），不引入 LVGL。
 *
 * 坐标构图（240x320 竖屏）：双眼中心 (62,128)/(178,128)，嘴中心 (120,222)，
 * 眉毛在眼上方约 52px，思考省略号在头顶 y=44。脏区取 x[16,224) y[28,272)。
 *
 * 上板验证点：invert_color 若发白/发黑需翻转；RGB 顺序若红蓝互换改
 * rgb_ele_order 为 BGR；帧缓冲字节序若颜色整体异常，检查 swap16()。
 */
#include "face.h"
#include "board.h"

#include <math.h>
#include <stdlib.h>
#include <string.h>

#include "driver/ledc.h"
#include "driver/spi_master.h"
#include "esp_heap_caps.h"
#include "esp_lcd_panel_io.h"
#include "esp_lcd_panel_ops.h"
#include "esp_lcd_panel_st7789.h"
#include "esp_log.h"
#include "esp_random.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"

static const char *TAG = "face";

/* ---------------- 几何常量 ---------------- */
#define EYE_CX_L     62
#define EYE_CX_R     178
#define EYE_CY       128
#define EYE_BASE_W   34     /* eye_w=1 时的眼睛半宽 px */
#define EYE_BASE_H   42     /* eye_h=1 时的眼睛半高 px */
#define MOUTH_CX     120
#define MOUTH_CY     222
#define DIRTY_X0     16
#define DIRTY_Y0     28
#define DIRTY_X1     224
#define DIRTY_Y1     272
#define FRAME_MS     33     /* 30fps */

/* 常用色（普通 RGB565 值，写入帧缓冲时字节交换） */
#define COL_BG       FACE_RGB565(24, 22, 38)     /* 深紫蓝底 */
#define COL_FG       FACE_RGB565(255, 244, 214)  /* 奶白前景 */
#define COL_PINK     FACE_RGB565(255, 150, 170)  /* 腮红/爱心 */
#define COL_DARK     FACE_RGB565(30, 26, 40)     /* 瞳孔 */

/* ---------------- 状态 ---------------- */
static esp_lcd_panel_handle_t s_panel;
static uint16_t *s_fb;              /* PSRAM 全屏帧缓冲 240x320x2=150KB */
static uint16_t *s_dirty_buf;       /* 脏区推屏暂存（连续内存） */
static SemaphoreHandle_t s_lock;
static bool s_inited;

static face_emotion_t s_emotion = FACE_EMO_NEUTRAL;
static face_params_t s_cur;         /* 当前参数（插值中） */
static face_params_t s_tgt;         /* 目标参数 */
static float s_mouth_target;        /* 口型目标（平滑后写入 s_cur.mouth_open） */
static float s_pupil_user_dx, s_pupil_user_dy;
static bool s_pupil_user_set;

/* 眨眼状态机 */
static int64_t s_next_blink_us;
static int64_t s_blink_start_us = -1;
static int s_blink_repeat;          /* 还要连眨几次 */
#define BLINK_DURATION_US 120000    /* 120ms 内 1->0->1（正弦） */

/* ---------------- 工具 ---------------- */
static inline uint16_t swap16(uint16_t v) { return (uint16_t)((v << 8) | (v >> 8)); }
static inline float clampf(float v, float lo, float hi)
{
    return v < lo ? lo : (v > hi ? hi : v);
}
static inline float lerpf(float a, float b, float t) { return a + (b - a) * t; }

/* ---------------- 图元（全部裁剪到屏幕内，颜色入参为普通 RGB565） ---------------- */
static inline void put_px(int x, int y, uint16_t color)
{
    if (x < 0 || x >= LCD_WIDTH || y < 0 || y >= LCD_HEIGHT) return;
    s_fb[y * LCD_WIDTH + x] = swap16(color);
}

static void fill_rect(int x0, int y0, int x1, int y1, uint16_t color)
{
    if (x0 < 0) x0 = 0;
    if (y0 < 0) y0 = 0;
    if (x1 > LCD_WIDTH) x1 = LCD_WIDTH;
    if (y1 > LCD_HEIGHT) y1 = LCD_HEIGHT;
    uint16_t c = swap16(color);
    for (int y = y0; y < y1; y++) {
        uint16_t *row = &s_fb[y * LCD_WIDTH];
        for (int x = x0; x < x1; x++) row[x] = c;
    }
}

/* 填充椭圆：逐行扫描，按椭圆方程算半宽 */
static void fill_ellipse(int cx, int cy, int rx, int ry, uint16_t color)
{
    if (rx <= 0 || ry <= 0) return;
    uint16_t c = swap16(color);
    for (int dy = -ry; dy <= ry; dy++) {
        int y = cy + dy;
        if (y < 0 || y >= LCD_HEIGHT) continue;
        float t = 1.0f - (float)(dy * dy) / (float)(ry * ry);
        int half = (int)(rx * sqrtf(t < 0 ? 0 : t));
        int x0 = cx - half, x1 = cx + half;
        if (x0 < 0) x0 = 0;
        if (x1 >= LCD_WIDTH) x1 = LCD_WIDTH - 1;
        uint16_t *row = &s_fb[y * LCD_WIDTH];
        for (int x = x0; x <= x1; x++) row[x] = c;
    }
}

static void fill_circle(int cx, int cy, int r, uint16_t color)
{
    fill_ellipse(cx, cy, r, r, color);
}

/* 粗线段：沿线插值盖圆刷 */
static void draw_line(int x0, int y0, int x1, int y1, int thick, uint16_t color)
{
    int dx = x1 - x0, dy = y1 - y0;
    int steps = abs(dx) > abs(dy) ? abs(dx) : abs(dy);
    if (steps == 0) steps = 1;
    for (int i = 0; i <= steps; i++) {
        int x = x0 + dx * i / steps;
        int y = y0 + dy * i / steps;
        fill_circle(x, y, thick / 2, color);
    }
}

/* 椭圆弧：角度 deg，0=正右，顺时针为正（屏幕 y 向下）。thick 为线宽 */
static void draw_arc(int cx, int cy, int rx, int ry,
                     float deg0, float deg1, int thick, uint16_t color)
{
    float span = deg1 - deg0;
    int steps = (int)(fabsf(span) * 1.5f) + 8;
    for (int i = 0; i <= steps; i++) {
        float a = (deg0 + span * i / steps) * (float)M_PI / 180.0f;
        int x = cx + (int)lroundf(cosf(a) * rx);
        int y = cy + (int)lroundf(sinf(a) * ry);
        fill_circle(x, y, thick / 2, color);
    }
}

/* 心形：两圆 + 下三角（逐行宽度线性收窄） */
static void fill_heart(int cx, int cy, int size, uint16_t color)
{
    int r = size / 2;
    fill_circle(cx - r, cy - r / 2, r, color);
    fill_circle(cx + r, cy - r / 2, r, color);
    for (int dy = 0; dy <= size; dy++) {
        int half = (int)((float)size * (1.0f - (float)dy / (float)size));
        fill_rect(cx - half, cy - r / 2 + dy, cx + half, cy - r / 2 + dy + 1, color);
    }
}

/* 五角星（excited 星星瞳孔）：中心圆 + 5 个尖角小圆近似 */
static void fill_star(int cx, int cy, int r, uint16_t color)
{
    fill_circle(cx, cy, r * 2 / 3, color);
    for (int i = 0; i < 5; i++) {
        float a = (-90.0f + i * 72.0f) * (float)M_PI / 180.0f;
        fill_circle(cx + (int)lroundf(cosf(a) * r),
                    cy + (int)lroundf(sinf(a) * r), r / 3 + 1, color);
    }
}

/* 螺旋（dizzy 蚊香眼）：阿基米德螺旋，phase 随时间旋转 */
static void draw_spiral(int cx, int cy, int r_max, float phase, uint16_t color)
{
    for (float t = 0; t < 4.5f * (float)M_PI; t += 0.12f) {
        float r = r_max * t / (4.5f * (float)M_PI);
        int x = cx + (int)lroundf(cosf(t + phase) * r);
        int y = cy + (int)lroundf(sin(t + phase) * r);
        fill_circle(x, y, 3, color);
    }
}

/* ---------------- 情绪 -> 目标参数（05 文档第 8 节映射） ---------------- */
static face_params_t params_for(face_emotion_t emo)
{
    face_params_t p = {
        .eye_open = 1.0f, .eye_w = 1.0f, .eye_h = 1.0f,
        .pupil_dx = 0, .pupil_dy = 0, .brow_angle = 0,
        .mouth_curve = 0.15f, .mouth_open = 0,
        .bg = COL_BG, .fg = COL_FG,
    };
    switch (emo) {
    case FACE_EMO_HAPPY:     /* 弯月眼在绘制层特判，这里给嘴角上扬 */
        p.mouth_curve = 0.8f; p.eye_h = 0.85f; break;
    case FACE_EMO_EXCITED:   /* 大圆眼 + 张口笑 */
        p.eye_w = 1.15f; p.eye_h = 1.15f; p.mouth_curve = 1.0f; p.mouth_open = 0.45f; break;
    case FACE_EMO_COMFORT:   /* 眼睑下垂 40% + 眉内高外低 */
        p.eye_open = 0.6f; p.brow_angle = 0.35f; p.mouth_curve = 0.25f; break;
    case FACE_EMO_SAD:
        p.eye_open = 0.55f; p.brow_angle = 0.5f; p.mouth_curve = -0.6f; p.pupil_dy = 0.4f; break;
    case FACE_EMO_SURPRISED: /* 瞳孔缩小绘制层特判 + 嘴 O */
        p.eye_w = 1.1f; p.eye_h = 1.2f; p.brow_angle = -0.25f;
        p.mouth_curve = 0; p.mouth_open = 0.7f; break;
    case FACE_EMO_SLEEPY:    /* 眼皮 70% 垂 */
        p.eye_open = 0.3f; p.mouth_curve = 0.05f; break;
    case FACE_EMO_DIZZY:
        p.mouth_curve = -0.3f; p.mouth_open = 0.25f; break;
    case FACE_EMO_LOVE:
        p.mouth_curve = 0.9f; p.eye_h = 0.9f; break;
    case FACE_EMO_THINKING:
        p.eye_open = 0.85f; p.brow_angle = -0.15f; p.mouth_curve = -0.1f; p.pupil_dy = -0.5f; break;
    case FACE_EMO_FOCUS:     /* 专注大眼 */
        p.eye_w = 1.1f; p.eye_h = 1.15f; p.mouth_curve = 0.1f; break;
    default:                 /* NEUTRAL */
        break;
    }
    return p;
}

/* ---------------- 单眼绘制 ---------------- */
static void draw_eye(int cx, int cy, bool is_left, const face_params_t *p,
                     float blink_open, int64_t now_us)
{
    int rx = (int)(EYE_BASE_W * p->eye_w);
    int ry = (int)(EYE_BASE_H * p->eye_h);
    float open = clampf(p->eye_open * blink_open, 0.0f, 1.0f);

    /* 眉毛：倾角 brow_angle 正 = 内高外低（忧伤），左右镜像 */
    int brow_y = cy - ry - 16;
    int inner_x = is_left ? cx + rx - 4 : cx - rx + 4;
    int outer_x = is_left ? cx - rx + 4 : cx + rx - 4;
    int lift = (int)(tanf(p->brow_angle) * rx);
    draw_line(outer_x, brow_y + lift, inner_x, brow_y - lift, 7, p->fg);

    if (s_emotion == FACE_EMO_HAPPY && blink_open > 0.5f) {
        /* 弯月眼：上弦弧（∩ 形） */
        draw_arc(cx, cy + 6, rx, ry * 2 / 3, 180, 360, 9, p->fg);
        return;
    }
    if (open < 0.08f) {
        /* 闭眼：一条微弯的线 */
        draw_arc(cx, cy - 8, rx, 18, 25, 155, 7, p->fg);
        return;
    }
    if (s_emotion == FACE_EMO_DIZZY) {
        float phase = (float)(now_us / 1000) * 0.006f;
        draw_spiral(cx, cy, rx - 2, is_left ? phase : -phase, p->fg);
        return;
    }

    /* 眼白（前景色椭圆），eye_open 压扁高度模拟眼睑 */
    int ry_open = (int)(ry * (0.25f + 0.75f * open));
    fill_ellipse(cx, cy, rx, ry_open, p->fg);

    /* 瞳孔位置：偏移范围受眼眶约束 */
    int px = cx + (int)(p->pupil_dx * rx * 0.45f);
    int py = cy + (int)(p->pupil_dy * ry_open * 0.45f);
    int pr = rx * 42 / 100;
    if (s_emotion == FACE_EMO_SURPRISED) pr = rx * 24 / 100;  /* 瞳孔缩小 */

    if (s_emotion == FACE_EMO_LOVE) {
        fill_heart(px, py, pr, COL_PINK);
    } else if (s_emotion == FACE_EMO_EXCITED) {
        fill_circle(px, py, pr, COL_DARK);
        fill_star(px, py, pr * 3 / 4, FACE_RGB565(255, 210, 60));
    } else {
        fill_circle(px, py, pr, COL_DARK);
        fill_circle(px - pr / 3, py - pr / 3, pr / 4 + 1, FACE_RGB565(255, 255, 255)); /* 高光 */
    }

    /* 眼睑下垂遮盖：用背景色盖住眼白上部（comfort/sad/sleepy） */
    if (open < 0.98f) {
        int lid_h = (int)(ry * 2 * (1.0f - open) * 0.55f);
        fill_rect(cx - rx - 2, cy - ry - 2, cx + rx + 2, cy - ry + lid_h, p->bg);
        /* 睫毛线 */
        draw_line(cx - rx + 4, cy - ry + lid_h, cx + rx - 4, cy - ry + lid_h, 5, p->fg);
    }
}

/* ---------------- 嘴绘制 ---------------- */
static void draw_mouth(const face_params_t *p)
{
    float open = clampf(p->mouth_open, 0.0f, 1.0f);
    float curve = clampf(p->mouth_curve, -1.0f, 1.0f);

    if (s_emotion == FACE_EMO_SURPRISED && open > 0.3f) {
        /* O 形嘴 */
        fill_ellipse(MOUTH_CX, MOUTH_CY, 16, 20, p->fg);
        fill_ellipse(MOUTH_CX, MOUTH_CY, 10, 14, COL_DARK);
        return;
    }
    if (open > 0.06f) {
        /* 张口：椭圆口腔 + 舌头，宽度随笑意 */
        int rx = 26 + (int)(curve * 14);
        int ry = 6 + (int)(open * 30);
        fill_ellipse(MOUTH_CX, MOUTH_CY, rx, ry, COL_DARK);
        fill_ellipse(MOUTH_CX, MOUTH_CY + ry / 2, rx * 2 / 3, ry / 2 + 1, COL_PINK);
        /* 嘴角弧线包边 */
        draw_arc(MOUTH_CX, MOUTH_CY - ry / 2, rx, ry, 15, 165, 5, p->fg);
        return;
    }
    /* 闭口：弧线，curve 正 = 微笑（∪），负 = 撇嘴（∩） */
    int rx = 30 + (int)(fabsf(curve) * 14);
    int ry = 8 + (int)(fabsf(curve) * 20);
    if (curve >= 0) {
        draw_arc(MOUTH_CX, MOUTH_CY - ry / 2, rx, ry, 20, 160, 7, p->fg);
    } else {
        draw_arc(MOUTH_CX, MOUTH_CY + ry / 2, rx, ry, 200, 340, 7, p->fg);
    }
}

/* ---------------- 一帧渲染 ---------------- */
static void render_frame(int64_t now_us, float blink_open)
{
    face_params_t p = s_cur;

    /* 思考：瞳孔左右游移（除非上层手动指定瞳孔） */
    if (s_emotion == FACE_EMO_THINKING && !s_pupil_user_set) {
        p.pupil_dx = sinf((float)(now_us / 1000) * 0.004f) * 0.8f;
    }
    /* 睡觉：慢呼吸缩放（eye_h 微幅起伏） */
    if (s_emotion == FACE_EMO_SLEEPY) {
        p.eye_h *= 1.0f + sinf((float)(now_us / 1000) * 0.0016f) * 0.05f;
    }

    fill_rect(0, 0, LCD_WIDTH, LCD_HEIGHT, p.bg);

    /* 腮红（happy/love/excited 更明显） */
    if (s_emotion == FACE_EMO_HAPPY || s_emotion == FACE_EMO_LOVE ||
        s_emotion == FACE_EMO_EXCITED || s_emotion == FACE_EMO_NEUTRAL) {
        fill_ellipse(38, 196, 18, 10, COL_PINK);
        fill_ellipse(202, 196, 18, 10, COL_PINK);
    }

    draw_eye(EYE_CX_L, EYE_CY, true, &p, blink_open, now_us);
    draw_eye(EYE_CX_R, EYE_CY, false, &p, blink_open, now_us);
    draw_mouth(&p);

    /* 思考省略号：三点依次点亮 */
    if (s_emotion == FACE_EMO_THINKING) {
        int phase = (int)((now_us / 350000) % 4);
        for (int i = 0; i < 3; i++) {
            if (i < phase) fill_circle(96 + i * 24, 44, 6, p.fg);
        }
    }
    /* 睡觉 Zzz：两个小 Z（线段拼）缓慢上浮 */
    if (s_emotion == FACE_EMO_SLEEPY) {
        int rise = (int)((now_us / 900000) % 3) * 4;
        int zx = 196, zy = 66 - rise;
        draw_line(zx - 8, zy - 8, zx + 8, zy - 8, 4, p.fg);
        draw_line(zx + 8, zy - 8, zx - 8, zy + 8, 4, p.fg);
        draw_line(zx - 8, zy + 8, zx + 8, zy + 8, 4, p.fg);
    }
}

/* 脏区推屏：帧缓冲行跨度 != 脏区宽度，先拷到连续暂存再 draw_bitmap */
static void flush_dirty(void)
{
    int w = DIRTY_X1 - DIRTY_X0, h = DIRTY_Y1 - DIRTY_Y0;
    for (int y = 0; y < h; y++) {
        memcpy(&s_dirty_buf[y * w],
               &s_fb[(DIRTY_Y0 + y) * LCD_WIDTH + DIRTY_X0],
               w * sizeof(uint16_t));
    }
    esp_lcd_panel_draw_bitmap(s_panel, DIRTY_X0, DIRTY_Y0, DIRTY_X1, DIRTY_Y1, s_dirty_buf);
}

static void flush_full(void)
{
    esp_lcd_panel_draw_bitmap(s_panel, 0, 0, LCD_WIDTH, LCD_HEIGHT, s_fb);
}

/* ---------------- 渲染任务 30fps ---------------- */
static void face_task(void *arg)
{
    (void)arg;
    bool first = true;
    int64_t last_us = esp_timer_get_time();
    s_next_blink_us = last_us + 2000000;

    while (1) {
        int64_t now = esp_timer_get_time();
        float dt_ms = (float)(now - last_us) / 1000.0f;
        last_us = now;

        xSemaphoreTake(s_lock, portMAX_DELAY);

        /* 参数插值：约 200ms 缓动到位（时间常数 70ms 的一阶低通） */
        float k = 1.0f - expf(-dt_ms / 70.0f);
        s_cur.eye_open   = lerpf(s_cur.eye_open,   s_tgt.eye_open, k);
        s_cur.eye_w      = lerpf(s_cur.eye_w,      s_tgt.eye_w, k);
        s_cur.eye_h      = lerpf(s_cur.eye_h,      s_tgt.eye_h, k);
        s_cur.brow_angle = lerpf(s_cur.brow_angle, s_tgt.brow_angle, k);
        s_cur.mouth_curve= lerpf(s_cur.mouth_curve,s_tgt.mouth_curve, k);
        s_cur.bg = s_tgt.bg;
        s_cur.fg = s_tgt.fg;
        /* 瞳孔：上层指定优先，否则跟随情绪目标 */
        float pdx = s_pupil_user_set ? s_pupil_user_dx : s_tgt.pupil_dx;
        float pdy = s_pupil_user_set ? s_pupil_user_dy : s_tgt.pupil_dy;
        s_cur.pupil_dx = lerpf(s_cur.pupil_dx, pdx, k);
        s_cur.pupil_dy = lerpf(s_cur.pupil_dy, pdy, k);
        /* 口型：说话 RMS 驱动优先，平滑系数约 0.5/帧；无口型输入时回落情绪默认 */
        float mouth_tgt = fmaxf(s_mouth_target, s_tgt.mouth_open * (s_mouth_target > 0.01f ? 0 : 1));
        s_cur.mouth_open = lerpf(s_cur.mouth_open, mouth_tgt, 0.5f);

        /* 眨眼状态机：待机每 2.5~5s 随机眨一次（sleepy/dizzy 不眨） */
        float blink_open = 1.0f;
        if (s_blink_start_us >= 0) {
            float t = (float)(now - s_blink_start_us) / BLINK_DURATION_US;
            if (t >= 1.0f) {
                s_blink_start_us = -1;
                if (s_blink_repeat > 0) {   /* 双眨 */
                    s_blink_repeat--;
                    s_blink_start_us = now + 90000;
                }
                s_next_blink_us = now + 2500000 + (esp_random() % 2500000);
            } else if (t >= 0) {
                blink_open = fabsf(cosf(t * (float)M_PI));  /* 1->0->1 正弦形 */
            }
        } else if (now >= s_next_blink_us &&
                   s_emotion != FACE_EMO_SLEEPY && s_emotion != FACE_EMO_DIZZY) {
            s_blink_start_us = now;
        }

        render_frame(now, blink_open);
        xSemaphoreGive(s_lock);

        if (first) { flush_full(); first = false; }
        else flush_dirty();

        vTaskDelay(pdMS_TO_TICKS(FRAME_MS));
    }
}

/* ---------------- 对外接口 ---------------- */
esp_err_t face_init(void)
{
    if (s_inited) return ESP_OK;
    s_lock = xSemaphoreCreateMutex();
    if (!s_lock) return ESP_ERR_NO_MEM;

    /* SPI 总线（只写无 MISO） */
    spi_bus_config_t bus = {
        .mosi_io_num = PIN_LCD_MOSI, .miso_io_num = -1,
        .sclk_io_num = PIN_LCD_SCLK, .quadwp_io_num = -1, .quadhd_io_num = -1,
        .max_transfer_sz = LCD_WIDTH * LCD_HEIGHT * 2,
    };
    ESP_ERROR_CHECK(spi_bus_initialize(SPI2_HOST, &bus, SPI_DMA_CH_AUTO));

    esp_lcd_panel_io_handle_t io = NULL;
    esp_lcd_panel_io_spi_config_t io_cfg = {
        .dc_gpio_num = PIN_LCD_DC, .cs_gpio_num = PIN_LCD_CS,
        .pclk_hz = LCD_SPI_CLOCK_HZ,
        .lcd_cmd_bits = 8, .lcd_param_bits = 8,
        .spi_mode = 0, .trans_queue_depth = 10,
    };
    ESP_ERROR_CHECK(esp_lcd_new_panel_io_spi(SPI2_HOST, &io_cfg, &io));

    esp_lcd_panel_dev_config_t panel_cfg = {
        .reset_gpio_num = PIN_LCD_RST,
        .rgb_ele_order = LCD_RGB_ELEMENT_ORDER_RGB,
        .bits_per_pixel = 16,   /* RGB565 */
    };
    ESP_ERROR_CHECK(esp_lcd_new_panel_st7789(io, &panel_cfg, &s_panel));
    ESP_ERROR_CHECK(esp_lcd_panel_reset(s_panel));
    ESP_ERROR_CHECK(esp_lcd_panel_init(s_panel));
    /* ST7789 方屏通常需反色，实测发白/发黑时切换此项 */
    ESP_ERROR_CHECK(esp_lcd_panel_invert_color(s_panel, true));
    ESP_ERROR_CHECK(esp_lcd_panel_disp_on_off(s_panel, true));

    /* 帧缓冲放 PSRAM（150KB），脏区暂存也放 PSRAM */
    s_fb = heap_caps_malloc(LCD_WIDTH * LCD_HEIGHT * sizeof(uint16_t),
                            MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    s_dirty_buf = heap_caps_malloc((DIRTY_X1 - DIRTY_X0) * (DIRTY_Y1 - DIRTY_Y0) * sizeof(uint16_t),
                                   MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!s_fb || !s_dirty_buf) {
        ESP_LOGE(TAG, "帧缓冲分配失败（PSRAM 是否开启？见 sdkconfig.defaults）");
        return ESP_ERR_NO_MEM;
    }

    /* 背光 LEDC 5kHz / 10bit */
    ledc_timer_config_t bl_timer = {
        .speed_mode = BOARD_LEDC_MODE, .timer_num = BOARD_LEDC_TIMER_BL,
        .duty_resolution = LCD_BL_PWM_RES, .freq_hz = LCD_BL_PWM_FREQ_HZ,
        .clk_cfg = LEDC_AUTO_CLK,
    };
    ESP_ERROR_CHECK(ledc_timer_config(&bl_timer));
    ledc_channel_config_t bl_chan = {
        .speed_mode = BOARD_LEDC_MODE, .channel = BOARD_LEDC_CH_BL,
        .timer_sel = BOARD_LEDC_TIMER_BL, .intr_type = LEDC_INTR_DISABLE,
        .gpio_num = PIN_LCD_BL, .duty = 0, .hpoint = 0,
    };
    ESP_ERROR_CHECK(ledc_channel_config(&bl_chan));

    s_cur = s_tgt = params_for(FACE_EMO_NEUTRAL);
    s_inited = true;
    face_set_backlight(LCD_BL_DEFAULT_PCT);

    /* face 任务：核 1，优先级 6，栈 8KB（05 文档任务表） */
    BaseType_t ok = xTaskCreatePinnedToCore(face_task, "face", 8192, NULL, 6, NULL, 1);
    if (ok != pdPASS) return ESP_ERR_NO_MEM;
    ESP_LOGI(TAG, "ST7789 %dx%d 初始化完成，30fps 脏区刷新", LCD_WIDTH, LCD_HEIGHT);
    return ESP_OK;
}

void face_set_emotion(face_emotion_t emo)
{
    if (!s_inited || emo >= FACE_EMO_COUNT) return;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    if (emo != s_emotion) {
        s_emotion = emo;
        s_tgt = params_for(emo);
        s_blink_start_us = esp_timer_get_time();  /* 先眨眼再变表情 */
        s_blink_repeat = 0;
    }
    xSemaphoreGive(s_lock);
}

void face_set_mouth(float open01)
{
    if (!s_inited) return;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    s_mouth_target = clampf(open01, 0.0f, 1.0f);
    xSemaphoreGive(s_lock);
}

void face_set_pupil(float dx, float dy)
{
    if (!s_inited) return;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    s_pupil_user_dx = clampf(dx, -1.0f, 1.0f);
    s_pupil_user_dy = clampf(dy, -1.0f, 1.0f);
    s_pupil_user_set = true;
    xSemaphoreGive(s_lock);
}

void face_set_backlight(int pct)
{
    if (pct < 0) pct = 0;
    if (pct > 100) pct = 100;
    uint32_t max_duty = (1u << 10) - 1;    /* 10bit */
    /* 感知非线性：平方曲线让低亮度档更细腻 */
    uint32_t duty = (uint32_t)(max_duty * (pct / 100.0f) * (pct / 100.0f));
    ledc_set_duty(BOARD_LEDC_MODE, BOARD_LEDC_CH_BL, duty);
    ledc_update_duty(BOARD_LEDC_MODE, BOARD_LEDC_CH_BL);
}

void face_blink(bool double_blink)
{
    if (!s_inited) return;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    s_blink_start_us = esp_timer_get_time();
    s_blink_repeat = double_blink ? 1 : 0;
    xSemaphoreGive(s_lock);
}

face_emotion_t face_get_emotion(void) { return s_emotion; }
