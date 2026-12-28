/*
 * audio.c —— I2S 采集/播放实现（半双工共用时钟）
 *
 * 依据：《05-固件方案.md》4.1 节：
 *  - 一个 i2s_std 通道组，tx+rx 共用 BCLK(GPIO4)/WS(GPIO5)；
 *  - 立体声帧：采集取左声道，播放单声道复制双声道（功放左右混合）；
 *  - 方向切换先静音(GPIO8 开漏拉低)→停通道→间隔>=30ms→启另一方向→解除静音；
 *  - 播放软限幅：音量系数（默认 0.7）+ tanh 近似，峰值钳 ±0.89FS；
 *  - 能量 VAD：20ms 帧 RMS、噪声底自适应、高于噪声底+12dB 持续 3 帧判说话，
 *    静音 700ms 断句；长时间全零判麦克风物理静音。
 */
#include "audio.h"
#include "board.h"

#include <math.h>
#include <stdlib.h>
#include <string.h>

#include "driver/gpio.h"
#include "driver/i2s_std.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "freertos/task.h"

static const char *TAG = "audio";

/* ---------------- 常量 ---------------- */
#define PLAY_QUEUE_LEN      24          /* 播放队列深度（每项一段 PCM） */
#define TX_CHUNK_SAMPLES    640         /* 播放分块 40ms，兼顾口型 RMS 更新 */
#define VAD_START_FRAMES    3           /* 高于阈值持续 3 帧（60ms）判说话 */
#define VAD_SILENCE_MS      700         /* 静音 700ms 断句 */
#define VAD_THRESHOLD_DB    12.0f       /* 高于噪声底 +12dB */
#define MIC_ZERO_MS         2000        /* 全零持续 2s 判物理静音 */
#define DIR_SWITCH_MS       30          /* 方向切换防爆音间隔 */
#define TX_DIR_WAIT_MS      800         /* 下行 PCM 先于状态机切 TX 到达时
                                         * 等方向切换的上限（防故事首包被丢） */

/* 播放队列项：pcm=NULL 且 is_end=true 为本轮结束标记 */
typedef struct {
    int16_t *pcm;
    size_t samples;
    bool is_end;
} play_item_t;

/* ---------------- 状态 ---------------- */
static i2s_chan_handle_t s_tx_chan, s_rx_chan;
static QueueHandle_t s_play_queue;
static SemaphoreHandle_t s_dir_lock;
static volatile audio_dir_t s_dir = AUDIO_DIR_OFF;
static volatile float s_volume = AUDIO_DEFAULT_VOLUME;
static volatile float s_play_rms, s_capture_rms;
static volatile bool s_vad_speaking;
static volatile uint32_t s_play_gen;  /* 打断代次：stop 时递增，等待中的播放项立即放弃 */
static bool s_inited;

static audio_event_cb_t s_event_cb;
static void *s_event_ctx;
static audio_pcm_cb_t s_pcm_cb;
static void *s_pcm_ctx;

static void emit_event(audio_event_t ev)
{
    if (s_event_cb) s_event_cb(ev, s_event_ctx);
}

/* 功放静音：GPIO8 开漏，拉低=静音；释放（输出高=高阻）由 1MΩ 上拉到 5V=左右混合 */
static void amp_mute(bool mute)
{
    gpio_set_level(PIN_AMP_SD, mute ? 0 : 1);
}

/* tanh 近似软削波：y = peak * tanh(x/peak)，用有理式近似 tanh 避免 libm 开销。
 * 近似式 tanh(u) ≈ u(27+u²)/(27+9u²)，|u|<=3 内误差 <1%，超出钳到 ±1。 */
static inline float soft_limit(float x)
{
    float u = x / AUDIO_PEAK_LIMIT_FS;
    if (u > 3.0f) u = 3.0f;
    if (u < -3.0f) u = -3.0f;
    float t = u * (27.0f + u * u) / (27.0f + 9.0f * u * u);
    return AUDIO_PEAK_LIMIT_FS * t;
}

/* ---------------- 采集任务（核1，优先级12，栈8KB） ---------------- */
static void audio_rx_task(void *arg)
{
    (void)arg;
    /* 立体声帧缓冲：20ms = 320 帧 x 2 声道 */
    int16_t *stereo = heap_caps_malloc(AUDIO_FRAME_SAMPLES * 2 * sizeof(int16_t),
                                       MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    int16_t mono[AUDIO_FRAME_SAMPLES];
    if (!stereo) { vTaskDelete(NULL); return; }

    float noise_floor = 0.002f;         /* 噪声底 RMS 初值（约 -54dBFS），自适应更新 */
    int loud_frames = 0;
    int64_t last_loud_us = 0;
    int64_t zero_since_us = 0;
    bool mic_muted_reported = false;

    while (1) {
        if (s_dir != AUDIO_DIR_RX) {
            vTaskDelay(pdMS_TO_TICKS(20));
            continue;
        }
        size_t bytes_read = 0;
        esp_err_t err = i2s_channel_read(s_rx_chan, stereo,
                                         AUDIO_FRAME_SAMPLES * 2 * sizeof(int16_t),
                                         &bytes_read, pdMS_TO_TICKS(100));
        if (err != ESP_OK || bytes_read == 0) continue;
        size_t frames = bytes_read / (2 * sizeof(int16_t));

        /* 取左声道 + 算 RMS + 全零检测 */
        double sum_sq = 0;
        bool all_zero = true;
        for (size_t i = 0; i < frames; i++) {
            int16_t s = stereo[i * 2];          /* 左声道 */
            mono[i] = s;
            if (s != 0) all_zero = false;
            float f = s / 32768.0f;
            sum_sq += (double)f * f;
        }
        float rms = frames ? (float)sqrt(sum_sq / frames) : 0;
        s_capture_rms = rms;
        int64_t now = esp_timer_get_time();

        /* 物理静音开关检测：MIC_VDD 断开时 SD 下拉，采集全零 */
        if (all_zero) {
            if (zero_since_us == 0) zero_since_us = now;
            if (!mic_muted_reported && now - zero_since_us > MIC_ZERO_MS * 1000) {
                mic_muted_reported = true;
                ESP_LOGW(TAG, "麦克风长时间全零，疑似物理静音开关关闭");
                emit_event(AUDIO_EV_MIC_MUTED);
            }
        } else {
            zero_since_us = 0;
            mic_muted_reported = false;
        }

        /* ---- 能量 VAD ---- */
        float threshold = noise_floor * powf(10.0f, VAD_THRESHOLD_DB / 20.0f);
        if (rms > threshold) {
            loud_frames++;
            last_loud_us = now;
            if (!s_vad_speaking && loud_frames >= VAD_START_FRAMES) {
                s_vad_speaking = true;
                emit_event(AUDIO_EV_VAD_START);
            }
        } else {
            loud_frames = 0;
            if (!s_vad_speaking) {
                /* 待机期滚动估计噪声底：慢速跟踪，防突发噪声抬高阈值 */
                noise_floor = noise_floor * 0.97f + rms * 0.03f;
                if (noise_floor < 0.0003f) noise_floor = 0.0003f;
                if (noise_floor > 0.05f) noise_floor = 0.05f;
            } else if (now - last_loud_us > VAD_SILENCE_MS * 1000) {
                s_vad_speaking = false;
                emit_event(AUDIO_EV_VAD_END);
            }
        }

        /* PCM 帧上报（上层决定是否上行云端） */
        if (s_pcm_cb && frames > 0) s_pcm_cb(mono, frames, s_pcm_ctx);
    }
}

/* ---------------- 播放任务（核1，优先级12，栈8KB） ---------------- */
static void audio_tx_task(void *arg)
{
    (void)arg;
    int16_t *stereo = heap_caps_malloc(TX_CHUNK_SAMPLES * 2 * sizeof(int16_t),
                                       MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    if (!stereo) { vTaskDelete(NULL); return; }

    play_item_t item;
    while (1) {
        if (xQueueReceive(s_play_queue, &item, pdMS_TO_TICKS(100)) != pdTRUE) {
            s_play_rms = 0;
            continue;
        }
        if (item.is_end) {
            s_play_rms = 0;
            emit_event(AUDIO_EV_PLAY_DONE);
            continue;
        }
        if (!item.pcm) continue;

        /* 下行 PCM 可能先于状态机处理 reply_meta 到达（音频方向还是
         * OFF/RX）：等方向切到 TX 再播，不要直接丢弃——旧实现在此把
         * 睡前故事 push 的音频整段吞掉（2026-12-27 评审 P0-3）。
         * 等待期间被打断（代次变化）或超时仍非 TX（OTA/配网/低电等
         * 明确拒绝说话的状态）才丢弃并打日志。 */
        uint32_t gen = s_play_gen;
        int waited_ms = 0;
        while (s_dir != AUDIO_DIR_TX && gen == s_play_gen &&
               waited_ms < TX_DIR_WAIT_MS) {
            vTaskDelay(pdMS_TO_TICKS(10));
            waited_ms += 10;
        }
        if (s_dir != AUDIO_DIR_TX || gen != s_play_gen) {
            ESP_LOGW(TAG, "丢弃下行 PCM %u 样本（方向=%d 等待=%dms 打断=%d）",
                     (unsigned)item.samples, s_dir, waited_ms,
                     gen != s_play_gen);
            free(item.pcm);
            continue;
        }

        /* 分块播放；方向被切走（打断）时丢弃剩余 */
        size_t offset = 0;
        while (offset < item.samples && s_dir == AUDIO_DIR_TX &&
               gen == s_play_gen) {
            size_t chunk = item.samples - offset;
            if (chunk > TX_CHUNK_SAMPLES) chunk = TX_CHUNK_SAMPLES;
            double sum_sq = 0;
            float vol = s_volume;
            for (size_t i = 0; i < chunk; i++) {
                float x = item.pcm[offset + i] / 32768.0f * vol;
                float y = soft_limit(x);
                int16_t out = (int16_t)lroundf(y * 32767.0f);
                stereo[i * 2] = out;        /* 左 */
                stereo[i * 2 + 1] = out;    /* 右（功放左右混合） */
                sum_sq += (double)y * y;
            }
            s_play_rms = (float)sqrt(sum_sq / chunk);
            size_t bytes_written = 0;
            esp_err_t err = i2s_channel_write(s_tx_chan, stereo,
                                              chunk * 2 * sizeof(int16_t),
                                              &bytes_written, pdMS_TO_TICKS(200));
            if (err != ESP_OK) {
                ESP_LOGW(TAG, "i2s 写失败 %s", esp_err_to_name(err));
                break;
            }
            offset += chunk;
        }
        free(item.pcm);
    }
}

/* ---------------- 对外接口 ---------------- */
esp_err_t audio_init(void)
{
    if (s_inited) return ESP_OK;
    s_dir_lock = xSemaphoreCreateMutex();
    s_play_queue = xQueueCreate(PLAY_QUEUE_LEN, sizeof(play_item_t));
    if (!s_dir_lock || !s_play_queue) return ESP_ERR_NO_MEM;

    /* 功放静音脚：开漏输出，先静音再启 I2S，防上电爆音 */
    gpio_config_t sd_cfg = {
        .pin_bit_mask = 1ULL << PIN_AMP_SD,
        .mode = GPIO_MODE_OUTPUT_OD,
        .pull_up_en = GPIO_PULLUP_DISABLE,   /* 靠板上 1MΩ 上拉到 5V */
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_DISABLE,
    };
    ESP_ERROR_CHECK(gpio_config(&sd_cfg));
    amp_mute(true);

    /* 一个通道组同时建 tx+rx，共用 BCLK/WS */
    i2s_chan_config_t chan_cfg = I2S_CHANNEL_DEFAULT_CONFIG(I2S_NUM_0, I2S_ROLE_MASTER);
    chan_cfg.dma_desc_num = 6;
    chan_cfg.dma_frame_num = 256;            /* 256 帧 = 16ms @16kHz */
    ESP_ERROR_CHECK(i2s_new_channel(&chan_cfg, &s_tx_chan, &s_rx_chan));

    i2s_std_config_t std_cfg = {
        .clk_cfg = I2S_STD_CLK_DEFAULT_CONFIG(AUDIO_SAMPLE_RATE),
        .slot_cfg = I2S_STD_PHILIPS_SLOT_DEFAULT_CONFIG(I2S_DATA_BIT_WIDTH_16BIT,
                                                        I2S_SLOT_MODE_STEREO),
        .gpio_cfg = {
            .mclk = I2S_GPIO_UNUSED,
            .bclk = PIN_I2S_BCLK, .ws = PIN_I2S_WS,
            .dout = PIN_AMP_DIN, .din = PIN_MIC_SD,
            .invert_flags = { .bclk_inv = false, .ws_inv = false },
        },
    };
    ESP_ERROR_CHECK(i2s_channel_init_std_mode(s_tx_chan, &std_cfg));
    ESP_ERROR_CHECK(i2s_channel_init_std_mode(s_rx_chan, &std_cfg));
    /* 初始化后两通道均处于 disable 状态，方向 OFF */

    xTaskCreatePinnedToCore(audio_rx_task, "audio_in", 8192, NULL, 12, NULL, 1);
    xTaskCreatePinnedToCore(audio_tx_task, "audio_out", 8192, NULL, 12, NULL, 1);

    s_inited = true;
    ESP_LOGI(TAG, "I2S %dHz/16bit 半双工初始化完成（功放静音）", AUDIO_SAMPLE_RATE);
    return ESP_OK;
}

void audio_set_event_cb(audio_event_cb_t cb, void *ctx)
{
    s_event_cb = cb;
    s_event_ctx = ctx;
}

void audio_set_pcm_cb(audio_pcm_cb_t cb, void *ctx)
{
    s_pcm_cb = cb;
    s_pcm_ctx = ctx;
}

esp_err_t audio_dir_set(audio_dir_t dir)
{
    if (!s_inited) return ESP_ERR_INVALID_STATE;
    xSemaphoreTake(s_dir_lock, portMAX_DELAY);
    if (dir == s_dir) {
        xSemaphoreGive(s_dir_lock);
        return ESP_OK;
    }
    /* 切换序列：静音 -> 停双通道（清 DMA）-> 间隔 30ms -> 启目标 -> 解除静音 */
    amp_mute(true);
    s_dir = AUDIO_DIR_OFF;                  /* 先让收发任务停手 */
    i2s_channel_disable(s_tx_chan);
    i2s_channel_disable(s_rx_chan);
    vTaskDelay(pdMS_TO_TICKS(DIR_SWITCH_MS));

    esp_err_t err = ESP_OK;
    if (dir == AUDIO_DIR_RX) {
        err = i2s_channel_enable(s_rx_chan);
        s_vad_speaking = false;
    } else if (dir == AUDIO_DIR_TX) {
        err = i2s_channel_enable(s_tx_chan);
        if (err == ESP_OK) amp_mute(false); /* 播放方向才解除静音 */
    }
    if (err == ESP_OK) s_dir = dir;
    else ESP_LOGE(TAG, "方向切换失败 dir=%d %s", dir, esp_err_to_name(err));

    xSemaphoreGive(s_dir_lock);
    return err;
}

audio_dir_t audio_dir_get(void) { return s_dir; }

esp_err_t audio_play_pcm(const int16_t *pcm, size_t samples)
{
    if (!s_inited || !pcm || samples == 0) return ESP_ERR_INVALID_ARG;
    play_item_t item = { .samples = samples, .is_end = false };
    item.pcm = heap_caps_malloc(samples * sizeof(int16_t),
                                MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!item.pcm) item.pcm = malloc(samples * sizeof(int16_t));
    if (!item.pcm) return ESP_ERR_NO_MEM;
    memcpy(item.pcm, pcm, samples * sizeof(int16_t));
    if (xQueueSend(s_play_queue, &item, 0) != pdTRUE) {
        free(item.pcm);
        return ESP_ERR_NO_MEM;              /* 队列满：上层丢弃/退避，不要死等 */
    }
    return ESP_OK;
}

esp_err_t audio_play_end(void)
{
    if (!s_inited) return ESP_ERR_INVALID_STATE;
    play_item_t item = { .pcm = NULL, .samples = 0, .is_end = true };
    return xQueueSend(s_play_queue, &item, pdMS_TO_TICKS(500)) == pdTRUE
               ? ESP_OK : ESP_ERR_TIMEOUT;
}

void audio_stop_playback(void)
{
    if (!s_inited) return;
    s_play_gen++;   /* 让正在等方向/播放的当前项立即放弃 */
    play_item_t item;
    while (xQueueReceive(s_play_queue, &item, 0) == pdTRUE) {
        if (item.pcm) free(item.pcm);
    }
    s_play_rms = 0;
}

void audio_set_volume(float vol01)
{
    if (vol01 < 0) vol01 = 0;
    if (vol01 > 1) vol01 = 1;
    s_volume = vol01;
}

float audio_get_volume(void) { return s_volume; }
float audio_get_play_rms(void) { return s_play_rms; }
float audio_get_capture_rms(void) { return s_capture_rms; }
bool audio_vad_is_speaking(void) { return s_vad_speaking; }

void audio_register_cb(audio_event_cb_t cb) { audio_set_event_cb(cb, NULL); }
