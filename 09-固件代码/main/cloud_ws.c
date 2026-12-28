/**
 * @file cloud_ws.c
 * @brief WebSocket 云端链路实现（05-固件方案.md 第 6 节）
 *
 * - esp_websocket_client 连 wss，地址/token/device_id 从 NVS "echo" 读
 * - hello / utterance_start / utterance_end / event JSON 发送
 * - 上行 PCM 二进制帧恰好 640 字节（20ms/320 样本）
 * - 下行解析 reply_meta / asr_partial / reply_end / push / error，
 *   未知 type/emotion/ear_action/led 容错（文档 6.3 字段约定）
 * - 下行 PCM 经 300ms 抖动缓冲后转 audio_play_pcm，并算 RMS 驱动口型
 *   （文档第 8 节：每帧更新、平滑系数 0.5）
 * - 心跳 ping 20s（组件 ping_interval_sec）；断线指数退避重连
 *   1/2/5/10/30s 封顶（disable_auto_reconnect + 自有管理任务）
 * - WebSocket 分片帧（payload_offset/payload_len）重组后再解析
 *
 * 【接口假设】audio_play_pcm(const int16_t*, size_t) 非阻塞入队；
 * face_set_mouth(float)；power_battery_percent() 0~100/未知 -1；
 * provision.h 提供 bool wifi_is_connected(void)。
 * TLS 证书校验用 IDF 证书包（esp_crt_bundle），根证书不硬编码。
 */
#include "cloud_ws.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include "cJSON.h"
#include "esp_app_desc.h"
#include "esp_crt_bundle.h"
#include "esp_log.h"
#include "esp_mac.h"
#include "esp_timer.h"
#include "esp_websocket_client.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "nvs.h"

#include "audio.h"
#include "face.h"
#include "power.h"
#include "provision.h"

static const char *TAG = "cloud_ws";

#define NVS_NS            "echo"
#define PCM_FRAME_SAMPLES 320              /* 20ms @16kHz */
#define JITTER_SAMPLES    4800             /* 300ms 抖动缓冲起播 */
#define JITTER_CAP        16000            /* 1s 上限，防服务端突发溢出 */
#define REASSEMBLY_CAP    16384            /* 单帧重组缓冲上限 */
#define SEND_TIMEOUT_MS   200

static cloud_event_cb_t s_cb;
static esp_websocket_client_handle_t s_client;
static volatile bool s_connected;
static volatile bool s_running;
static SemaphoreHandle_t s_disconnect_sem; /* 管理任务等断线信号 */
static int s_persona_ver;
static char s_utt_id[40];
static uint32_t s_utt_seq;

/* 上行拼帧余量 */
static int16_t s_up_remain[PCM_FRAME_SAMPLES];
static size_t s_up_remain_n;

/* 下行抖动缓冲与口型平滑 */
static int16_t *s_jitter;
static size_t s_jitter_n;
static bool s_jitter_started;   /* 本轮是否已起播 */
static bool s_audio_started;    /* 本轮是否已报 AUDIO_START */
static float s_mouth_smooth;

/* 分片重组缓冲 */
static uint8_t *s_reasm;
static size_t s_reasm_n;
static int s_reasm_opcode;

void cloud_ws_register_cb(cloud_event_cb_t cb) { s_cb = cb; }
bool cloud_ws_is_connected(void) { return s_connected; }
void cloud_ws_set_persona_ver(int ver) { s_persona_ver = ver; }

static void notify(cloud_event_t *ev)
{
    if (s_cb) s_cb(ev);
}

/* ================= NVS 配置 ================= */

static bool nvs_read_str(const char *key, char *buf, size_t cap)
{
    nvs_handle_t h;
    if (nvs_open(NVS_NS, NVS_READONLY, &h) != ESP_OK) return false;
    size_t len = cap;
    esp_err_t err = nvs_get_str(h, key, buf, &len);
    nvs_close(h);
    return err == ESP_OK && buf[0] != '\0';
}

/** device_id：NVS 优先，缺省 MAC 后 6 位十六进制（文档 6.1）。 */
static void get_device_id(char *buf, size_t cap)
{
    if (nvs_read_str("device_id", buf, cap)) return;
    uint8_t mac[6] = {0};
    esp_read_mac(mac, ESP_MAC_WIFI_STA);
    snprintf(buf, cap, "%02x%02x%02x", mac[3], mac[4], mac[5]);
}

static int64_t now_ts(void)
{
    time_t t = time(NULL);
    /* 未校时（<2024 年）时退回开机秒数，服务端只作参考 */
    if (t < 1704067200) return esp_timer_get_time() / 1000000;
    return (int64_t)t;
}

/* ================= 发送 ================= */

static esp_err_t send_json(cJSON *root)
{
    if (!s_connected || !s_client) {
        cJSON_Delete(root);
        return ESP_ERR_INVALID_STATE;
    }
    char *txt = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    if (!txt) return ESP_ERR_NO_MEM;
    int sent = esp_websocket_client_send_text(
        s_client, txt, (int)strlen(txt), pdMS_TO_TICKS(SEND_TIMEOUT_MS));
    free(txt);
    return sent >= 0 ? ESP_OK : ESP_FAIL;
}

static esp_err_t send_hello(void)
{
    char device_id[32];
    get_device_id(device_id, sizeof(device_id));
    const esp_app_desc_t *desc = esp_app_get_description();

    cJSON *root = cJSON_CreateObject();
    cJSON_AddStringToObject(root, "type", "hello");
    cJSON_AddStringToObject(root, "device_id", device_id);
    cJSON_AddStringToObject(root, "fw", desc ? desc->version : "0.0.0");
    cJSON *audio = cJSON_AddObjectToObject(root, "audio");
    cJSON_AddNumberToObject(audio, "rate", 16000);
    cJSON_AddNumberToObject(audio, "bits", 16);
    cJSON_AddNumberToObject(audio, "ch", 1);
    cJSON_AddStringToObject(audio, "codec", "pcm");
    cJSON_AddNumberToObject(root, "persona_ver", s_persona_ver);
    int batt = power_battery_percent();
    cJSON_AddNumberToObject(root, "battery", batt >= 0 ? batt : 0);
    /* power 驱动未提供充电信号，暂报 false（上板后若有 VBUS 检测再接） */
    cJSON_AddBoolToObject(root, "charging", false);
    ESP_LOGI(TAG, "发送 hello device_id=%s fw=%s battery=%d",
             device_id, desc ? desc->version : "?", batt);
    return send_json(root);
}

esp_err_t cloud_ws_send_utterance_start(const char *trigger)
{
    /* utt_id 形如 u-20261226-0001；未校时用开机秒数占位 */
    time_t t = time(NULL);
    struct tm tmv;
    if (t >= 1704067200 && localtime_r(&t, &tmv)) {
        snprintf(s_utt_id, sizeof(s_utt_id), "u-%04d%02d%02d-%04lu",
                 tmv.tm_year + 1900, tmv.tm_mon + 1, tmv.tm_mday,
                 (unsigned long)(++s_utt_seq % 10000));
    } else {
        snprintf(s_utt_id, sizeof(s_utt_id), "u-boot%lld-%04lu",
                 (long long)(esp_timer_get_time() / 1000000),
                 (unsigned long)(++s_utt_seq % 10000));
    }
    s_up_remain_n = 0;
    s_audio_started = false;
    s_jitter_started = false;
    s_jitter_n = 0;

    cJSON *root = cJSON_CreateObject();
    cJSON_AddStringToObject(root, "type", "utterance_start");
    cJSON_AddStringToObject(root, "utt_id", s_utt_id);
    cJSON_AddStringToObject(root, "trigger", trigger ? trigger : "touch");
    return send_json(root);
}

esp_err_t cloud_ws_send_utterance_end(uint32_t duration_ms)
{
    cJSON *root = cJSON_CreateObject();
    cJSON_AddStringToObject(root, "type", "utterance_end");
    cJSON_AddStringToObject(root, "utt_id", s_utt_id);
    cJSON_AddNumberToObject(root, "duration_ms", duration_ms);
    return send_json(root);
}

esp_err_t cloud_ws_send_event(const char *name, int battery)
{
    cJSON *root = cJSON_CreateObject();
    cJSON_AddStringToObject(root, "type", "event");
    cJSON_AddStringToObject(root, "event", name ? name : "");
    cJSON_AddNumberToObject(root, "ts", (double)now_ts());
    if (battery >= 0) cJSON_AddNumberToObject(root, "battery", battery);
    return send_json(root);
}

esp_err_t cloud_ws_send_pcm(const int16_t *mono, size_t samples)
{
    if (!s_connected || !s_client) return ESP_ERR_INVALID_STATE;
    size_t off = 0;
    /* 先拼满上一帧余量，保证每帧恰好 320 样本/640 字节 */
    if (s_up_remain_n > 0) {
        size_t need = PCM_FRAME_SAMPLES - s_up_remain_n;
        size_t take = samples < need ? samples : need;
        memcpy(s_up_remain + s_up_remain_n, mono, take * sizeof(int16_t));
        s_up_remain_n += take;
        off += take;
        if (s_up_remain_n == PCM_FRAME_SAMPLES) {
            esp_websocket_client_send_bin(
                s_client, (const char *)s_up_remain,
                PCM_FRAME_SAMPLES * 2, pdMS_TO_TICKS(SEND_TIMEOUT_MS));
            s_up_remain_n = 0;
        }
    }
    while (samples - off >= PCM_FRAME_SAMPLES) {
        int sent = esp_websocket_client_send_bin(
            s_client, (const char *)(mono + off), PCM_FRAME_SAMPLES * 2,
            pdMS_TO_TICKS(SEND_TIMEOUT_MS));
        if (sent < 0) {
            ESP_LOGW(TAG, "上行 PCM 发送失败，丢帧");
            return ESP_FAIL;
        }
        off += PCM_FRAME_SAMPLES;
    }
    if (off < samples) {
        s_up_remain_n = samples - off;
        memcpy(s_up_remain, mono + off, s_up_remain_n * sizeof(int16_t));
    }
    return ESP_OK;
}

/* ================= 下行解析 ================= */

static face_emotion_t parse_emotion(const char *s)
{
    if (!s) return FACE_NEUTRAL;
    if (!strcmp(s, "happy")) return FACE_HAPPY;
    if (!strcmp(s, "excited")) return FACE_EXCITED;
    if (!strcmp(s, "comfort")) return FACE_COMFORT;
    if (!strcmp(s, "sad")) return FACE_SAD;
    if (!strcmp(s, "surprised")) return FACE_SURPRISED;
    if (!strcmp(s, "sleepy")) return FACE_SLEEPY;
    if (!strcmp(s, "dizzy")) return FACE_DIZZY;
    if (!strcmp(s, "love")) return FACE_LOVE;
    if (!strcmp(s, "thinking")) return FACE_THINKING;
    if (!strcmp(s, "focus")) return FACE_FOCUS;
    if (strcmp(s, "neutral") != 0) {
        ESP_LOGW(TAG, "未知 emotion \"%s\"，按 neutral 处理", s);
    }
    return FACE_NEUTRAL;   /* 向前兼容（文档 6.3） */
}

static ear_action_t parse_ear(const char *s)
{
    if (!s) return EAR_NONE;
    if (!strcmp(s, "perk")) return EAR_PERK;
    if (!strcmp(s, "droop_slow")) return EAR_DROOP_SLOW;
    if (!strcmp(s, "wiggle")) return EAR_WIGGLE;
    if (!strcmp(s, "flap_happy")) return EAR_FLAP_HAPPY;
    if (!strcmp(s, "tilt_left")) return EAR_TILT_LEFT;
    if (!strcmp(s, "tilt_right")) return EAR_TILT_RIGHT;
    if (!strcmp(s, "sleep_fold")) return EAR_SLEEP_FOLD;
    if (strcmp(s, "none") != 0) ESP_LOGW(TAG, "未知 ear_action \"%s\"", s);
    return EAR_NONE;
}

static void parse_led(const char *s, cloud_event_t *ev)
{
    ev->led = LEDS_EFFECT_BREATHE;
    ev->has_led_color = false;
    if (!s) return;
    if (s[0] == '#' && strlen(s) == 7) {          /* #RRGGBB 直给颜色 */
        unsigned rgb = 0;
        if (sscanf(s + 1, "%06x", &rgb) == 1) {
            ev->has_led_color = true;
            ev->led_r = (rgb >> 16) & 0xFF;
            ev->led_g = (rgb >> 8) & 0xFF;
            ev->led_b = rgb & 0xFF;
            return;
        }
    }
    if (!strcmp(s, "off")) ev->led = LEDS_EFFECT_OFF;
    else if (!strcmp(s, "warm")) ev->led = LEDS_EFFECT_WARM;
    else if (!strcmp(s, "cool")) ev->led = LEDS_EFFECT_COOL;
    else if (!strcmp(s, "rainbow")) ev->led = LEDS_EFFECT_RAINBOW;
    else if (!strcmp(s, "breathe")) ev->led = LEDS_EFFECT_BREATHE;
    else if (!strcmp(s, "flow")) ev->led = LEDS_EFFECT_FLOW;
    else if (!strcmp(s, "blink")) ev->led = LEDS_EFFECT_BLINK;
    else ESP_LOGW(TAG, "未知 led \"%s\"，按 breathe 处理", s);
}

static const char *json_str(cJSON *obj, const char *key)
{
    cJSON *item = cJSON_GetObjectItemCaseSensitive(obj, key);
    return (item && cJSON_IsString(item)) ? item->valuestring : NULL;
}

static void copy_str(char *dst, size_t cap, const char *src)
{
    if (!src) { dst[0] = '\0'; return; }
    strncpy(dst, src, cap - 1);
    dst[cap - 1] = '\0';
}

/** 把抖动缓冲刷给功放并算 RMS 驱动口型。 */
static void jitter_flush(void)
{
    if (s_jitter_n == 0) return;
    double acc = 0;
    for (size_t i = 0; i < s_jitter_n; i++) {
        double v = s_jitter[i] / 32768.0;
        acc += v * v;
    }
    float rms = (float)sqrt(acc / (double)s_jitter_n);
    /* RMS 0~0.5 映射张口 0~1，平滑系数 0.5（文档第 8 节） */
    float target = rms * 2.0f;
    if (target > 1.0f) target = 1.0f;
    s_mouth_smooth = s_mouth_smooth * 0.5f + target * 0.5f;
    face_set_mouth(s_mouth_smooth);

    audio_play_pcm(s_jitter, s_jitter_n);
    s_jitter_n = 0;
}

static void on_downlink_pcm(const int16_t *pcm, size_t samples)
{
    if (!s_audio_started) {
        s_audio_started = true;
        cloud_event_t ev = { .type = CLOUD_EV_AUDIO_START,
                             .emotion = FACE_NEUTRAL };
        copy_str(ev.utt_id, sizeof(ev.utt_id), s_utt_id);
        notify(&ev);   /* 状态机 THINK -> SPEAK（抖动缓冲给它留出时间） */
    }
    size_t off = 0;
    while (off < samples) {
        size_t room = JITTER_CAP - s_jitter_n;
        size_t take = (samples - off) < room ? (samples - off) : room;
        memcpy(s_jitter + s_jitter_n, pcm + off, take * sizeof(int16_t));
        s_jitter_n += take;
        off += take;
        if (s_jitter_started || s_jitter_n >= JITTER_SAMPLES ||
            s_jitter_n >= JITTER_CAP) {
            s_jitter_started = true;
            jitter_flush();
        }
    }
}

static void handle_text_frame(const char *data, size_t len)
{
    cJSON *root = cJSON_ParseWithLength(data, len);
    if (!root) {
        ESP_LOGW(TAG, "下行 JSON 解析失败，忽略");
        return;
    }
    const char *type = json_str(root, "type");
    cloud_event_t ev;
    memset(&ev, 0, sizeof(ev));
    ev.emotion = FACE_NEUTRAL;
    ev.led = LEDS_EFFECT_BREATHE;
    copy_str(ev.utt_id, sizeof(ev.utt_id), json_str(root, "utt_id"));

    if (!type) {
        ESP_LOGW(TAG, "下行消息无 type，忽略");
    } else if (!strcmp(type, "reply_meta")) {
        ev.type = CLOUD_EV_REPLY_META;
        ev.emotion = parse_emotion(json_str(root, "emotion"));
        ev.ear_action = parse_ear(json_str(root, "ear_action"));
        parse_led(json_str(root, "led"), &ev);
        cJSON *er = cJSON_GetObjectItemCaseSensitive(root, "expect_reply");
        ev.expect_reply = er && cJSON_IsTrue(er);
        copy_str(ev.text, sizeof(ev.text), json_str(root, "text"));
        notify(&ev);
    } else if (!strcmp(type, "asr_partial")) {
        ev.type = CLOUD_EV_ASR_PARTIAL;
        copy_str(ev.text, sizeof(ev.text), json_str(root, "text"));
        notify(&ev);
    } else if (!strcmp(type, "reply_end")) {
        jitter_flush();            /* 刷尾巴音频 */
        audio_play_end();          /* 标记播完，驱动队列空后报 PLAY_DONE */
        s_mouth_smooth = 0.0f;
        face_set_mouth(0.0f);
        s_jitter_started = false;
        s_audio_started = false;
        ev.type = CLOUD_EV_REPLY_END;
        notify(&ev);
    } else if (!strcmp(type, "push")) {
        ev.type = CLOUD_EV_PUSH;
        copy_str(ev.code, sizeof(ev.code), json_str(root, "kind"));
        copy_str(ev.text, sizeof(ev.text), json_str(root, "text"));
        ev.emotion = parse_emotion(json_str(root, "emotion"));
        notify(&ev);
    } else if (!strcmp(type, "error")) {
        ev.type = CLOUD_EV_ERROR;
        copy_str(ev.code, sizeof(ev.code), json_str(root, "code"));
        copy_str(ev.text, sizeof(ev.text), json_str(root, "message"));
        cJSON *retry = cJSON_GetObjectItemCaseSensitive(root, "retry");
        ev.retry = retry && cJSON_IsTrue(retry);
        ESP_LOGW(TAG, "云端 error code=%s message=%s retry=%d",
                 ev.code, ev.text, ev.retry);
        notify(&ev);
    } else {
        /* 未知 type 只打日志，不断开连接（文档 6.3） */
        ESP_LOGI(TAG, "忽略未知下行 type \"%s\"", type);
    }
    cJSON_Delete(root);
}

/* ================= WebSocket 事件与重连 ================= */

static void ws_event_handler(void *arg, esp_event_base_t base,
                             int32_t event_id, void *event_data)
{
    (void)arg; (void)base;
    esp_websocket_event_data_t *data = event_data;
    switch (event_id) {
    case WEBSOCKET_EVENT_CONNECTED:
        s_connected = true;
        ESP_LOGI(TAG, "WebSocket 已连接");
        send_hello();
        {
            cloud_event_t ev = { .type = CLOUD_EV_CONNECTED,
                                 .emotion = FACE_NEUTRAL };
            notify(&ev);
        }
        break;

    case WEBSOCKET_EVENT_DISCONNECTED:
    case WEBSOCKET_EVENT_ERROR:
        if (s_connected) {
            cloud_event_t ev = { .type = CLOUD_EV_DISCONNECTED,
                                 .emotion = FACE_NEUTRAL };
            notify(&ev);
        }
        s_connected = false;
        s_reasm_n = 0;
        ESP_LOGW(TAG, "WebSocket 断开/错误 (event=%ld)", (long)event_id);
        if (s_disconnect_sem) xSemaphoreGive(s_disconnect_sem);
        break;

    case WEBSOCKET_EVENT_DATA: {
        if (!data || data->data_len <= 0) break;
        int op = data->op_code;
        if (op != 0x01 && op != 0x02) break;   /* 只处理文本/二进制帧 */
        /* 分片重组：payload_offset+data_len==payload_len 为完整帧 */
        if (data->payload_offset == 0) {
            s_reasm_n = 0;
            s_reasm_opcode = op;
        }
        if (s_reasm_n + (size_t)data->data_len > REASSEMBLY_CAP) {
            ESP_LOGW(TAG, "下行帧过大 (%d)，丢弃", data->payload_len);
            s_reasm_n = 0;
            break;
        }
        memcpy(s_reasm + s_reasm_n, data->data_ptr, data->data_len);
        s_reasm_n += data->data_len;
        if (data->payload_offset + data->data_len < data->payload_len) {
            break;   /* 还有后续分片 */
        }
        if (s_reasm_opcode == 0x01) {
            handle_text_frame((const char *)s_reasm, s_reasm_n);
        } else {
            /* PCM 小端 int16，奇数字节截断容错 */
            on_downlink_pcm((const int16_t *)s_reasm, s_reasm_n / 2);
        }
        s_reasm_n = 0;
        break;
    }

    default:
        break;
    }
}

/** 建连一次：读 NVS、拼鉴权头、启动 client。失败返回错误码。 */
static esp_err_t connect_once(void)
{
    /* static：esp_websocket_client 可能只存指针，缓冲须常驻 */
    static char url[256];
    char token[192], device_id[32];
    if (!nvs_read_str("server_url", url, sizeof(url))) {
        ESP_LOGW(TAG, "NVS 无 server_url，云端不连接（离线降级）");
        return ESP_ERR_NOT_FOUND;
    }
    if (!nvs_read_str("device_token", token, sizeof(token))) {
        ESP_LOGW(TAG, "NVS 无 device_token，云端不连接（离线降级）");
        return ESP_ERR_NOT_FOUND;
    }
    get_device_id(device_id, sizeof(device_id));

    static char headers[320];
    snprintf(headers, sizeof(headers),
             "Authorization: Bearer %s\r\nX-Device-Id: %s\r\n",
             token, device_id);

    esp_websocket_client_config_t cfg = {
        .uri = url,
        .headers = headers,
        .crt_bundle_attach = esp_crt_bundle_attach,  /* TLS 证书校验开 */
        .disable_auto_reconnect = true,  /* 自有退避重连（文档 6.1） */
        .ping_interval_sec = 20,         /* 心跳 ping 20s */
        .pingpong_timeout_sec = 10,
        .network_timeout_ms = 10000,
        .buffer_size = 4096,
        .task_stack = 8192,
        .task_prio = 10,
    };
    s_client = esp_websocket_client_init(&cfg);
    if (!s_client) return ESP_ERR_NO_MEM;
    esp_websocket_register_events(s_client, WEBSOCKET_EVENT_ANY,
                                  ws_event_handler, NULL);
    ESP_LOGI(TAG, "连接 %s (device_id=%s)", url, device_id);
    return esp_websocket_client_start(s_client);
}

static void cloud_manager_task(void *arg)
{
    (void)arg;
    static const int backoff_s[] = {1, 2, 5, 10, 30};  /* 文档 6.1 */
    int attempt = 0;
    while (s_running) {
        if (!wifi_is_connected()) {
            vTaskDelay(pdMS_TO_TICKS(1000));   /* 等 WiFi 就绪 */
            continue;
        }
        xSemaphoreTake(s_disconnect_sem, 0);   /* 清旧信号 */
        esp_err_t err = connect_once();
        if (err == ESP_ERR_NOT_FOUND) {
            /* 无配置：等配网写入后重启生效，这里低频重试不刷屏 */
            vTaskDelay(pdMS_TO_TICKS(30000));
            continue;
        }
        if (err != ESP_OK) {
            ESP_LOGW(TAG, "建连失败 %s", esp_err_to_name(err));
        } else {
            /* 等断线信号；连接成功则重置退避 */
            while (s_running) {
                if (xSemaphoreTake(s_disconnect_sem,
                                   pdMS_TO_TICKS(1000)) == pdTRUE) {
                    break;
                }
                if (s_connected) attempt = 0;
            }
        }
        if (s_client) {
            esp_websocket_client_stop(s_client);
            esp_websocket_client_destroy(s_client);
            s_client = NULL;
        }
        s_connected = false;
        if (!s_running) break;
        int wait_s = backoff_s[attempt < 4 ? attempt : 4];
        if (attempt < 4) attempt++;
        ESP_LOGI(TAG, "%ds 后重连云端", wait_s);
        vTaskDelay(pdMS_TO_TICKS(wait_s * 1000));
    }
    vTaskDelete(NULL);
}

esp_err_t cloud_ws_start(void)
{
    if (s_running) return ESP_OK;
    if (!s_jitter) {
        s_jitter = malloc(JITTER_CAP * sizeof(int16_t));
        s_reasm = malloc(REASSEMBLY_CAP);
        if (!s_jitter || !s_reasm) return ESP_ERR_NO_MEM;
    }
    if (!s_disconnect_sem) {
        s_disconnect_sem = xSemaphoreCreateBinary();
        if (!s_disconnect_sem) return ESP_ERR_NO_MEM;
    }
    s_running = true;
    /* 文档第 3 节：cloud_ws 核心 0、优先级 10、栈 12KB */
    BaseType_t ok = xTaskCreatePinnedToCore(cloud_manager_task, "cloud_ws",
                                            12288, NULL, 10, NULL, 0);
    if (ok != pdPASS) {
        s_running = false;
        return ESP_ERR_NO_MEM;
    }
    return ESP_OK;
}

void cloud_ws_stop(void)
{
    s_running = false;
    s_connected = false;
    if (s_disconnect_sem) xSemaphoreGive(s_disconnect_sem);
    if (s_client) esp_websocket_client_stop(s_client);
}
