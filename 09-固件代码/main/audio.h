/*
 * audio.h —— I2S 音频（采集 + 播放合并，半双工）
 *
 * 依据：《05-固件方案.md》第 4.1 节。
 * 硬件事实：ICS-43434 与 MAX98357A 共用 BCLK(GPIO4)/WS(GPIO5)；
 * 麦克风左声道（GPIO6），功放 DIN(GPIO7)，SD_MODE(GPIO8) 开漏拉低静音。
 * 全链路 16kHz / 16bit / 单声道；总线按立体声帧走（采集取左、播放复制双声道）。
 * 事件通过回调函数指针上报，不依赖 app_state。
 */
#ifndef AUDIO_H
#define AUDIO_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

/* 半双工方向：同一时刻只有聆听或说话一个方向活跃，防回声/自激 */
typedef enum {
    AUDIO_DIR_OFF = 0,  /* 双向停，功放静音 */
    AUDIO_DIR_RX,       /* 聆听：采集麦克风 + VAD */
    AUDIO_DIR_TX,       /* 说话：播放队列 PCM，停采 */
} audio_dir_t;

/* 音频事件（回调上报，回调在音频任务上下文执行，勿阻塞、勿做重活） */
typedef enum {
    AUDIO_EV_VAD_START = 0, /* 检测到有人说话（噪声底+12dB 持续 3 帧） */
    AUDIO_EV_VAD_END,       /* 静音 700ms 断句，一轮语音结束 */
    AUDIO_EV_PLAY_DONE,     /* 播放队列播空且收到 audio_play_end() 标记 */
    AUDIO_EV_MIC_MUTED,     /* 长时间全零：物理静音开关断开 MIC_VDD */
} audio_event_t;

typedef void (*audio_event_cb_t)(audio_event_t ev, void *ctx);
/* 采集 PCM 帧回调：20ms 单声道帧（320 样本），仅 RX 方向、VAD 判定后每帧都给，
 * 上层（cloud_ws）决定是否上行。pcm 指针仅回调期间有效，需拷贝再异步使用。 */
typedef void (*audio_pcm_cb_t)(const int16_t *pcm, size_t samples, void *ctx);

/**
 * 初始化 I2S 通道组（tx+rx 共用时钟）、功放静音脚、播放队列与收发任务。
 * 初始化后方向为 OFF、功放静音。失败返回错误码，调用方降级处理。
 */
esp_err_t audio_init(void);

/** 注册事件回调（可传 NULL 注销）。 */
void audio_set_event_cb(audio_event_cb_t cb, void *ctx);

/** audio_set_event_cb 的别名（ctx=NULL）。 */
void audio_register_cb(audio_event_cb_t cb);

/** 注册采集 PCM 帧回调（可传 NULL 注销）。 */
void audio_set_pcm_cb(audio_pcm_cb_t cb, void *ctx);

/**
 * 切换半双工方向：先静音功放 → 停通道 → 间隔 >=30ms 防爆音 → 启另一方向 → 解除静音。
 * 本函数会阻塞约 30ms，不要在中断/高优先级回调里调用。
 */
esp_err_t audio_dir_set(audio_dir_t dir);
audio_dir_t audio_dir_get(void);

/**
 * 把单声道 PCM 入播放队列（内部拷贝，调用方 buffer 可立即复用）。
 * 播放时做软限幅：乘音量系数后 tanh 近似软削波，峰值钳在 ±0.89FS。
 * 队列满返回 ESP_ERR_NO_MEM（上层应丢弃或等待，不要死等）。
 */
esp_err_t audio_play_pcm(const int16_t *pcm, size_t samples);

/** 标记本轮播放结束：队列播空后上报 AUDIO_EV_PLAY_DONE。 */
esp_err_t audio_play_end(void);

/** 立即停止播放并清空队列（打断说话用），不上报 PLAY_DONE。 */
void audio_stop_playback(void);

/** 音量 0.0~1.0（默认 0.7，见 board.h AUDIO_DEFAULT_VOLUME）。 */
void audio_set_volume(float vol01);
float audio_get_volume(void);

/** 最近一帧播放 RMS（0..1），供 face 口型驱动；无播放时为 0。 */
float audio_get_play_rms(void);
/** 最近一帧采集 RMS（0..1）。 */
float audio_get_capture_rms(void);
/** 当前是否处于 VAD 说话段内。 */
bool audio_vad_is_speaking(void);

#ifdef __cplusplus
}
#endif

#endif /* AUDIO_H */
