# 回声小怪兽 · 云端参考服务端

Python 3.10+，唯一第三方依赖 `websockets`。默认全 mock（ASR 轮换预置文本、
LLM 关键词规则、TTS 蜂鸣模拟音），无 API Key 即可跑通设备全流程。
BYOK 接真实供应商：复制 `.env.example` 为 `.env`、填自己的 API Key、
把 `*_PROVIDER` 改成 `openai`（已实现 OpenAI 兼容 ASR/LLM/TTS，
见文末）；套件级说明见 `../../14-BYOK套件说明/`。

## 启动

```bash
cd server
python3 -m venv .venv && . .venv/bin/activate
pip install -r requirements.txt
python3 server.py                    # ws://0.0.0.0:8765/v1/device
python3 server.py --host 127.0.0.1 --port 8765 --data-dir data
```

自测（另开终端，服务端保持运行）：

```bash
TTS_PACE_FACTOR=0 python3 server.py  # 终端 1：下行全速发，自测更快
python3 test_client.py --bedtime     # 终端 2：期望最后打印 PASS
```

`test_client.py` 模拟设备：hello → utterance_start → 上行 PCM（640 字节/帧）
→ utterance_end，断言下行顺序为 asr_partial → reply_meta → TTS 音频帧
（40~100ms/帧）→ reply_end，并校验 emotion/ear_action/led 枚举合法；
`--bedtime` 额外发 `event touch_long`，断言收到 `push bedtime_story`
且故事 `emotion=sleepy`。

## 配置（环境变量）

| 变量 | 默认 | 说明 |
|---|---|---|
| `HOST` / `PORT` | `0.0.0.0` / `8765` | 监听地址（也可用 `--host/--port`） |
| `DATA_DIR` | `data` | 记忆 JSON 目录（也可用 `--data-dir`） |
| `DEVICE_TOKEN` | 空=不校验 | 设了则校验 `Authorization: Bearer <token>`；生产必设 |
| `BEDTIME_HHMM` | 空=关 | 如 `21:30`，每天该时刻给在线设备推睡前故事（每台每天一次） |
| `THINKING_FILLER` | `0` | `1`=LLM 超 0.8s 先发 thinking 表情+「嗯……」填充 |
| `TTS_PACE_FACTOR` | `1.0` | 下行节奏：1=按真实时长发，0=全速（自测用） |
| `ASR_PROVIDER` 等 | `mock` | `ASR_PROVIDER`/`LLM_PROVIDER`/`TTS_PROVIDER`：`mock` 或 `openai`（OpenAI 兼容） |
| `ASR_API_KEY` / `ASR_BASE_URL` / `ASR_MODEL` / `ASR_LANGUAGE` | 空 / OpenAI / `whisper-1` / `zh` | ASR 真实供应商（BYOK） |
| `LLM_API_KEY` / `LLM_BASE_URL` / `LLM_MODEL` | 空 / OpenAI / 空（必填） | LLM 真实供应商（通义/DeepSeek/OpenAI 等兼容接口） |
| `TTS_API_KEY` / `TTS_BASE_URL` / `TTS_MODEL` / `TTS_VOICE` | 空 / OpenAI / `tts-1` / `alloy` | TTS 真实供应商（需支持 wav 输出） |
| `PROVIDER_TIMEOUT_SECONDS` | `30` | 真实供应商 HTTP 超时 |
| `OTA_PUSH_ON_HELLO` | 空=关 | `1`=设备 hello 后下发 ota_check push |
| `MOCK_ASR_TEXTS` | 内置轮换 | 竖线分隔覆盖 MockASR 预置文本 |
| `LOG_LEVEL` | `INFO` | 日志级别 |

配置最省事的写法：`cp .env.example .env` 后改 `.env`，`server.py`
启动自动加载（真实环境变量优先）。`.env` 含密钥，不要提交/外发。

生产部署注意：本参考实现是明文 `ws://`，上线必须在前面套 TLS 反向代理
（如 Caddy/Nginx）变成 `wss://<your-server>/v1/device`，并设置
`DEVICE_TOKEN`；固件端开启证书校验（05 文档 6.1 节）。

## 文件职责

| 文件 | 职责 |
|---|---|
| `server.py` | WebSocket 接入、鉴权、消息分发、ASR→LLM→TTS 流水线、睡前故事 push（touch_long / 定时）、思考填充 |
| `providers.py` | ASR/LLM/TTS 抽象接口 + Mock 实现 + OpenAI 兼容真实实现（BYOK） |
| `.env.example` | BYOK 配置模板（复制为 `.env` 填自己的 Key） |
| `persona.py` | system prompt 构建（05 文档第 7 节骨架）、LLM 输出解析（一行 JSON 头+正文）、协议枚举校验 |
| `memory_store.py` | 三层记忆 JSON 存储、memory 字段分层写入、每日汇总占位、导出/删除 |
| `test_client.py` | 协议自测客户端 |

## 协议对照表（05 文档第 6 节）

连接：`ws(s)://<server>/v1/device`，头 `Authorization: Bearer <device_token>`
+ `X-Device-Id: <MAC 后 6 位>`，心跳 ping 每 20 秒，断线设备端指数退避重连。
文本帧=JSON 控制消息，二进制帧=PCM（16kHz/16bit/单声道小端）；
上行 20ms/帧=640 字节，下行 60ms/帧=1920 字节（协议允许 40~100ms）。

设备 → 云端：

| type | 字段 | 服务端处理 |
|---|---|---|
| `hello` | `device_id, fw, audio{rate,bits,ch,codec}, persona_ver, battery, charging` | 记录会话（协议无应答消息，不回） |
| `utterance_start` | `utt_id, trigger` | 清空本轮音频缓冲 |
| 二进制帧 | PCM 上行 | 追加到本轮缓冲（轮次外丢弃） |
| `utterance_end` | `utt_id, duration_ms` | 后台跑 ASR→LLM→TTS 流水线 |
| `event` | `event`（shake/touch_long/battery_low 等）, `ts`, 可选 `battery` | 记录状态供 prompt；`touch_long` 触发睡前故事 push |

云端 → 设备：

| type | 字段 | 说明 |
|---|---|---|
| `asr_partial` | `utt_id, text` | 识别结果（可选消息，表情/字幕用） |
| `reply_meta` | `utt_id, emotion, ear_action, led, expect_reply, text` | 先于音频下发，驱动表情/耳朵/灯 |
| 二进制帧 | TTS PCM 下行 | 60ms/帧，设备端 300ms 抖动缓冲起播 |
| `reply_end` | `utt_id` | 本轮结束；TTS 中途失败也补发，让设备退出 SPEAK |
| `push` | `kind=bedtime_story, text, emotion=sleepy` | 睡前故事提醒，随后跟一轮正常 reply_meta/音频/reply_end（utt_id 为 `push-序号`） |
| `error` | `code`（asr_failed/llm_failed/tts_failed）, `message, retry` | 设备端 REACT 道歉表情+本地提示音 |

枚举（未知值设备端按 neutral/none 处理，向前兼容）：

- `emotion`：neutral / happy / excited / comfort / sad / surprised /
  sleepy / dizzy / love / thinking
- `ear_action`：none / perk / droop_slow / wiggle / flap_happy /
  tilt_left / tilt_right / sleep_fold
- `led`：off / warm / cool / rainbow / breathe，或 `#RRGGBB`

## 人设与记忆

- system prompt 骨架在 `persona.build_system_prompt`，长期记忆/当天碎片/
  当前状态（时间、最近事件、电量）每轮现拼；`trigger=bedtime` 时附
  睡前故事模式段（用当天碎片编约 1 分钟故事）。
- LLM 必须输出一行 JSON 头
  `{"emotion","ear_action","led","memory":[...],"expect_reply"}`
  + 换行 + 正文；`persona.parse_llm_output` 解析并校验枚举，
  解析失败整段当正文、情绪回落 neutral，绝不把 JSON 念出来。
- 三层记忆落 `data/<device_id>/`：`working.json`（最近 10 轮）、
  `fragments/YYYY-MM-DD.json`（当天碎片）、`long_term.json`
  （口头禅/偏好/称呼/重要日期/性格参数）。`memory` 字段按 kind 分层写入。
- `memory_store.daily_summary()` 是每日汇总占位（规则拼接）；
  真实产品应改 LLM 离线汇总并晋升长期记忆。
- 隐私：原始音频不落盘；`export_device()` / `delete_device()`
  提供一键导出/删除，上层接 HTTP 接口时务必做鉴权。

## 接真实 ASR / LLM / TTS（BYOK）

已实现 OpenAI 兼容三件套（`providers.py` 的
`OpenAICompatibleASR/LLM/TTS`，标准库 urllib、无新依赖）：
`cp .env.example .env`，填自己的 `*_API_KEY`/`*_BASE_URL`/`*_MODEL`，
把对应 `*_PROVIDER` 改成 `openai` 即可，可只换其中一环、其余留 mock。
要点：API Key 只进服务端 `.env`/环境变量，绝不进固件；ASR 整句
Whisper 兼容转写；LLM 非流式整段返回（流式首句优化未做，延迟目标
断句到首包 ≤1.5 秒待真实链路实测）；TTS 要求供应商支持
`response_format=wav`，服务端转 16kHz/16bit/单声道 PCM 切帧。
选了真实供应商但缺 Key/模型时启动即报错，不静默回落 mock；
非 OpenAI 兼容协议（火山/Azure/EdgeTTS 等）未实现，照三类的形状
新增实现类并在 `get_providers()` 登记。**真实链路尚未用真实 Key
实测**，计费与延迟以所选供应商为准。
