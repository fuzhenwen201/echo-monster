# main 组件注册：源码清单与 05-固件方案.md 第 3 节模块划分对应。
# 注意：audio.c 为采集+播放合并文件（方案文档中拆为 audio_in/audio_out，
# 本工程合并实现，见 README「目录结构」说明）；其余文件一一对应。
# 新增 .c 时在此显式登记（不用 GLOB，避免新增文件未被 CMake 感知而漏编）。
idf_component_register(
    SRCS
        "main.c"          # app_main：初始化顺序 + 启动各任务
        "app_state.c"     # 状态机（方案第 5 节），全局唯一状态源
        "cloud_ws.c"      # WebSocket 连接、协议收发、重连（方案第 6 节）
        "provision.c"     # SoftAP 配网 + NVS 存 WiFi 凭据（方案 10.1）
        "ota.c"           # HTTPS OTA + 回滚确认（方案 10.2）
        "persona_cache.c" # 人设/碎片本地缓存读写 SPIFFS（方案第 7 节）
        "face.c"          # ST7789 屏幕驱动 + 表情动画（方案第 8 节）
        "audio.c"         # ICS-43434 采集/VAD + MAX98357A 播放/限幅（方案 4.1）
        "imu.c"           # QMI8658A 驱动 + 手势识别（方案 4.3）
        "touch.c"         # TTP223 摸头（中断+消抖+长按，方案 4.4）
        "leds.c"          # WS2812B 氛围灯效果（方案 4.4）
        "ears.c"          # 舵机 PWM、动作序列、电源使能（方案第 9 节）
        "power.c"         # 电池 ADC、电量估算、IP5306 防休眠（方案第 11 节）
    INCLUDE_DIRS "."
    REQUIRES
        # 网络与云端
        esp_wifi
        esp_netif
        esp_event
        lwip
        esp_http_server   # 配网 captive portal
        esp_https_ota     # OTA
        app_update        # OTA 分区/回滚 API
        mbedtls           # WSS TLS
        esp_websocket_client  # 托管组件，见 idf_component.yml
        # 存储与协议
        nvs_flash
        spiffs            # storage 分区：人设/碎片缓存、离线提示音
        json              # cJSON，协议解析
        # 外设驱动
        driver            # i2s_std / i2c_master / ledc / gpio
        esp_adc           # 电池电压 ADC + 校准
        esp_lcd           # ST7789 面板驱动
        led_strip         # 托管组件，WS2812B（RMT），见 idf_component.yml
        # 系统
        esp_timer
        esp_system
        freertos
        log
)
