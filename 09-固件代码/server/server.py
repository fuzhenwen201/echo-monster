#!/usr/bin/env python3
"""回声小怪兽 · 云端参考服务端（WebSocket 流式音频）。

协议严格照 05-固件方案.md 第 6 节：
- 连接 ws://<host>:8765/v1/device（生产环境套 TLS 变 wss://，见 README）；
  鉴权头 Authorization: Bearer <device_token> + X-Device-Id: <MAC 后 6 位>；
  心跳 ping 每 20 秒（websockets 的 ping_interval）。
- 文本帧 = JSON 控制消息；二进制帧 = PCM（16kHz/16bit/单声道小端裸流）。
- 设备 -> 云端：hello / utterance_start / 二进制 PCM / utterance_end / event
- 云端 -> 设备：asr_partial / reply_meta / 二进制 TTS PCM / reply_end / push / error
- 一轮回复顺序固定：先 reply_meta，再分帧 TTS PCM（60ms/帧），最后 reply_end。
- 未知 type 只打日志、不断开（与固件端约定一致，向前兼容）。

启动：python3 server.py [--host 0.0.0.0] [--port 8765]
配置走环境变量，见 server/README.md。默认全 mock，无 Key 即可演示。
"""
from __future__ import annotations

import argparse
import asyncio
import itertools
import json
import logging
import os
import time
from dataclasses import dataclass, field
from datetime import datetime
from pathlib import Path
from typing import Any

import websockets
from websockets.exceptions import ConnectionClosed

from memory_store import MemoryStore
from persona import ParsedReply, build_system_prompt, parse_llm_output
from providers import SAMPLE_RATE, get_providers

log = logging.getLogger("echo-monster.server")

DEVICE_PATH = "/v1/device"
# event -> 给 prompt 用的自然语言描述（【当前状态】段）
EVENT_DESCRIPTIONS = {
    "touch_short": "主人刚摸了你的头",
    "touch_long": "主人长摸了你的头",
    "shake": "主人刚摇了摇你",
    "pickup": "主人把你拿了起来",
    "tilt": "你被主人歪着拿",
    "knock": "主人敲了敲桌子",
    "battery_low": "你电量低了，有点没精神",
}


@dataclass(eq=False)  # 按对象身份哈希，才能放进 sessions 集合
class Session:
    """一台设备一条连接的会话状态。"""

    ws: Any
    device_id: str = "unknown"
    fw: str = ""
    persona_ver: int | None = None
    battery: int | None = None
    charging: bool = False
    last_event: str = ""
    # 当前一轮上行音频
    utt_id: str = ""
    trigger: str = ""
    audio: bytearray = field(default_factory=bytearray)
    in_utterance: bool = False
    bedtime_sent_on: str = ""  # 已推睡前故事的日期，防定时任务重复推
    _send_lock: asyncio.Lock = field(default_factory=asyncio.Lock)

    async def send_json(self, payload: dict[str, Any]) -> None:
        async with self._send_lock:
            await self.ws.send(json.dumps(payload, ensure_ascii=False))

    async def send_audio(self, pcm: bytes) -> None:
        async with self._send_lock:
            await self.ws.send(pcm)


class EchoServer:
    def __init__(self, args: argparse.Namespace) -> None:
        self.args = args
        self.store = MemoryStore(args.data_dir)
        self.asr, self.llm, self.tts = get_providers()
        self.sessions: set[Session] = set()
        self._push_counter = itertools.count(1)
        # TTS 下行节奏：1.0=按真实时长发（给固件抖动缓冲留余地），
        # 0=全速发（自测用）。固件端 300ms 起播缓冲，两种都能播。
        self.pace_factor = float(os.environ.get("TTS_PACE_FACTOR", "1.0"))
        self.filler_enabled = os.environ.get("THINKING_FILLER", "0") == "1"

    # ------------------------------------------------------------------
    # 连接入口
    # ------------------------------------------------------------------
    async def handler(self, ws: Any, path: str | None = None) -> None:
        # websockets 新旧版本取 path/headers 的方式不同，做兼容
        request = getattr(ws, "request", None)
        req_path = path or getattr(ws, "path", None) or getattr(request, "path", "")
        headers = getattr(request, "headers", None) or getattr(ws, "request_headers", {})
        if req_path.split("?")[0] != DEVICE_PATH:
            log.warning("拒绝非设备路径连接：%s", req_path)
            await ws.close(code=1008, reason="path must be /v1/device")
            return
        token = os.environ.get("DEVICE_TOKEN", "")
        if token:
            auth = headers.get("Authorization", "") if headers else ""
            if auth != f"Bearer {token}":
                log.warning("鉴权失败，拒绝连接")
                await ws.close(code=1008, reason="bad device_token")
                return
        else:
            log.warning("未设置 DEVICE_TOKEN，当前不校验鉴权（仅限本地演示）")

        session = Session(ws=ws)
        header_device = headers.get("X-Device-Id", "") if headers else ""
        if header_device:
            session.device_id = header_device
        self.sessions.add(session)
        log.info("设备连接：%s", session.device_id)
        try:
            async for message in ws:
                if isinstance(message, (bytes, bytearray)):
                    self._on_audio(session, bytes(message))
                else:
                    await self._on_text(session, message)
        except ConnectionClosed:
            pass
        finally:
            self.sessions.discard(session)
            log.info("设备断开：%s", session.device_id)

    # ------------------------------------------------------------------
    # 上行消息分发
    # ------------------------------------------------------------------
    def _on_audio(self, session: Session, pcm: bytes) -> None:
        if session.in_utterance:
            session.audio.extend(pcm)
        else:
            log.debug("收到轮次外音频帧 %d 字节，已丢弃", len(pcm))

    async def _on_text(self, session: Session, raw: str) -> None:
        try:
            msg = json.loads(raw)
        except json.JSONDecodeError:
            log.warning("收到非 JSON 文本帧，已忽略：%.80s", raw)
            return
        msg_type = msg.get("type")
        if msg_type == "hello":
            session.device_id = str(msg.get("device_id") or session.device_id)
            session.fw = str(msg.get("fw", ""))
            session.persona_ver = msg.get("persona_ver")
            session.battery = msg.get("battery")
            session.charging = bool(msg.get("charging", False))
            audio = msg.get("audio") or {}
            if audio and (audio.get("rate") != SAMPLE_RATE
                          or audio.get("codec", "pcm") != "pcm"):
                log.warning("设备音频格式与协议不符：%s（期望 16k pcm）", audio)
            log.info("hello：device=%s fw=%s persona_ver=%s battery=%s",
                     session.device_id, session.fw,
                     session.persona_ver, session.battery)
            # 协议未定义 hello 应答，不臆造消息；设备发完 hello 即可说话。
            if os.environ.get("OTA_PUSH_ON_HELLO") == "1":
                # 运维触发 OTA 检查：设备收到后验 IDLE/电量再拉 latest.json
                await session.send_json(
                    {"type": "push", "kind": "ota_check",
                     "text": "", "emotion": "neutral"})
        elif msg_type == "utterance_start":
            session.utt_id = str(msg.get("utt_id", ""))
            session.trigger = str(msg.get("trigger", ""))
            session.audio = bytearray()
            session.in_utterance = True
            log.info("utterance_start：utt=%s trigger=%s",
                     session.utt_id, session.trigger)
        elif msg_type == "utterance_end":
            session.in_utterance = False
            utt_id = str(msg.get("utt_id") or session.utt_id)
            pcm = bytes(session.audio)
            session.audio = bytearray()
            log.info("utterance_end：utt=%s 音频 %d 字节（%.2fs）申报 %sms",
                     utt_id, len(pcm), len(pcm) / (SAMPLE_RATE * 2),
                     msg.get("duration_ms"))
            # 流水线放后台任务：思考/说话期间仍能收 event（摸头等）
            asyncio.create_task(
                self._run_turn(session, utt_id, pcm, session.trigger))
        elif msg_type == "event":
            await self._on_event(session, msg)
        else:
            log.info("忽略未知消息 type=%s", msg_type)

    async def _on_event(self, session: Session, msg: dict[str, Any]) -> None:
        event = str(msg.get("event", ""))
        session.last_event = EVENT_DESCRIPTIONS.get(event, "")
        if event == "battery_low" and msg.get("battery") is not None:
            session.battery = msg["battery"]
        log.info("event：%s（device=%s）", event, session.device_id)
        if event == "touch_long":
            # 长摸 = 安抚/讲故事触发（05 文档 4.4）：推睡前故事
            asyncio.create_task(self.push_bedtime_story(session))
        # 其余事件只记录状态供下一轮 prompt 使用，本地 REACT 由固件即时完成，
        # 云端不回话，避免和正在播放的音频打架。

    # ------------------------------------------------------------------
    # 一轮对话流水线：ASR -> LLM -> reply_meta -> TTS 分帧 -> reply_end
    # ------------------------------------------------------------------
    async def _run_turn(self, session: Session, utt_id: str,
                        pcm: bytes, trigger: str) -> None:
        started = time.monotonic()
        try:
            text = await self.asr.transcribe(pcm, SAMPLE_RATE)
        except Exception:
            log.exception("ASR 失败 utt=%s", utt_id)
            await self._send_error(session, "asr_failed", "没听清", retry=True)
            return
        if not text.strip():
            await self._send_error(session, "asr_failed", "没听清", retry=True)
            return
        log.info("ASR：%s", text)
        # 识别结果先给设备（表情/字幕用），协议里 asr_partial 为可选消息
        await session.send_json(
            {"type": "asr_partial", "utt_id": utt_id, "text": text})
        await self._reply(session, utt_id, user_text=text, trigger=trigger,
                          started=started)

    async def _reply(self, session: Session, utt_id: str, *,
                     user_text: str, trigger: str,
                     started: float | None = None) -> None:
        """LLM 生成 -> 解析 -> 记忆写入 -> reply_meta -> TTS -> reply_end。

        睡前故事也走这里（user_text 为空、trigger=bedtime）。
        """
        snapshot = self.store.snapshot(session.device_id)
        long_term = snapshot["long_term"]
        personality = long_term.get("personality") or {}
        system_prompt = build_system_prompt(
            user_name=long_term.get("user_name", "主人"),
            playfulness=personality.get("playfulness", 0.6),
            clinginess=personality.get("clinginess", 0.7),
            catchphrases=long_term.get("catchphrases", []),
            preferences=long_term.get("preferences", []),
            important_dates=long_term.get("important_dates", []),
            fragments=snapshot["fragments"],
            last_event=session.last_event,
            battery=session.battery,
            trigger=trigger,
        )
        messages: list[dict[str, str]] = []
        for turn in snapshot["working"]:
            messages.append({"role": "user", "content": turn.get("user", "")})
            messages.append({"role": "assistant",
                             "content": turn.get("assistant", "")})
        messages.append({"role": "user",
                         "content": user_text or "（主人长摸了你的头，想听睡前故事）"})

        # 可选思考填充：LLM 超过 0.8s 没回来，先发 thinking 表情 + 一声
        # 「嗯……」掩盖时延（05 文档 6.4：>3s 必须有填充）。默认关，
        # THINKING_FILLER=1 开启。填充走同一 utt_id 的 reply_meta+音频，
        # 正式回复再发一次 reply_meta 更新表情，最后只发一次 reply_end。
        llm_task = asyncio.create_task(
            self.llm.chat(system_prompt, messages, trigger=trigger))
        if self.filler_enabled:
            done, _ = await asyncio.wait({llm_task}, timeout=0.8)
            if not done:
                await self._send_meta(session, utt_id, ParsedReply(
                    text="嗯……", emotion="thinking",
                    ear_action="tilt_left", led="cool"))
                await self._stream_tts(session, "嗯")
        try:
            raw = await llm_task
        except Exception:
            log.exception("LLM 失败 utt=%s", utt_id)
            await self._send_error(session, "llm_failed",
                                   "我脑子卡了一下，再说一次好吗", retry=True)
            return

        reply = parse_llm_output(raw)
        log.info("LLM：emotion=%s ear=%s led=%s text=%s",
                 reply.emotion, reply.ear_action, reply.led, reply.text)
        # 记忆抽取写入（三层分发在 memory_store 内完成）
        written = self.store.add_memory_items(session.device_id, reply.memory)
        if written:
            log.info("记忆写入：%s", written)
        if user_text:
            self.store.add_turn(session.device_id, user_text, reply.text)

        await self._send_meta(session, utt_id, reply)
        if started is not None:
            log.info("断句到首包 %.2fs（目标 ≤1.5s，05 文档 6.4）",
                     time.monotonic() - started)
        try:
            await self._stream_tts(session, reply.text)
        except Exception:
            log.exception("TTS 失败 utt=%s", utt_id)
            await self._send_error(session, "tts_failed",
                                   "嗓子哑了", retry=True)
            # reply_meta 已发出，必须补 reply_end 让设备退出 SPEAK 状态
        await session.send_json({"type": "reply_end", "utt_id": utt_id})

    async def _send_meta(self, session: Session, utt_id: str,
                         reply: ParsedReply) -> None:
        await session.send_json({
            "type": "reply_meta",
            "utt_id": utt_id,
            "emotion": reply.emotion,
            "ear_action": reply.ear_action,
            "led": reply.led,
            "expect_reply": reply.expect_reply,
            "text": reply.text,
        })

    async def _stream_tts(self, session: Session, text: str) -> None:
        frame_seconds = 0.060  # 与 providers 下行 60ms/帧对应
        async for chunk in self.tts.synthesize_stream(text):
            await session.send_audio(chunk)
            if self.pace_factor > 0:
                await asyncio.sleep(frame_seconds * self.pace_factor)

    async def _send_error(self, session: Session, code: str,
                          message: str, retry: bool) -> None:
        try:
            await session.send_json({"type": "error", "code": code,
                                     "message": message, "retry": retry})
        except ConnectionClosed:
            pass

    # ------------------------------------------------------------------
    # 睡前故事 push：touch_long 触发，或 BEDTIME_HHMM 定时触发
    # ------------------------------------------------------------------
    async def push_bedtime_story(self, session: Session) -> None:
        """先 push 提醒，再按正常回复流程下发故事音频。

        设备端处理：收到 push 切 sleepy 表情，随后 reply_meta/音频/
        reply_end 与普通一轮完全一致，utt_id 由服务端生成（push-序号）。
        """
        utt_id = f"push-{next(self._push_counter):04d}"
        log.info("推送睡前故事：device=%s utt=%s", session.device_id, utt_id)
        try:
            await session.send_json({
                "type": "push",
                "kind": "bedtime_story",
                "text": "要听今天的故事吗？",
                "emotion": "sleepy",
            })
            await self._reply(session, utt_id, user_text="", trigger="bedtime")
        except ConnectionClosed:
            pass

    async def bedtime_scheduler(self) -> None:
        """BEDTIME_HHMM=21:30 时，每天该时刻给在线设备推睡前故事（每台每天一次）。"""
        target = os.environ.get("BEDTIME_HHMM", "").strip()
        if not target:
            return
        log.info("睡前故事定时推送已启用：每天 %s", target)
        while True:
            await asyncio.sleep(20)
            now = datetime.now()
            if now.strftime("%H:%M") != target:
                continue
            today = now.date().isoformat()
            for session in list(self.sessions):
                if session.bedtime_sent_on != today:
                    session.bedtime_sent_on = today
                    asyncio.create_task(self.push_bedtime_story(session))



def load_dotenv() -> int:
    """BYOK 便利：自动加载本目录 .env（KEY=VALUE，每行一条，# 注释）。

    已存在的真实环境变量优先，不被 .env 覆盖；.env 不存在则什么都不做
    （默认全 mock 照常跑）。ENV_FILE 可指定其他路径。零依赖手写解析，
    只支持简单 KEY=VALUE（可带引号），不支持变量展开。
    """
    path = Path(os.environ.get("ENV_FILE",
                               Path(__file__).with_name(".env")))
    if not path.is_file():
        return 0
    loaded = 0
    for line in path.read_text(encoding="utf-8").splitlines():
        line = line.strip()
        if not line or line.startswith("#") or "=" not in line:
            continue
        key, _, value = line.partition("=")
        key, value = key.strip(), value.strip().strip('"').strip("'")
        if key and key not in os.environ:
            os.environ[key] = value
            loaded += 1
    return loaded


async def main_async(args: argparse.Namespace) -> None:
    server = EchoServer(args)
    asyncio.create_task(server.bedtime_scheduler())
    # ping_interval=20：协议心跳每 20s；max_size 放宽到 4MB 容纳长句音频帧
    async with websockets.serve(
        server.handler, args.host, args.port,
        ping_interval=20, ping_timeout=20, max_size=4 * 1024 * 1024,
    ):
        log.info("回声小怪兽云端已启动：ws://%s:%d%s（Ctrl+C 退出）",
                 args.host, args.port, DEVICE_PATH)
        await asyncio.Future()  # 永久运行


def main() -> None:
    dotenv_loaded = load_dotenv()
    parser = argparse.ArgumentParser(description="回声小怪兽云端参考服务端")
    parser.add_argument("--host", default=os.environ.get("HOST", "0.0.0.0"))
    parser.add_argument("--port", type=int,
                        default=int(os.environ.get("PORT", "8765")))
    parser.add_argument("--data-dir",
                        default=os.environ.get("DATA_DIR", "data"),
                        help="记忆 JSON 存储目录（默认 ./data）")
    args = parser.parse_args()
    logging.basicConfig(
        level=os.environ.get("LOG_LEVEL", "INFO"),
        format="%(asctime)s %(levelname)s %(name)s %(message)s",
    )
    if dotenv_loaded:
        log.info("已从 .env 加载 %d 个变量（真实环境变量优先）",
                 dotenv_loaded)
    try:
        asyncio.run(main_async(args))
    except KeyboardInterrupt:
        log.info("已退出")


if __name__ == "__main__":
    main()
