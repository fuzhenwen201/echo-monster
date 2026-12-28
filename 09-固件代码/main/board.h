/*
 * board.h —— 回声小怪兽板级引脚与参数（唯一出处）
 *
 * 依据：《05-固件方案.md》第 1 节引脚总表，与原理图 v0.1 / netlist.csv 一致。
 * 约定：所有引脚只在这里定义一次，其他 .c/.h 禁止写裸 GPIO 号。
 * 硬件：ESP32-S3-WROOM-1-N8R8（8MB Flash + 8MB Octal PSRAM）。
 * 注意：GPIO19/20 = 原生 USB D-/D+；GPIO43/44 = UART0 调试；
 *       GPIO0/3/45/46 启动脚不用；GPIO33~37 被 Octal PSRAM 占用，禁止使用。
 */
#ifndef BOARD_H
#define BOARD_H

#include "driver/gpio.h"
#include "driver/ledc.h"

#ifdef __cplusplus
extern "C" {
#endif

/* ================= 音频 I2S（麦克风与功放共用 BCLK/WS，半双工） ================= */
#define PIN_I2S_BCLK    GPIO_NUM_4   /* ICS-43434 SCK 与 MAX98357A BCLK 共用 */
#define PIN_I2S_WS      GPIO_NUM_5   /* ICS-43434 WS 与 MAX98357A LRCLK 共用 */
#define PIN_MIC_SD      GPIO_NUM_6   /* ICS-43434 SD，LR 接地 = 左声道 */
#define PIN_AMP_DIN     GPIO_NUM_7   /* MAX98357A DIN */
#define PIN_AMP_SD      GPIO_NUM_8   /* MAX98357A SD_MODE：开漏拉低=静音，
                                        释放后由 1MΩ 上拉到 5V = 左右混合 */

/* ================= 屏幕 ST7789（2.0 寸，240x320，4 线 SPI，只写） ================= */
#define PIN_LCD_BL      GPIO_NUM_9   /* 背光 PWM，经 AO3400，K 脚入地 */
#define PIN_LCD_CS      GPIO_NUM_10
#define PIN_LCD_MOSI    GPIO_NUM_11
#define PIN_LCD_SCLK    GPIO_NUM_12
#define PIN_LCD_DC      GPIO_NUM_13  /* FPC 3 脚 RS */
#define PIN_LCD_RST     GPIO_NUM_14

/* ================= 感知 ================= */
#define PIN_TOUCH       GPIO_NUM_16  /* TTP223 Q，高电平有效 */
#define PIN_I2C_SDA     GPIO_NUM_17  /* QMI8658A，板上 2.2kΩ 上拉 */
#define PIN_I2C_SCL     GPIO_NUM_18
#define PIN_IMU_INT1    GPIO_NUM_41
#define PIN_IMU_INT2    GPIO_NUM_47

/* ================= 灯与耳朵 ================= */
#define PIN_LED_DATA    GPIO_NUM_21  /* WS2812B x4，经 74AHCT1G125 电平转换 + 330Ω */
#define PIN_SERVO_L     GPIO_NUM_38  /* 左耳 SG90 */
#define PIN_SERVO_R     GPIO_NUM_39  /* 右耳 SG90 */
#define PIN_SERVO_EN    GPIO_NUM_40  /* 高电平 = 舵机 5V 上电 */

/* ================= 其他 ================= */
#define PIN_BAT_ADC     GPIO_NUM_1   /* 470k/470k 分压，ADC1_CH0 */
#define PIN_STATUS_LED  GPIO_NUM_2
#define BAT_NTC_GPIO    GPIO_NUM_15  /* 电池 NTC 分压中点，ADC2_CH4（2026-12-28 P0 硬件增补）。
                                        GPIO15 非 strapping 脚（strapping 为 GPIO0/3/45/46），
                                        上电电平无约束；GPIO42/48 无 ADC 功能，不能替代。
                                        注意：ADC2 与 WiFi 共用，WiFi 开启时采样可能失败/受限，
                                        须重试并把失败当「温度未知」，不得当 25℃。
                                        温度换算与过温告警为固件待实现（见下方参数）；
                                        板上无充电关断执行器，固件无法真正停充，只能告警/
                                        降负载/提示拔电，真停充需 v2 硬件切断充电通路。 */
#define PIN_BAT_NTC     BAT_NTC_GPIO /* 与上方同义，沿用 PIN_* 命名 */

/* ================= 屏幕参数 ================= */
#define LCD_WIDTH           240
#define LCD_HEIGHT          320
#define LCD_SPI_CLOCK_HZ    (40 * 1000 * 1000)  /* ST7789 可跑 40MHz，走线长则降 26MHz */
#define LCD_BL_PWM_FREQ_HZ  5000                /* 背光 LEDC 5kHz */
#define LCD_BL_PWM_RES      LEDC_TIMER_10_BIT   /* 10bit 分辨率 */
#define LCD_BL_DEFAULT_PCT  80                  /* 默认背光亮度 %（夜间降到 20%） */

/* ================= 音频参数（全链路统一 16kHz/16bit/单声道） ================= */
#define AUDIO_SAMPLE_RATE       16000
#define AUDIO_FRAME_SAMPLES     320     /* 20ms 帧 = 320 样本（VAD/上行分帧） */
#define AUDIO_DEFAULT_VOLUME    0.7f    /* 默认音量系数，软限幅峰值 0.89FS */
#define AUDIO_PEAK_LIMIT_FS     0.89f

/* ================= IMU 参数 ================= */
#define IMU_I2C_ADDR        0x6A        /* SA0 经 10kΩ 上拉 */
#define IMU_I2C_CLOCK_HZ    400000

/* ================= 灯参数 ================= */
#define LED_STRIP_COUNT     4           /* WS2812B x4 */
#define LED_BRIGHTNESS_MAX_PCT 40       /* 亮度上限 40%（电流 + IP5306 负载余量） */

/* ================= 舵机参数 ================= */
#define SERVO_PWM_FREQ_HZ   50
#define SERVO_PWM_RES       LEDC_TIMER_14_BIT
#define SERVO_PULSE_MIN_US  500         /* 0° 对应脉宽 */
#define SERVO_PULSE_MAX_US  2500        /* 180° 对应脉宽 */
#define SERVO_ANGLE_MIN     35.0f       /* 耳朵机械限位钳位（左耳 35~145°，右耳镜像） */
#define SERVO_ANGLE_MAX     145.0f
#define SERVO_ANGLE_CENTER  90.0f       /* 耳朵竖直 = 中位 */

/* ================= 电池参数 ================= */
#define BAT_DIVIDER_RATIO   2.0f        /* 470k/470k 分压，电池电压 = ADC 电压 x2 */
#define BAT_LOW_MV          3450        /* 约 5% 电量 */
#define BAT_CRITICAL_MV     3400        /* 低于此值提示充电并降亮度 */
/* 电池 NTC：+3V3 --10kΩ上拉--+-- RT1 10kΩ(B=3950) -- GND，中点入 BAT_NTC_GPIO，
 * 并联 100nF。V = 3.3 * RT/(10k+RT)；RT = 10k * exp(3950*(1/T - 1/298.15))。
 * 参考：0℃→2.54V，25℃→1.65V，45℃→1.00V，60℃→0.66V。换算/告警待固件实现。 */
#define BAT_NTC_PULLUP_OHM  10000
#define BAT_NTC_R25_OHM     10000
#define BAT_NTC_BETA        3950
#define BAT_NTC_WARN_C      45          /* 待实现：过温告警阈值（充电中电池表面） */
#define BAT_NTC_CRITICAL_C  55          /* 待实现：严重过温，降负载并提示拔电 */

/* ================= LEDC 资源分配（避免模块间抢通道） =================
 * 定时器 0：背光 5kHz/10bit；定时器 1：双舵机 50Hz/14bit。
 * 通道 0/1：左右舵机；通道 2：背光。全部用 LEDC_LOW_SPEED_MODE。 */
#define BOARD_LEDC_MODE         LEDC_LOW_SPEED_MODE
#define BOARD_LEDC_TIMER_BL     LEDC_TIMER_0
#define BOARD_LEDC_TIMER_SERVO  LEDC_TIMER_1
#define BOARD_LEDC_CH_SERVO_L   LEDC_CHANNEL_0
#define BOARD_LEDC_CH_SERVO_R   LEDC_CHANNEL_1
#define BOARD_LEDC_CH_BL        LEDC_CHANNEL_2

#ifdef __cplusplus
}
#endif

#endif /* BOARD_H */
