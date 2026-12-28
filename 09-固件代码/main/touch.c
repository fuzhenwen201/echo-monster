/*
 * touch.c —— TTP223 摸头实现
 *
 * 依据：《05-固件方案.md》4.4 节与第 10 节：
 *  GPIO16 双边沿中断 + 30ms 消抖；短摸 <600ms、长摸 >=1.2s（达到即报）、
 *  长摸 5s 配网、长摸 10s 恢复出厂、1.5s 内连摸 3 次；启动忽略前 1s
 *  （TTP223 上电约 0.5s 校准期不要摸）。
 * 中断只投递队列，判定全在任务里做，回调不在中断上下文执行。
 */
#include "touch.h"
#include "board.h"

#include "driver/gpio.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/task.h"

static const char *TAG = "touch";

#define DEBOUNCE_MS         30
#define SHORT_MAX_MS        600
#define LONG_MIN_MS         1200
#define PROVISION_MS        5000
#define FACTORY_RESET_MS    10000
#define TRIPLE_WINDOW_MS    1500
#define BOOT_IGNORE_MS      1000

typedef struct {
    int level;
    int64_t time_us;
} edge_t;

static QueueHandle_t s_edge_queue;
static touch_event_cb_t s_cb;
static void *s_cb_ctx;
static bool s_inited;

static void IRAM_ATTR touch_isr(void *arg)
{
    (void)arg;
    edge_t e = { .level = gpio_get_level(PIN_TOUCH),
                 .time_us = esp_timer_get_time() };
    BaseType_t woken = pdFALSE;
    xQueueSendFromISR(s_edge_queue, &e, &woken);
    if (woken) portYIELD_FROM_ISR();
}

static void emit(touch_event_t ev, uint32_t duration_ms)
{
    ESP_LOGI(TAG, "触摸事件 %d 持续 %lums", ev, (unsigned long)duration_ms);
    if (s_cb) s_cb(ev, duration_ms, s_cb_ctx);
}

static void touch_task(void *arg)
{
    (void)arg;
    int64_t boot_us = esp_timer_get_time();
    bool pressed = false;
    int64_t press_start_us = 0;
    bool long_reported = false, provision_reported = false, factory_reported = false;
    /* 连摸 3 次：记录最近两次短摸松手时刻 */
    int64_t short_times[2] = {0, 0};

    edge_t e;
    while (1) {
        /* 按下期间短超时轮询，以在不松手时及时报长摸/配网/恢复出厂 */
        TickType_t wait = pressed ? pdMS_TO_TICKS(50) : portMAX_DELAY;
        if (xQueueReceive(s_edge_queue, &e, wait) == pdTRUE) {
            /* 消抖：等 30ms 后电平稳定才确认；期间的新边沿合并掉 */
            vTaskDelay(pdMS_TO_TICKS(DEBOUNCE_MS));
            edge_t junk;
            while (xQueueReceive(s_edge_queue, &junk, 0) == pdTRUE) { }
            int level = gpio_get_level(PIN_TOUCH);
            int64_t now = esp_timer_get_time();

            if (now - boot_us < BOOT_IGNORE_MS * 1000) continue;  /* 校准期忽略 */

            if (level == 1 && !pressed) {
                pressed = true;
                press_start_us = now;
                long_reported = provision_reported = factory_reported = false;
                emit(TOUCH_EV_PRESS, 0);
            } else if (level == 0 && pressed) {
                pressed = false;
                uint32_t dur_ms = (uint32_t)((now - press_start_us) / 1000);
                emit(TOUCH_EV_RELEASE, dur_ms);
                if (dur_ms < SHORT_MAX_MS) {
                    emit(TOUCH_EV_SHORT, dur_ms);
                    /* 连摸判定：本次与前两次都在 1.5s 窗口内 */
                    if (short_times[0] != 0 &&
                        now - short_times[0] <= TRIPLE_WINDOW_MS * 1000) {
                        emit(TOUCH_EV_TRIPLE, dur_ms);
                        short_times[0] = short_times[1] = 0;
                    } else {
                        short_times[0] = short_times[1];
                        short_times[1] = now;
                    }
                }
                /* 600ms~1.2s 的中间时长不报短/长（长摸已在按下期间报过或未达） */
            }
        }

        /* 按下持续时长阈值（达到即报，不等松手） */
        if (pressed) {
            uint32_t dur_ms = (uint32_t)((esp_timer_get_time() - press_start_us) / 1000);
            if (!long_reported && dur_ms >= LONG_MIN_MS) {
                long_reported = true;
                emit(TOUCH_EV_LONG, dur_ms);
            }
            if (!provision_reported && dur_ms >= PROVISION_MS) {
                provision_reported = true;
                emit(TOUCH_EV_PROVISION, dur_ms);
            }
            if (!factory_reported && dur_ms >= FACTORY_RESET_MS) {
                factory_reported = true;
                emit(TOUCH_EV_FACTORY_RESET, dur_ms);
            }
        }
    }
}

esp_err_t touch_init(void)
{
    if (s_inited) return ESP_OK;
    s_edge_queue = xQueueCreate(8, sizeof(edge_t));
    if (!s_edge_queue) return ESP_ERR_NO_MEM;

    gpio_config_t cfg = {
        .pin_bit_mask = 1ULL << PIN_TOUCH,
        .mode = GPIO_MODE_INPUT,
        .pull_up_en = GPIO_PULLUP_DISABLE,
        .pull_down_en = GPIO_PULLDOWN_ENABLE,   /* TTP223 Q 高有效，下拉防悬空 */
        .intr_type = GPIO_INTR_ANYEDGE,
    };
    ESP_ERROR_CHECK(gpio_config(&cfg));

    /* ISR 服务可能已被其他模块安装，重复安装返回 INVALID_STATE 属正常 */
    esp_err_t err = gpio_install_isr_service(0);
    if (err != ESP_OK && err != ESP_ERR_INVALID_STATE) return err;
    ESP_ERROR_CHECK(gpio_isr_handler_add(PIN_TOUCH, touch_isr, NULL));

    xTaskCreatePinnedToCore(touch_task, "touch", 4096, NULL, 5, NULL, 0);
    s_inited = true;
    ESP_LOGI(TAG, "TTP223 摸头就绪（启动 1s 内忽略）");
    return ESP_OK;
}

void touch_set_event_cb(touch_event_cb_t cb, void *ctx)
{
    s_cb = cb;
    s_cb_ctx = ctx;
}

void touch_register_cb(touch_event_cb_t cb) { touch_set_event_cb(cb, NULL); }
