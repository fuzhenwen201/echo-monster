/*
 * imu.h —— QMI8658A 六轴 IMU（I2C）与手势识别
 *
 * 依据：《05-固件方案.md》第 4.3 节。
 * 硬件事实：I2C 地址 0x6A（SA0 上拉），SDA=GPIO17/SCL=GPIO18，板上 2.2kΩ 上拉
 * （不用内部上拉），INT1=GPIO41、INT2=GPIO47。
 * 手势在固件层识别（不依赖芯片内置算法），事件回调上报，去抖 800ms。
 */
#ifndef IMU_H
#define IMU_H

#include <stdbool.h>
#include <stdint.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    IMU_EV_SHAKE = 0,   /* 摇晃：模长 300ms 内 3 次 >1.8g 且方向交替 */
    IMU_EV_PICKUP,      /* 拿起：偏离 1g >0.35g 持续 200ms 后回到 1g 附近 */
    IMU_EV_PUTDOWN,     /* 放下：拿起后静止回到 1g 附近持续 500ms */
    IMU_EV_TILT_LEFT,   /* 左倾 >25° 持续 500ms（歪头好奇） */
    IMU_EV_TILT_RIGHT,  /* 右倾 >25° 持续 500ms */
    IMU_EV_KNOCK,       /* 敲击：模长尖峰 >2.5g 且持续 <80ms */
} imu_event_t;

/* 一帧六轴数据（已换算：加速度 g，角速度 °/s） */
typedef struct {
    float ax, ay, az;   /* g，静止时模长约 1 */
    float gx, gy, gz;   /* dps */
    float accel_mag;    /* 加速度模长 g */
    float roll_deg;     /* 横滚角（静止时由重力向量算） */
    float pitch_deg;    /* 俯仰角 */
} imu_sample_t;

typedef void (*imu_event_cb_t)(imu_event_t ev, const imu_sample_t *sample, void *ctx);

/**
 * 初始化 I2C 总线与 QMI8658A：读 WHO_AM_I(0x00) 应为 0x05，软复位，
 * 加速度 ±8g/125Hz、陀螺 ±512dps/125Hz，使能双传感器，启动 125Hz 轮询任务。
 * WHO_AM_I 不符返回 ESP_ERR_NOT_FOUND（先查 SA0 电平与上拉，不要盲目重试）。
 */
esp_err_t imu_init(void);

/** 注册事件回调（回调在 imu 任务上下文，勿阻塞）。 */
void imu_set_event_cb(imu_event_cb_t cb, void *ctx);

/** imu_set_event_cb 的别名（ctx=NULL）。 */
void imu_register_cb(imu_event_cb_t cb);

/** 读最新一帧数据（任务缓存，非阻塞）。未初始化返回 ESP_ERR_INVALID_STATE。 */
esp_err_t imu_read(imu_sample_t *out);

/**
 * 舵机动作屏蔽窗：ears 动作期间调用 imu_set_mask_ms(300)，
 * 窗口内屏蔽摇晃/敲击判定，防耳朵振动误触发（05 文档 4.3 第 5 点）。
 */
void imu_set_mask_ms(uint32_t ms);

#ifdef __cplusplus
}
#endif

#endif /* IMU_H */
