/*
 * imu.c —— QMI8658A 驱动与手势识别实现
 *
 * 依据：《05-固件方案.md》4.3 节。寄存器地址/位定义以 QMI8658A 数据手册
 * 寄存器表为准（CTRL1~CTRL9、AX_L 起连续 12 字节），上板需逐项验证：
 * WHO_AM_I、量程/ODR 编码、灵敏度（±8g=4096 LSB/g、±512dps=64 LSB/(°/s)）、
 * 轴向（装配方向决定倾斜/摇晃的轴符号，必要时在 imu_read_sample 里做轴映射）。
 */
#include "imu.h"
#include "board.h"

#include <math.h>
#include <string.h>

#include "driver/i2c_master.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

static const char *TAG = "imu";

/* ---------------- 寄存器（具名常量，以手册为准） ---------------- */
#define REG_WHO_AM_I    0x00    /* 应为 0x05 */
#define REG_CTRL1       0x02    /* 接口配置：bit6=ADDR_AI 地址自增 */
#define REG_CTRL2       0x03    /* 加速度计：aFS[6:4] + aODR[3:0] */
#define REG_CTRL3       0x04    /* 陀螺仪：gFS[6:4] + gODR[3:0] */
#define REG_CTRL5       0x06    /* 低通滤波配置（本实现保持默认关） */
#define REG_CTRL7       0x08    /* 使能：bit0=aEN，bit1=gEN */
#define REG_AX_L        0x35    /* 输出起始：AX_L..GZ_H 共 12 字节小端 */
#define REG_RESET       0x60    /* 写 0xB0 软复位 */
#define WHO_AM_I_EXPECT 0x05
#define RESET_CMD       0xB0

#define CTRL1_ADDR_AI   0x40    /* 地址自增开，小端（BE=0） */
#define CTRL2_8G_125HZ  0x26    /* aFS=010(±8g)，aODR=0110(125Hz) */
#define CTRL3_512_125HZ 0x56    /* gFS=101(±512dps)，gODR=0110(125Hz) */
#define CTRL7_ENABLE    0x03    /* aEN | gEN */
#define ACCEL_LSB_PER_G 4096.0f /* ±8g 灵敏度 */
#define GYRO_LSB_PER_DPS 64.0f  /* ±512dps 灵敏度 */

/* ---------------- 手势阈值（05 文档 4.3 第 4 点） ---------------- */
#define SHAKE_MAG_G         1.8f    /* 摇晃模长阈值 */
#define SHAKE_WINDOW_MS     300     /* 300ms 内 3 次 */
#define SHAKE_COUNT         3
#define PICKUP_DEV_G        0.35f   /* 偏离 1g 超过 0.35g */
#define PICKUP_HOLD_MS      200
#define TILT_DEG            25.0f   /* 倾斜 >25° */
#define TILT_HOLD_MS        500
#define KNOCK_MAG_G         2.5f    /* 敲击尖峰 >2.5g */
#define KNOCK_MAX_MS        80      /* 且持续 <80ms */
#define EVENT_DEBOUNCE_MS   800     /* 同一事件 800ms 内只报一次 */
#define POLL_MS             8       /* 125Hz 轮询 */

static i2c_master_bus_handle_t s_bus;
static i2c_master_dev_handle_t s_dev;
static imu_sample_t s_latest;
static volatile bool s_has_sample;
static volatile int64_t s_mask_until_us;    /* 舵机动作屏蔽窗截止时间 */
static imu_event_cb_t s_cb;
static void *s_cb_ctx;
static bool s_inited;

static esp_err_t reg_write(uint8_t reg, uint8_t val)
{
    uint8_t buf[2] = { reg, val };
    return i2c_master_transmit(s_dev, buf, sizeof(buf), 100);
}

static esp_err_t reg_read(uint8_t reg, uint8_t *data, size_t len)
{
    return i2c_master_transmit_receive(s_dev, &reg, 1, data, len, 100);
}

/* 突发读 12 字节并换算 */
static esp_err_t read_sample(imu_sample_t *out)
{
    uint8_t raw[12];
    esp_err_t err = reg_read(REG_AX_L, raw, sizeof(raw));
    if (err != ESP_OK) return err;
    int16_t v[6];
    for (int i = 0; i < 6; i++) {
        v[i] = (int16_t)((raw[i * 2 + 1] << 8) | raw[i * 2]);   /* 小端 */
    }
    out->ax = v[0] / ACCEL_LSB_PER_G;
    out->ay = v[1] / ACCEL_LSB_PER_G;
    out->az = v[2] / ACCEL_LSB_PER_G;
    out->gx = v[3] / GYRO_LSB_PER_DPS;
    out->gy = v[4] / GYRO_LSB_PER_DPS;
    out->gz = v[5] / GYRO_LSB_PER_DPS;
    out->accel_mag = sqrtf(out->ax * out->ax + out->ay * out->ay + out->az * out->az);
    /* 静止时由重力向量算倾角（轴向以装配为准，上板验证符号） */
    out->roll_deg = atan2f(out->ay, out->az) * 180.0f / (float)M_PI;
    out->pitch_deg = atan2f(-out->ax, sqrtf(out->ay * out->ay + out->az * out->az))
                     * 180.0f / (float)M_PI;
    return ESP_OK;
}

static void emit(imu_event_t ev, const imu_sample_t *s)
{
    ESP_LOGI(TAG, "事件 %d mag=%.2fg roll=%.1f pitch=%.1f",
             ev, s->accel_mag, s->roll_deg, s->pitch_deg);
    if (s_cb) s_cb(ev, s, s_cb_ctx);
}

/* ---------------- 手势识别任务（核0，优先级5，sensor 任务组） ---------------- */
static void imu_task(void *arg)
{
    (void)arg;
    int64_t last_event_us[6] = {0};
    /* 摇晃：记录最近峰值时刻与方向符号（用主导轴符号判交替） */
    int64_t shake_peak_us[SHAKE_COUNT] = {0};
    int shake_peak_sign[SHAKE_COUNT] = {0};
    bool above_shake = false;
    /* 拿起/放下 */
    int64_t dev_since_us = 0;
    bool picked_up = false;
    int64_t still_since_us = 0;
    /* 倾斜 */
    int64_t tilt_since_us = 0;
    int tilt_dir = 0;
    /* 敲击 */
    int64_t knock_start_us = 0;

    while (1) {
        vTaskDelay(pdMS_TO_TICKS(POLL_MS));
        imu_sample_t s;
        if (read_sample(&s) != ESP_OK) continue;
        s_latest = s;
        s_has_sample = true;
        int64_t now = esp_timer_get_time();
        bool masked = now < s_mask_until_us;   /* 舵机动作屏蔽窗 */
        float mag = s.accel_mag;

        /* ---- 敲击：尖峰 >2.5g 且 <80ms（先判，避免与摇晃混淆） ---- */
        if (mag > KNOCK_MAG_G) {
            if (knock_start_us == 0) knock_start_us = now;
        } else if (knock_start_us != 0) {
            int64_t dur_ms = (now - knock_start_us) / 1000;
            knock_start_us = 0;
            if (!masked && dur_ms < KNOCK_MAX_MS &&
                now - last_event_us[IMU_EV_KNOCK] > EVENT_DEBOUNCE_MS * 1000) {
                last_event_us[IMU_EV_KNOCK] = now;
                emit(IMU_EV_KNOCK, &s);
            }
        }

        /* ---- 摇晃：300ms 内 3 次模长峰值 >1.8g 且方向交替 ---- */
        if (mag > SHAKE_MAG_G && !above_shake) {
            above_shake = true;
            /* 主导轴符号：取绝对值最大轴的符号代表方向 */
            float ax = fabsf(s.ax), ay = fabsf(s.ay), az = fabsf(s.az);
            int sign = (ax >= ay && ax >= az) ? (s.ax > 0 ? 1 : -1)
                     : (ay >= az)             ? (s.ay > 0 ? 1 : -1)
                                              : (s.az > 0 ? 1 : -1);
            memmove(&shake_peak_us[0], &shake_peak_us[1],
                    sizeof(int64_t) * (SHAKE_COUNT - 1));
            memmove(&shake_peak_sign[0], &shake_peak_sign[1],
                    sizeof(int) * (SHAKE_COUNT - 1));
            shake_peak_us[SHAKE_COUNT - 1] = now;
            shake_peak_sign[SHAKE_COUNT - 1] = sign;
            bool in_window = shake_peak_us[0] != 0 &&
                             now - shake_peak_us[0] <= SHAKE_WINDOW_MS * 1000;
            bool alternating = shake_peak_sign[0] != shake_peak_sign[1] ||
                               shake_peak_sign[1] != shake_peak_sign[2];
            if (!masked && in_window && alternating &&
                now - last_event_us[IMU_EV_SHAKE] > EVENT_DEBOUNCE_MS * 1000) {
                last_event_us[IMU_EV_SHAKE] = now;
                memset(shake_peak_us, 0, sizeof(shake_peak_us));
                emit(IMU_EV_SHAKE, &s);
            }
        } else if (mag < 1.3f) {
            above_shake = false;    /* 回落到 1.3g 以下才算一个峰结束 */
        }

        /* ---- 拿起/放下：偏离 1g >0.35g 持续 200ms 后回到 1g 附近 ---- */
        float dev = fabsf(mag - 1.0f);
        if (!picked_up) {
            if (dev > PICKUP_DEV_G) {
                if (dev_since_us == 0) dev_since_us = now;
                if (now - dev_since_us > PICKUP_HOLD_MS * 1000) picked_up = true;
            } else if (dev_since_us != 0 && dev < 0.15f) {
                /* 偏离后回到 1g 附近：确认一次拿起 */
                dev_since_us = 0;
                if (now - last_event_us[IMU_EV_PICKUP] > EVENT_DEBOUNCE_MS * 1000) {
                    last_event_us[IMU_EV_PICKUP] = now;
                    emit(IMU_EV_PICKUP, &s);
                }
            }
        } else {
            /* 已拿起：静止（模长≈1g 且陀螺小）持续 500ms 判放下 */
            float gyro_mag = sqrtf(s.gx * s.gx + s.gy * s.gy + s.gz * s.gz);
            if (dev < 0.08f && gyro_mag < 15.0f) {
                if (still_since_us == 0) still_since_us = now;
                if (now - still_since_us > 500 * 1000) {
                    picked_up = false;
                    still_since_us = 0;
                    dev_since_us = 0;
                    if (now - last_event_us[IMU_EV_PUTDOWN] > EVENT_DEBOUNCE_MS * 1000) {
                        last_event_us[IMU_EV_PUTDOWN] = now;
                        emit(IMU_EV_PUTDOWN, &s);
                    }
                }
            } else {
                still_since_us = 0;
            }
        }

        /* ---- 倾斜：静止时横滚 >25° 持续 500ms（只在接近静止时判） ---- */
        int dir = 0;
        if (dev < 0.15f) {
            if (s.roll_deg > TILT_DEG) dir = 1;
            else if (s.roll_deg < -TILT_DEG) dir = -1;
        }
        if (dir != 0 && dir == tilt_dir) {
            if (now - tilt_since_us > TILT_HOLD_MS * 1000) {
                imu_event_t ev = dir > 0 ? IMU_EV_TILT_RIGHT : IMU_EV_TILT_LEFT;
                if (now - last_event_us[ev] > EVENT_DEBOUNCE_MS * 1000) {
                    last_event_us[ev] = now;
                    emit(ev, &s);
                }
                tilt_since_us = now;    /* 持续倾斜每 800ms+500ms 最多报一次 */
            }
        } else {
            tilt_dir = dir;
            tilt_since_us = now;
        }
    }
}

/* ---------------- 对外接口 ---------------- */
esp_err_t imu_init(void)
{
    if (s_inited) return ESP_OK;

    i2c_master_bus_config_t bus_cfg = {
        .i2c_port = I2C_NUM_0,
        .sda_io_num = PIN_I2C_SDA,
        .scl_io_num = PIN_I2C_SCL,
        .clk_source = I2C_CLK_SRC_DEFAULT,
        .glitch_ignore_cnt = 7,
        .flags.enable_internal_pullup = false,  /* 板上已有 2.2kΩ 上拉 */
    };
    ESP_ERROR_CHECK(i2c_new_master_bus(&bus_cfg, &s_bus));

    i2c_device_config_t dev_cfg = {
        .dev_addr_length = I2C_ADDR_BIT_LEN_7,
        .device_address = IMU_I2C_ADDR,         /* 0x6A */
        .scl_speed_hz = IMU_I2C_CLOCK_HZ,       /* 400kHz */
    };
    ESP_ERROR_CHECK(i2c_master_bus_add_device(s_bus, &dev_cfg, &s_dev));

    /* 先验 WHO_AM_I：读不到先查 SA0 电平和上拉，不要盲目重试初始化 */
    uint8_t who = 0;
    esp_err_t err = reg_read(REG_WHO_AM_I, &who, 1);
    if (err != ESP_OK || who != WHO_AM_I_EXPECT) {
        ESP_LOGE(TAG, "WHO_AM_I 读取失败 err=%s who=0x%02x（期望 0x05），查地址/上拉",
                 esp_err_to_name(err), who);
        return ESP_ERR_NOT_FOUND;
    }

    /* 软复位后等芯片恢复，再配置 */
    ESP_ERROR_CHECK(reg_write(REG_RESET, RESET_CMD));
    vTaskDelay(pdMS_TO_TICKS(20));
    ESP_ERROR_CHECK(reg_write(REG_CTRL1, CTRL1_ADDR_AI));
    ESP_ERROR_CHECK(reg_write(REG_CTRL2, CTRL2_8G_125HZ));    /* ±8g / 125Hz */
    ESP_ERROR_CHECK(reg_write(REG_CTRL3, CTRL3_512_125HZ));   /* ±512dps / 125Hz */
    ESP_ERROR_CHECK(reg_write(REG_CTRL7, CTRL7_ENABLE));      /* 使能加速度+陀螺 */
    vTaskDelay(pdMS_TO_TICKS(20));

    imu_sample_t s;
    if (read_sample(&s) == ESP_OK) {
        s_latest = s;
        s_has_sample = true;
        ESP_LOGI(TAG, "QMI8658A 就绪，静止模长 %.2fg（应约 1.00）", s.accel_mag);
    }

    /* sensor 任务组：核 0，优先级 5，栈 6KB（05 文档任务表） */
    xTaskCreatePinnedToCore(imu_task, "imu", 6144, NULL, 5, NULL, 0);
    s_inited = true;
    return ESP_OK;
}

void imu_set_event_cb(imu_event_cb_t cb, void *ctx)
{
    s_cb = cb;
    s_cb_ctx = ctx;
}

esp_err_t imu_read(imu_sample_t *out)
{
    if (!s_inited || !s_has_sample || !out) return ESP_ERR_INVALID_STATE;
    *out = s_latest;
    return ESP_OK;
}

void imu_set_mask_ms(uint32_t ms)
{
    s_mask_until_us = esp_timer_get_time() + (int64_t)ms * 1000;
}

void imu_register_cb(imu_event_cb_t cb) { imu_set_event_cb(cb, NULL); }
