/*
 * power.c —— 电池采样 / 电量估算 / 电源模式记录 / 状态 LED 实现
 *
 * 依据：《05-固件方案.md》4.4 节与第 11 节：
 *  - GPIO1 ADC1，470k/470k 分压 x2，100nF 滤波；每 10s 采 16 次取中值；
 *  - adc_cali eFuse 校准，不用裸读数换算；
 *  - 电量曲线：4.15V≈100%、3.95V≈75%、3.80V≈50%、3.65V≈25%、3.45V≈5%，
 *    <3.40V 提示充电并降亮度；<15% 低电量、<5% 危急；
 *  - IP5306 负载 <45mA 约 32s 休眠关断 5V。注意（2026-12-27 评审 P0-4
 *    修复）：状态 LED 经 1kΩ 驱动，脉冲只有约 1~2mA，跨不过 45mA 阈值，
 *    点 LED 不能重置休眠计时——旧版「每 20s 点 LED 200ms 保活」是假保活，
 *    已移除。本机不被休眠断电靠的是整机常开负载本身（WiFi 关 modem
 *    sleep、背光、灯效、CPU 常跑），代价是待机电流高、续航以小时计；
 *    真保活（50mA 级假负载脉冲/模拟 KEY）需硬件预留，上板实测后再做，
 *    固件在此不假装解决。
 */
#include "power.h"
#include "board.h"

#include <stdlib.h>

#include "driver/gpio.h"
#include "esp_adc/adc_cali.h"
#include "esp_adc/adc_cali_scheme.h"
#include "esp_adc/adc_oneshot.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"

static const char *TAG = "power";

#define SAMPLE_PERIOD_MS    10000   /* 每 10s 采样 */
#define SAMPLE_COUNT        16      /* 16 次取中值 */
#define LOW_PCT             15
#define CRITICAL_PCT        5
#define RECOVER_PCT         20

static adc_oneshot_unit_handle_t s_adc;
static adc_cali_handle_t s_cali;
static bool s_cali_ok;
static volatile int s_battery_mv = -1;
static volatile int s_battery_pct = -1;
static volatile power_keepalive_mode_t s_keepalive = POWER_KEEPALIVE_OFF;
static volatile bool s_status_led_on;
static volatile int s_blink_code;       /* 0=无闪码 */
static volatile int s_blink_cycles;     /* 0=无限重复 */
static power_event_cb_t s_cb;
static void *s_cb_ctx;
static bool s_inited;

/* 电压(mV) -> 电量% 分段线性（05 文档 4.4 曲线点） */
static int mv_to_percent(int mv)
{
    static const struct { int mv, pct; } curve[] = {
        { 4200, 100 }, { 4150, 100 }, { 3950, 75 }, { 3800, 50 },
        { 3650, 25 }, { 3450, 5 }, { 3300, 0 },
    };
    if (mv >= curve[0].mv) return 100;
    for (size_t i = 1; i < sizeof(curve) / sizeof(curve[0]); i++) {
        if (mv >= curve[i].mv) {
            int mv0 = curve[i].mv, mv1 = curve[i - 1].mv;
            int p0 = curve[i].pct, p1 = curve[i - 1].pct;
            return p0 + (p1 - p0) * (mv - mv0) / (mv1 - mv0);
        }
    }
    return 0;
}

static int cmp_int(const void *a, const void *b)
{
    return *(const int *)a - *(const int *)b;
}

/* 采样一次：16 次原始读数取中值 -> 校准电压 -> x2 分压比 */
int power_battery_sample_now(void)
{
    if (!s_inited) return -1;
    int raw[SAMPLE_COUNT];
    for (int i = 0; i < SAMPLE_COUNT; i++) {
        if (adc_oneshot_read(s_adc, ADC_CHANNEL_0, &raw[i]) != ESP_OK) return -1;
        vTaskDelay(pdMS_TO_TICKS(2));   /* 间隔采样，压 100nF 滤波后的噪声 */
    }
    qsort(raw, SAMPLE_COUNT, sizeof(int), cmp_int);
    int median_raw = (raw[SAMPLE_COUNT / 2 - 1] + raw[SAMPLE_COUNT / 2]) / 2;

    int adc_mv;
    if (s_cali_ok) {
        if (adc_cali_raw_to_voltage(s_cali, median_raw, &adc_mv) != ESP_OK) return -1;
    } else {
        /* 无校准数据时按 12bit/约 3100mV 满量程粗估（仅兜底，上板应有 eFuse 校准） */
        adc_mv = median_raw * 3100 / 4095;
        ESP_LOGW(TAG, "ADC 无校准数据，电压为粗估值");
    }
    int bat_mv = (int)(adc_mv * BAT_DIVIDER_RATIO);
    s_battery_mv = bat_mv;
    s_battery_pct = mv_to_percent(bat_mv);
    return bat_mv;
}

static void emit(power_event_t ev)
{
    ESP_LOGW(TAG, "电源事件 %d 电量 %d%% 电压 %dmV", ev, s_battery_pct, s_battery_mv);
    if (s_cb) s_cb(ev, s_battery_pct, s_battery_mv, s_cb_ctx);
}

/* 电池采样任务：10s 周期，低电量事件带迟滞防抖 */
static void battery_task(void *arg)
{
    (void)arg;
    int state = 0;  /* 0=正常 1=低电量已报 2=危急已报 */
    while (1) {
        int mv = power_battery_sample_now();
        if (mv > 0) {
            int pct = s_battery_pct;
            ESP_LOGD(TAG, "电池 %dmV %d%%", mv, pct);
            if ((pct < CRITICAL_PCT || mv < BAT_CRITICAL_MV) && state < 2) {
                state = 2;
                emit(POWER_EV_CRITICAL_BATTERY);
            } else if (pct < LOW_PCT && state < 1) {
                state = 1;
                emit(POWER_EV_LOW_BATTERY);
            } else if (pct >= RECOVER_PCT && state != 0) {
                state = 0;
                emit(POWER_EV_BATTERY_OK);
            }
        }
        vTaskDelay(pdMS_TO_TICKS(SAMPLE_PERIOD_MS));
    }
}

/* 状态 LED 任务：闪码优先，其次常亮状态（无保活脉冲，见文件头） */
static void led_task(void *arg)
{
    (void)arg;
    while (1) {
        if (s_blink_code > 0) {
            /* 闪码：闪 code 次（200ms 亮/200ms 灭）后停 1s */
            int cycles = s_blink_cycles;
            for (int c = 0; s_blink_code > 0 && (cycles == 0 || c < cycles); c++) {
                for (int i = 0; i < s_blink_code; i++) {
                    gpio_set_level(PIN_STATUS_LED, 1);
                    vTaskDelay(pdMS_TO_TICKS(200));
                    gpio_set_level(PIN_STATUS_LED, 0);
                    vTaskDelay(pdMS_TO_TICKS(200));
                }
                vTaskDelay(pdMS_TO_TICKS(1000));
            }
            s_blink_code = 0;
            continue;
        }

        gpio_set_level(PIN_STATUS_LED, s_status_led_on ? 1 : 0);
        vTaskDelay(pdMS_TO_TICKS(100));
    }
}

esp_err_t power_init(void)
{
    if (s_inited) return ESP_OK;

    /* 状态 LED */
    gpio_config_t led_cfg = {
        .pin_bit_mask = 1ULL << PIN_STATUS_LED,
        .mode = GPIO_MODE_OUTPUT,
        .pull_up_en = GPIO_PULLUP_DISABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_DISABLE,
    };
    ESP_ERROR_CHECK(gpio_config(&led_cfg));
    gpio_set_level(PIN_STATUS_LED, 0);

    /* ADC1 单次采样，GPIO1 = ADC1_CH0；衰减 12dB 量程约 0~3.1V，
     * 分压后电池 4.2V -> 2.1V 在量程内。 */
    adc_oneshot_unit_init_cfg_t unit_cfg = { .unit_id = ADC_UNIT_1 };
    ESP_ERROR_CHECK(adc_oneshot_new_unit(&unit_cfg, &s_adc));
    adc_oneshot_chan_cfg_t chan_cfg = {
        .atten = ADC_ATTEN_DB_12,
        .bitwidth = ADC_BITWIDTH_DEFAULT,   /* 12bit */
    };
    ESP_ERROR_CHECK(adc_oneshot_config_channel(s_adc, ADC_CHANNEL_0, &chan_cfg));

    /* eFuse 校准（曲线拟合方案，ESP32-S3 支持） */
    adc_cali_curve_fitting_config_t cali_cfg = {
        .unit_id = ADC_UNIT_1,
        .chan = ADC_CHANNEL_0,
        .atten = ADC_ATTEN_DB_12,
        .bitwidth = ADC_BITWIDTH_DEFAULT,
    };
    s_cali_ok = adc_cali_create_scheme_curve_fitting(&cali_cfg, &s_cali) == ESP_OK;
    if (!s_cali_ok) ESP_LOGW(TAG, "ADC 校准方案创建失败，将用粗估换算");

    s_inited = true;
    power_battery_sample_now();
    ESP_LOGI(TAG, "电池 %dmV %d%%（校准%s）",
             s_battery_mv, s_battery_pct, s_cali_ok ? "已启用" : "未启用");

    xTaskCreatePinnedToCore(battery_task, "battery", 4096, NULL, 4, NULL, 0);
    xTaskCreatePinnedToCore(led_task, "status_led", 3072, NULL, 4, NULL, 0);
    return ESP_OK;
}

void power_set_event_cb(power_event_cb_t cb, void *ctx)
{
    s_cb = cb;
    s_cb_ctx = ctx;
}

int power_battery_mv(void) { return s_battery_mv; }
int power_battery_percent(void) { return s_battery_pct; }

void power_set_keepalive(power_keepalive_mode_t mode)
{
    /* 只记录模式供日志/未来真保活硬件使用，不产生任何负载：
     * 防 IP5306 休眠靠整机常开负载（见文件头），不要误以为调了
     * 这个函数就有了保活电流。 */
    s_keepalive = mode;
    ESP_LOGI(TAG, "电源模式记录 %d（无 LED 脉冲，靠常开负载防休眠）", mode);
}

power_keepalive_mode_t power_keepalive_mode(void) { return s_keepalive; }

void power_status_led(bool on)
{
    s_blink_code = 0;       /* 取消闪码 */
    s_status_led_on = on;
}

void power_status_led_blink_code(int code, int cycles)
{
    if (code <= 0) { s_blink_code = 0; return; }
    s_blink_cycles = cycles;
    s_blink_code = code;
}

void power_register_cb(power_event_cb_t cb) { power_set_event_cb(cb, NULL); }
