# 回声小怪兽 · 固件工程 + 云端参考实现

ESP32-S3 桌面 AI 宠物「回声小怪兽」的代码包：`main/` 是 ESP-IDF 固件，
`server/` 是云端参考服务端（Python，默认全 mock，无 API Key 即可跑通全流程）。
设计依据见上级目录 `05-固件方案.md`，协议、人设、记忆均以该文档为准。

## 目录结构

```
09-固件代码/
├── CMakeLists.txt          # ESP-IDF 工程根（project echo_monster）
├── sdkconfig.defaults      # 关键配置（05 文档 2.3 节，勿随意增删）
├── partitions.csv          # 8MB Flash 双 OTA 分区（05 文档 2.3 节）
├── main/
│   ├── CMakeLists.txt      # 注册全部 .c 与组件依赖
│   ├── idf_component.yml   # esp_websocket_client / led_strip
│   ├── board.h             # 引脚唯一出处（05 文档第 1 节）
│   ├── main.c              # app_main：初始化顺序 + 启动任务
│   ├── app_state.c/.h      # 状态机（05 文档第 5 节）
│   ├── cloud_ws.c/.h       # WebSocket 协议收发、重连（第 6 节）
│   ├── provision.c/.h      # SoftAP 配网（10.1 节）
│   ├── ota.c/.h            # HTTPS OTA + 回滚（10.2 节）
│   ├── persona_cache.c/.h  # 人设/碎片本地缓存（第 7 节）
│   ├── face.c/.h           # ST7789 + 表情动画（第 8 节）
│   ├── audio.c/.h          # 麦克风采集/VAD + 功放播放/限幅（4.1 节）
│   ├── imu.c/.h            # QMI8658A + 手势（4.3 节）
│   ├── touch.c/.h          # TTP223 摸头（4.4 节）
│   ├── leds.c/.h           # WS2812B 氛围灯（4.4 节）
│   ├── ears.c/.h           # 舵机耳朵动作（第 9 节）
│   └── power.c/.h          # 电池/电源模式记录（防休眠靠常开负载，第 11 节）
├── tests/
│   └── test_firmware_routing.py  # 主机侧回归：故事路由/舵机降峰/OTA/保活
└── server/                 # 云端参考实现，见 server/README.md
    ├── server.py           # WebSocket 服务端 ws://0.0.0.0:8765/v1/device
    ├── providers.py        # ASR/LLM/TTS 接口 + Mock + OpenAI 兼容真实实现（BYOK）
    ├── persona.py          # system prompt 构建 + LLM 输出解析
    ├── memory_store.py     # 三层记忆 JSON 存储
    ├── test_client.py      # 协议自测客户端（模拟设备一轮对话）
    ├── .env.example        # BYOK 配置模板（复制为 .env 填自己的 Key）
    └── requirements.txt    # 唯一依赖 websockets
```

> 说明：05 文档模块表把音频拆为 `audio_in.c` / `audio_out.c`，本工程合并为
> `audio.c`（麦克风与功放共用 I2S 时钟、半双工，合并管理更不易出错），
> `main/CMakeLists.txt` 已按此登记。

## 编译与烧录（固件）

前置：ESP-IDF **v5.3.x**（固定小版本，05 文档 2.1 节）。

```bash
# 1. 安装工具链（Linux/macOS；Windows 用官方离线安装器选 v5.3）
git clone -b v5.3.2 --recursive https://github.com/espressif/esp-idf.git ~/esp/esp-idf
~/esp/esp-idf/install.sh esp32s3
. ~/esp/esp-idf/export.sh

# 2. 在本目录（09-固件代码/）构建
idf.py set-target esp32s3
idf.py build            # 首次会联网拉取 managed_components（websocket/led_strip）

# 3. 烧录 + 看日志（原生 USB 或 UART0 排针，二选一）
idf.py -p /dev/ttyACM0 flash monitor
```

要点：

- 只提交 `sdkconfig.defaults`，不提交生成的 `sdkconfig`；
  改配置先改 defaults 再删 `sdkconfig` 重新 build。
- 若报 `esp_lcd_new_panel_st7789` 找不到：取消 `main/idf_component.yml`
  中 `esp_lcd_st7789` 一行的注释再 build（05 文档 2.2 节）。
- 首次烧录走串口全量烧；之后升级走 OTA（见下）。

## 配网（SoftAP，05 文档 10.1 节）

1. 新机无凭据自动进配网（已配网设备长摸头 5 秒重新配网，长摸 10 秒恢复出厂）。
2. 手机连热点 `EchoMonster-XXXX`（XXXX=MAC 后四位），浏览器自动弹配网页
   （没弹就手动开 `http://192.168.4.1`）。
3. 选家里 WiFi、填密码、填云端地址与 `device_token`，提交后设备重启连 STA。
4. 凭据存 NVS（`wifi_ssid` / `wifi_pass` / `device_token`），不写死在源码里。

本地演示时云端地址填电脑的局域网 IP，如 `ws://192.168.1.10:8765/v1/device`
（生产环境必须 `wss://` + 证书校验，05 文档 6.1 节）。

## 连云端 + mock 全流程演示（不用真机也能先跑）

```bash
cd server
python3 -m venv .venv && . .venv/bin/activate
pip install -r requirements.txt

# 终端 1：起服务端（默认全 mock，TTS 是蜂鸣模拟音）
TTS_PACE_FACTOR=0 python3 server.py

# 终端 2：自测客户端模拟设备跑一轮 + 睡前故事
python3 test_client.py --bedtime
# 期望输出：asr_partial -> reply_meta -> 音频帧 -> reply_end，最后 PASS
```

真机演示：服务端照常启动，设备配网时云端地址填电脑局域网 IP，
摸头唤醒 → 说话 → VAD 断句（静音 700ms）→ 表情/耳朵/灯按 `reply_meta`
演出并播放回复；长摸头触发睡前故事。MockASR 不听内容、按轮次轮换预置
文本（见 `server/providers.py`），所以演示时「回复」与你说的话无关，
这是预期行为，接真实 ASR 后即正常。

记忆验证：mock 对话几轮后看 `server/data/<device_id>/` 下的
`working.json`、`fragments/<日期>.json`、`long_term.json`——口头禅
（如「绝绝子」）与偏好（如「牛肉面」）应已被抽取写入。

## OTA（05 文档 10.2 节）

- 服务端在 `https://<your-server>/fw/latest.json` 提供
  `{"version": "...", "url": "...", "sha256": "..."}`，版本更高才升级。
- 触发：云端 push `{"type":"push","kind":"ota_check"}`（参考服务端
  `OTA_PUSH_ON_HELLO=1` 时 hello 后下发），或周期检查（开机约 90s 后
  首次、之后每 24h，仅 NVS 配了 `ota_latest_url` 才触发）。
- 仅 IDLE 且电量 >40% 升级（无充电信号，以电量为准）；OTA 状态 180s
  无进度超时退出；新固件自检失败自动回滚，云端连通或 60s 本地自检确认。
- 原型期至少 HTTPS + sha256 校验，禁止明文 HTTP OTA。

## 主机侧回归检查（不用真机）

```bash
python3 tests/test_firmware_routing.py
# 断言：长摸头->push->SPEAK 路由、舵机错峰/限幅/1.2s 通电上限、
# OTA 调用链与超时、无 LED 假保活。证明代码逻辑，不代替上板验证。
```

## 如何接真实 ASR / LLM / TTS（BYOK）

只改服务端配置，固件与协议不动。OpenAI 兼容三件套已实现
（`server/providers.py`），步骤：`cd server && cp .env.example .env`，
填自己的 Key，把对应 `*_PROVIDER` 改成 `openai`：

| 环节 | 环境变量 | 说明 |
|---|---|---|
| ASR | `ASR_API_KEY/BASE_URL/MODEL/LANGUAGE` | Whisper 兼容整句转写 |
| LLM | `LLM_API_KEY/BASE_URL/MODEL` | 通义/DeepSeek/OpenAI 等兼容 chat 接口，模型名必填 |
| TTS | `TTS_API_KEY/BASE_URL/MODEL/VOICE` | 需供应商支持 wav 输出，服务端转 16k PCM 切帧 |

可只换一环、其余留 mock。API Key 只放服务端 `.env`，
**绝不进固件**（固件只持 `device_token`）。套件级快速开始见
`../14-BYOK套件说明/`；真实链路尚未用真实 Key 实测。

时延目标：断句到首包音频 ≤1.5 秒（05 文档 6.4 节）。真实 LLM 建议流式
输出：攒满第一行 JSON 头就发 `reply_meta`，正文边收边按句切分送 TTS；
服务端已支持可选思考填充（`THINKING_FILLER=1`，超时先发 thinking 表情
+「嗯……」）。详见 `server/README.md`。

## 需上板验证清单

代码已按 05 文档实现，但以下事项**必须在真机上验证/标定**，无法靠编译保证：

- [ ] 冷启动 3 秒内点亮启动脸，10 秒内连上 WiFi + 云端进 IDLE
- [ ] 屏幕方向/反色：ST7789 若发白发黑切换 `esp_lcd_panel_invert_color`；
      SPI 40MHz 不稳降 26MHz（4.2 节）
- [ ] I2S 半双工切换无爆音；播放音量限幅后喇叭不破音（4.1 节）
- [ ] VAD 噪声底与 700ms 断句在实际房间噪声下是否误触发/迟断
- [ ] IMU `WHO_AM_I=0x05`、摇晃/拿起/倾斜阈值、舵机动作时误触发屏蔽（4.3 节）
- [ ] 舵机中位偏移标定存 NVS；耳朵机械限位 35°~145° 不顶壳（第 9 节）
- [ ] WS2812B 亮度上限 40% 时整机电流与 IP5306 负载余量（4.4 节）
- [ ] 电池 ADC 读数与万用表偏差 <0.05V；电量曲线粗映射是否可接受（4.4 节）
- [ ] IDLE/SLEEP 实测整机电流并记录；放置整夜不被 IP5306 轻载休眠断电（靠常开负载，无 LED 保活，见第 11 节）；SLEEP 摸头可唤醒
- [ ] 配网全流程（新机/换网/恢复出厂）各走一遍；断网 1 分钟自动重连
- [ ] OTA 升级成功一次 + 故意刷坏包回滚成功一次（13 节验收清单）
- [ ] 摸头唤醒 → 说话 → 1.5 秒内开始回复，表情/耳朵/灯与 `reply_meta` 一致
- [ ] 长摸头 → 睡前故事真机完整播放（IDLE/REACT/SLEEP 起点各一次）
- [ ] 双舵机+功放+WiFi 叠加电池侧峰值 <2.0A；卡耳 1.2s 内断电；耳朵连续动作多次都动（ledc_stop 恢复）

## 隐私约定（05 文档第 7 节，勿改）

原始音频不落盘（转写后即弃）；麦克风有物理静音开关；记忆可在云端
一键导出/删除（`memory_store.export_device` / `delete_device`）。
完整 prompt 与 API Key 只在服务端，固件只持有 `device_token`。
