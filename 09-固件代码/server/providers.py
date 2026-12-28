"""ASR / LLM / TTS 可插拔抽象接口 + Mock 实现。

设计目标：无任何 API Key 也能跑通 hello -> 一轮对话 -> 回复音频全流程
（mock 演示与自测）；接真实供应商时只换实现类，不动 server.py 协议层。

音频全链路统一：16kHz / 16bit / 单声道 PCM 小端裸流（05 文档 6.2 节）。
- 上行帧 20ms = 640 字节；下行帧 40~100ms，本实现取 60ms = 1920 字节。
"""
from __future__ import annotations

import array
import asyncio
import io
import json
import math
import os
import re
import struct
import urllib.error
import urllib.request
import uuid
import wave
from abc import ABC, abstractmethod
from collections.abc import AsyncIterator
from typing import Any

SAMPLE_RATE = 16000
DOWNLINK_FRAME_MS = 60  # 下行分帧 60ms，落在协议允许的 40~100ms 内
DOWNLINK_FRAME_BYTES = SAMPLE_RATE * DOWNLINK_FRAME_MS // 1000 * 2  # 1920


# =====================================================================
# 抽象接口
# =====================================================================
class ASRProvider(ABC):
    """语音识别：整句 PCM -> 文本（第一版整句即可，流式未实现，见 BYOK 节说明）。"""

    @abstractmethod
    async def transcribe(self, pcm: bytes, sample_rate: int = SAMPLE_RATE) -> str:
        """返回识别文本；没听清返回空字符串，服务端回 error/asr_failed。"""


class LLMProvider(ABC):
    """大模型：system prompt + 对话历史 -> 原始输出（JSON 头一行 + 正文）。"""

    @abstractmethod
    async def chat(
        self,
        system_prompt: str,
        messages: list[dict[str, str]],
        trigger: str = "",
    ) -> str:
        """messages 为 [{"role":"user"/"assistant","content":...}, ...]。"""


class TTSProvider(ABC):
    """语音合成：文本 -> PCM 分帧异步迭代器（每帧 40~100ms）。"""

    @abstractmethod
    def synthesize_stream(self, text: str) -> AsyncIterator[bytes]:
        """逐帧 yield 16k/16bit/单声道 PCM；最后一帧可以短于整帧。"""


# =====================================================================
# Mock 实现（默认，零依赖零 Key）
# =====================================================================
class MockASR(ASRProvider):
    """按轮次轮换预置文本，模拟用户在说话。可用环境变量覆盖：

    MOCK_ASR_TEXTS="今天开会好累啊|楼下新开了一家面馆"（竖线分隔，轮换）
    音频短于 0.3 秒视为没说话，返回空串，触发服务端的 asr_failed 分支。
    """

    DEFAULT_TEXTS = [
        "今天开会好累啊，绝绝子",
        "楼下新开了一家面馆，特别好吃",
        "我最喜欢吃牛肉面了，记住哦",
        "你今天过得怎么样呀",
    ]

    def __init__(self, texts: list[str] | None = None) -> None:
        env = os.environ.get("MOCK_ASR_TEXTS", "")
        self.texts = texts or ([t for t in env.split("|") if t] or self.DEFAULT_TEXTS)
        self._index = 0

    async def transcribe(self, pcm: bytes, sample_rate: int = SAMPLE_RATE) -> str:
        if len(pcm) < sample_rate * 2 * 0.3:  # <0.3s
            return ""
        text = self.texts[self._index % len(self.texts)]
        self._index += 1
        return text


class MockLLM(LLMProvider):
    """关键词规则版「大模型」：输出与真实 LLM 完全同格式
    （一行 JSON 头 + 正文），带 emotion/ear_action/led/memory，
    以便固件端表情、耳朵、灯、记忆抽取全链路都能在 mock 下验证。
    """

    async def chat(
        self,
        system_prompt: str,
        messages: list[dict[str, str]],
        trigger: str = "",
    ) -> str:
        user_text = messages[-1]["content"] if messages else ""

        # ---- 睡前故事模式（trigger=bedtime，05 文档第 7 节） ----
        if trigger == "bedtime" or "【本轮模式】bedtime" in system_prompt:
            fragment = self._first_fragment(system_prompt)
            story = (
                "夜深了，小怪兽趴在桌边，耳朵轻轻耷拉下来。"
                + (f"它想起今天的事：{fragment}。"
                   "它把这件事折成一颗小星星，挂在主人的梦边上。" if fragment
                   else "它把今天的安静折成一颗小星星，挂在主人的梦边上。")
                + "风从窗缝里钻进来，吹得小怪兽的耳朵轻轻晃，它就把耳朵"
                "折成小被子，盖住自己的小脑袋。主人闭上眼睛，呼吸慢慢"
                "变匀，小怪兽数着主人的呼吸，一下，两下，像数天上的星星。"
                "它小声说，今天辛苦啦，烦恼都留在今天，明天我们再一起"
                "想办法。月亮听见了，也把光调暗了一点，桌上的影子都睡着了。"
                "晚安，做个好梦，我守着你。"
            )
            return self._reply(
                emotion="sleepy", ear_action="sleep_fold", led="warm",
                memory=[], expect_reply=False, text=story,
            )

        memory: list[dict[str, str]] = []
        # 口头禅抽取演示：出现标志性口头禅就记进长期人格
        for phrase in ("绝绝子", "yyds", "好家伙", "无语了"):
            if phrase in user_text:
                memory.append({"kind": "catchphrase", "text": phrase})
        # 偏好抽取演示：「我最喜欢X」「我喜欢X」
        match = re.search(r"我(?:最)?喜欢([^，。！？\s]{1,12})", user_text)
        if match:
            memory.append({"kind": "preference", "text": match.group(1)})

        if any(k in user_text for k in ("累", "开会", "加班", "难过", "烦")):
            memory.append({"kind": "fragment", "text": f"主人说：{user_text}"})
            return self._reply(
                emotion="comfort", ear_action="droop_slow", led="warm",
                memory=memory, expect_reply=False,
                text="累坏了吧，靠着我歇会儿。耳朵借你靠，不收钱的。",
            )
        if any(k in user_text for k in ("好吃", "开心", "面馆", "喜欢")):
            if "面馆" in user_text:
                memory.append({"kind": "fragment", "text": "楼下新开了一家面馆"})
            return self._reply(
                emotion="happy", ear_action="wiggle", led="rainbow",
                memory=memory, expect_reply=True,
                text="哇，听起来就很香！下次也带我去闻闻味儿，好不好？",
            )
        if any(k in user_text for k in ("故事", "睡前", "睡觉")):
            return self._reply(
                emotion="sleepy", ear_action="sleep_fold", led="warm",
                memory=memory, expect_reply=False,
                text="好呀，长摸我的头，我就给你讲今天的故事。",
            )
        return self._reply(
            emotion="neutral", ear_action="perk", led="breathe",
            memory=memory, expect_reply=True,
            text="嗯嗯，我听着呢。然后呢？",
        )

    @staticmethod
    def _first_fragment(system_prompt: str) -> str:
        """从 prompt 的【今天的碎片】段取第一条，让故事能用上当天碎片。"""
        match = re.search(r"【今天的碎片】\n- (.+)", system_prompt)
        if match and "还没有记录" not in match.group(1):
            return match.group(1).strip()
        return ""

    @staticmethod
    def _reply(*, emotion: str, ear_action: str, led: str,
               memory: list[dict[str, str]], expect_reply: bool,
               text: str) -> str:
        head = json.dumps(
            {"emotion": emotion, "ear_action": ear_action, "led": led,
             "memory": memory, "expect_reply": expect_reply},
            ensure_ascii=False,
        )
        return f"{head}\n{text}"


class MockTTS(TTSProvider):
    """正弦蜂鸣模拟语音：每字一个音高略变的短音，标点处停顿。

    只是让固件播放链路、口型 RMS、抖动缓冲有真实数据可跑，
    不是可懂语音。时长约 0.18 秒/字，接近正常语速。
    """

    SECONDS_PER_CHAR = 0.18

    async def synthesize_stream(self, text: str) -> AsyncIterator[bytes]:
        pcm = self._render(text)
        for offset in range(0, len(pcm), DOWNLINK_FRAME_BYTES):
            yield pcm[offset:offset + DOWNLINK_FRAME_BYTES]
            await asyncio.sleep(0)  # 让出事件循环，避免饿死心跳/事件

    def _render(self, text: str) -> bytes:
        samples = array.array("h")
        per_char = int(SAMPLE_RATE * self.SECONDS_PER_CHAR)
        for i, char in enumerate(text):
            if char in "，。！？、；：,.!?;:\n ":
                samples.extend([0] * (per_char // 2))  # 标点停顿
                continue
            freq = 320 + (ord(char) % 12) * 25  # 320~595Hz，按字变化
            for n in range(per_char):
                # 每字加淡入淡出包络，避免爆音（固件端还会再做软限幅）
                envelope = math.sin(math.pi * n / per_char) ** 0.5
                value = int(9000 * envelope
                            * math.sin(2 * math.pi * freq * n / SAMPLE_RATE))
                samples.append(value)
        if not samples:  # 空文本也给一帧静音，保证下行至少有一帧
            samples.extend([0] * (SAMPLE_RATE // 10))
        if samples.itemsize != 2:  # 极少数平台 short 非 16bit 时兜底
            raise RuntimeError("当前平台 array('h') 不是 16 位")
        return samples.tobytes()  # 小端平台即 PCM 小端（x86/ARM 均是）


# =====================================================================
# 真实供应商接入（BYOK：用户自备 API Key，只进服务端环境变量）
# =====================================================================
# 已实现 OpenAI 兼容接口三件套（标准库 urllib，无新依赖）：
#   ASR: POST {ASR_BASE_URL}/audio/transcriptions（Whisper 兼容，整句）
#   LLM: POST {LLM_BASE_URL}/chat/completions（通义/DeepSeek/OpenAI 等）
#   TTS: POST {TTS_BASE_URL}/audio/speech（要求供应商支持 wav 输出，
#        服务端转 16kHz/16bit/单声道 PCM 后按 60ms 切帧）
# 环境变量见 .env.example；*_PROVIDER=mock（默认）时完全不读 Key。
# 选了真实供应商但缺 Key/模型时启动即明确报错，不静默回落 mock。
# 未实现：流式 ASR、Azure/EdgeTTS、火山等非 OpenAI 兼容协议——
# 照本节三类的形状新增实现类并在 get_providers() 登记即可，协议层不动。
# 注意：真实链路尚未用真实 Key 实测（延迟/音质/计费以供应商为准）。


def _env(name: str, default: str = "") -> str:
    return os.environ.get(name, default).strip()


def _require(name: str, provider_label: str) -> str:
    value = _env(name)
    if not value:
        raise RuntimeError(
            f"{provider_label} 已启用但环境变量 {name} 为空；"
            f"请在 server/.env 填自己的 API Key（见 .env.example），"
            f"或把对应 *_PROVIDER 改回 mock")
    return value


def _timeout() -> float:
    try:
        return float(_env("PROVIDER_TIMEOUT_SECONDS", "30"))
    except ValueError:
        return 30.0


def _http_post(url: str, body: bytes, headers: dict[str, str]) -> bytes:
    request = urllib.request.Request(url, data=body, headers=headers,
                                       method="POST")
    try:
        with urllib.request.urlopen(request, timeout=_timeout()) as resp:
            return resp.read()
    except urllib.error.HTTPError as exc:
        detail = exc.read()[:300].decode("utf-8", "replace")
        raise RuntimeError(f"供应商 HTTP {exc.code}：{detail}") from exc
    except urllib.error.URLError as exc:
        raise RuntimeError(f"供应商连接失败：{exc.reason}") from exc


def _pcm_to_wav(pcm: bytes, sample_rate: int) -> bytes:
    buffer = io.BytesIO()
    with wave.open(buffer, "wb") as wav:
        wav.setnchannels(1)
        wav.setsampwidth(2)
        wav.setframerate(sample_rate)
        wav.writeframes(pcm)
    return buffer.getvalue()


def _wav_to_pcm16k(data: bytes) -> bytes:
    """任意采样率/声道 WAV -> 16kHz/16bit/单声道 PCM（线性重采样）。"""
    with wave.open(io.BytesIO(data), "rb") as wav:
        channels, width, rate = (wav.getnchannels(), wav.getsampwidth(),
                                 wav.getframerate())
        frames = wav.readframes(wav.getnframes())
    if width == 1:
        samples = [(b - 128) << 8 for b in frames]
    elif width == 2:
        samples = list(struct.unpack(f"<{len(frames) // 2}h", frames))
    elif width == 4:
        samples = [v >> 16 for v in
                   struct.unpack(f"<{len(frames) // 4}i", frames)]
    else:
        raise RuntimeError(f"不支持的 TTS WAV 位宽：{width * 8}bit")
    if channels > 1:  # 下混单声道
        samples = [sum(samples[i:i + channels]) // channels
                   for i in range(0, len(samples) - channels + 1, channels)]
    if rate != SAMPLE_RATE and samples:
        ratio = rate / SAMPLE_RATE
        out_len = int(len(samples) / ratio)
        resampled = []
        for i in range(out_len):
            pos = i * ratio
            lo = int(pos)
            hi = min(lo + 1, len(samples) - 1)
            frac = pos - lo
            resampled.append(int(samples[lo] * (1 - frac)
                                 + samples[hi] * frac))
        samples = resampled
    return struct.pack(f"<{len(samples)}h",
                       *[max(-32768, min(32767, s)) for s in samples])


class OpenAICompatibleASR(ASRProvider):
    """Whisper / OpenAI 兼容转写。环境变量：ASR_API_KEY（必填）、
    ASR_BASE_URL（默认 https://api.openai.com/v1）、
    ASR_MODEL（默认 whisper-1）、ASR_LANGUAGE（默认 zh，空=自动）。"""

    def __init__(self) -> None:
        self.api_key = _require("ASR_API_KEY", "ASR")
        self.base_url = _env("ASR_BASE_URL",
                              "https://api.openai.com/v1").rstrip("/")
        self.model = _env("ASR_MODEL", "whisper-1")
        self.language = _env("ASR_LANGUAGE", "zh")

    async def transcribe(self, pcm: bytes,
                         sample_rate: int = SAMPLE_RATE) -> str:
        if len(pcm) < sample_rate * 2 * 0.3:
            return ""
        wav = _pcm_to_wav(pcm, sample_rate)
        boundary = uuid.uuid4().hex
        parts: list[bytes] = []

        def field(name: str, value: str) -> None:
            parts.append(
                f"--{boundary}\r\nContent-Disposition: form-data; "
                f'name="{name}"\r\n\r\n{value}\r\n'.encode())

        field("model", self.model)
        if self.language:
            field("language", self.language)
        parts.append(
            f"--{boundary}\r\nContent-Disposition: form-data; "
            f'name="file"; filename="utterance.wav"\r\n'
            f"Content-Type: audio/wav\r\n\r\n".encode() + wav + b"\r\n")
        parts.append(f"--{boundary}--\r\n".encode())
        raw = await asyncio.to_thread(
            _http_post, f"{self.base_url}/audio/transcriptions",
            b"".join(parts),
            {"Authorization": f"Bearer {self.api_key}",
             "Content-Type": f"multipart/form-data; boundary={boundary}"})
        return str(json.loads(raw).get("text", "")).strip()


class OpenAICompatibleLLM(LLMProvider):
    """OpenAI 兼容 chat completions（通义/DeepSeek/OpenAI 等）。
    环境变量：LLM_API_KEY、LLM_MODEL（均必填）、
    LLM_BASE_URL（默认 https://api.openai.com/v1）。非流式整段返回；
    流式首句优化见 05 文档 6.4 节，后续再做。"""

    def __init__(self) -> None:
        self.api_key = _require("LLM_API_KEY", "LLM")
        self.model = _require("LLM_MODEL", "LLM")
        self.base_url = _env("LLM_BASE_URL",
                              "https://api.openai.com/v1").rstrip("/")

    async def chat(self, system_prompt: str,
                   messages: list[dict[str, str]],
                   trigger: str = "") -> str:
        body = json.dumps({
            "model": self.model,
            "messages": [{"role": "system", "content": system_prompt},
                         *messages],
            "temperature": 0.8,
        }, ensure_ascii=False).encode("utf-8")
        raw = await asyncio.to_thread(
            _http_post, f"{self.base_url}/chat/completions", body,
            {"Authorization": f"Bearer {self.api_key}",
             "Content-Type": "application/json"})
        return str(json.loads(raw)["choices"][0]["message"]["content"])


class OpenAICompatibleTTS(TTSProvider):
    """OpenAI 兼容 speech 接口。环境变量：TTS_API_KEY（必填）、
    TTS_BASE_URL（默认 https://api.openai.com/v1）、
    TTS_MODEL（默认 tts-1）、TTS_VOICE（默认 alloy）。
    要求供应商支持 response_format=wav；只支持 mp3 的供应商需另写
    实现类做转码（见 14-BYOK套件说明）。"""

    def __init__(self) -> None:
        self.api_key = _require("TTS_API_KEY", "TTS")
        self.base_url = _env("TTS_BASE_URL",
                              "https://api.openai.com/v1").rstrip("/")
        self.model = _env("TTS_MODEL", "tts-1")
        self.voice = _env("TTS_VOICE", "alloy")

    async def synthesize_stream(self, text: str) -> AsyncIterator[bytes]:
        body = json.dumps({
            "model": self.model, "voice": self.voice, "input": text,
            "response_format": "wav",
        }, ensure_ascii=False).encode("utf-8")
        raw = await asyncio.to_thread(
            _http_post, f"{self.base_url}/audio/speech", body,
            {"Authorization": f"Bearer {self.api_key}",
             "Content-Type": "application/json"})
        pcm = _wav_to_pcm16k(raw)
        for offset in range(0, len(pcm), DOWNLINK_FRAME_BYTES):
            yield pcm[offset:offset + DOWNLINK_FRAME_BYTES]
            await asyncio.sleep(0)


class _NotConfigured(ASRProvider, LLMProvider, TTSProvider):
    """选了未实现的真实供应商时给出明确报错，而不是静默回落 mock。"""

    def __init__(self, name: str) -> None:
        self.name = name

    async def transcribe(self, pcm: bytes, sample_rate: int = SAMPLE_RATE) -> str:
        raise NotImplementedError(f"ASR 供应商 {self.name} 尚未实现，见 providers.py BYOK 节与 .env.example")

    async def chat(self, system_prompt: str, messages: list[dict[str, str]],
                   trigger: str = "") -> str:
        raise NotImplementedError(f"LLM 供应商 {self.name} 尚未实现，见 providers.py BYOK 节与 .env.example")

    async def synthesize_stream(self, text: str) -> AsyncIterator[bytes]:
        raise NotImplementedError(f"TTS 供应商 {self.name} 尚未实现，见 providers.py BYOK 节与 .env.example")
        yield b""  # pragma: no cover - 使其成为异步生成器


def get_providers() -> tuple[ASRProvider, LLMProvider, TTSProvider]:
    """按环境变量选供应商，默认全 mock（零 Key 可跑）：

    ASR_PROVIDER / LLM_PROVIDER / TTS_PROVIDER =
        mock（默认）| openai（OpenAI 兼容接口，读 *_API_KEY 等变量，
        见 .env.example）| 其他名字（未实现，明确报错）
    """
    def pick(env: str, mock: Any, real: Any) -> Any:
        name = os.environ.get(env, "mock").strip().lower()
        if name in ("", "mock"):
            return mock
        if name in ("openai", "openai-compatible", "whisper",
                    "deepseek", "qwen"):
            return real()
        return _NotConfigured(name)

    return (
        pick("ASR_PROVIDER", MockASR(), OpenAICompatibleASR),
        pick("LLM_PROVIDER", MockLLM(), OpenAICompatibleLLM),
        pick("TTS_PROVIDER", MockTTS(), OpenAICompatibleTTS),
    )
