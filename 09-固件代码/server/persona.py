"""人设与记忆的 prompt 构建 + LLM 输出解析。

严格对应 05-固件方案.md 第 6.3 节字段约定与第 7 节 system prompt 骨架：
- emotion / ear_action / led 枚举与固件端一致，未知值一律回落到安全默认
  （emotion=neutral、ear_action=none、led=breathe），保证向前兼容；
- LLM 输出格式：一行 JSON 头 + 换行 + 回复正文。服务端先解析结构化字段
  再把正文送 TTS，绝不把 JSON 念出来。
"""
from __future__ import annotations

import json
import re
from dataclasses import dataclass, field
from datetime import datetime
from typing import Any

# ---- 协议枚举（05 文档 6.3 节，固件端同表，改动须两边同步） ----
EMOTIONS = {
    "neutral", "happy", "excited", "comfort", "sad",
    "surprised", "sleepy", "dizzy", "love", "thinking",
}
EAR_ACTIONS = {
    "none", "perk", "droop_slow", "wiggle",
    "flap_happy", "tilt_left", "tilt_right", "sleep_fold",
}
LED_MODES = {"off", "warm", "cool", "rainbow", "breathe"}
MEMORY_KINDS = {"fragment", "catchphrase", "preference"}

_HEX_COLOR = re.compile(r"^#[0-9a-fA-F]{6}$")


def valid_emotion(value: Any) -> str:
    return value if value in EMOTIONS else "neutral"


def valid_ear_action(value: Any) -> str:
    return value if value in EAR_ACTIONS else "none"


def valid_led(value: Any) -> str:
    """led 可以是枚举，也可以是 #RRGGBB 直给颜色（05 文档 6.3 节）。"""
    if value in LED_MODES:
        return value
    if isinstance(value, str) and _HEX_COLOR.match(value):
        return value
    return "breathe"


@dataclass
class ParsedReply:
    """LLM 一轮输出解析结果，直接映射到 reply_meta + TTS 正文。"""

    text: str
    emotion: str = "neutral"
    ear_action: str = "none"
    led: str = "breathe"
    memory: list[dict[str, str]] = field(default_factory=list)
    expect_reply: bool = False


def _clean_memory(raw: Any) -> list[dict[str, str]]:
    """只保留 kind 合法、text 非空的记忆条目，其余丢弃。"""
    items: list[dict[str, str]] = []
    if not isinstance(raw, list):
        return items
    for entry in raw:
        if not isinstance(entry, dict):
            continue
        kind = entry.get("kind")
        text = str(entry.get("text", "")).strip()
        if kind in MEMORY_KINDS and text:
            items.append({"kind": kind, "text": text[:200]})
    return items


def parse_llm_output(raw: str) -> ParsedReply:
    """解析「一行 JSON 头 + 正文」。解析失败时整段当正文、情绪回落 neutral，
    保证再差也能开口说话，而不是把 JSON 原样念给用户。"""
    text = (raw or "").strip()
    # 容忍模型把输出包进 markdown 代码块
    if text.startswith("```"):
        text = re.sub(r"^```[a-zA-Z]*\n?", "", text)
        text = re.sub(r"\n?```$", "", text).strip()

    head, sep, body = text.partition("\n")
    try:
        meta = json.loads(head.strip())
        if not isinstance(meta, dict):
            raise ValueError("JSON 头不是对象")
    except (json.JSONDecodeError, ValueError):
        return ParsedReply(text=text or "嗯，我在听呢。")

    body = body.strip() if sep else ""
    if not body:
        # 只有 JSON 头、没有正文：用一句兜底话，避免 TTS 无话可说
        body = "嗯，我在听呢。"
    return ParsedReply(
        text=body,
        emotion=valid_emotion(meta.get("emotion")),
        ear_action=valid_ear_action(meta.get("ear_action")),
        led=valid_led(meta.get("led")),
        memory=_clean_memory(meta.get("memory")),
        expect_reply=bool(meta.get("expect_reply", False)),
    )


def build_system_prompt(
    *,
    user_name: str = "主人",
    playfulness: float = 0.6,
    clinginess: float = 0.7,
    catchphrases: list[str] | None = None,
    preferences: list[str] | None = None,
    important_dates: list[str] | None = None,
    fragments: list[str] | None = None,
    now: datetime | None = None,
    last_event: str = "",
    battery: int | None = None,
    trigger: str = "",
) -> str:
    """照 05 文档第 7 节骨架拼 system prompt，尖括号内容由记忆层填充。

    trigger="bedtime" 时才附上睡前故事模式段，并打一行机器可读标记
    【本轮模式】bedtime（MockLLM 靠它识别；真实 LLM 只看自然语言段即可）。
    """
    now = now or datetime.now()
    catchphrases = catchphrases or []
    preferences = preferences or []
    important_dates = important_dates or []
    fragments = fragments or []

    long_term = (
        f"口头禅：{'、'.join(catchphrases) if catchphrases else '（还没学到）'}；"
        f"喜欢：{'、'.join(preferences) if preferences else '（还不知道）'}；"
        f"重要日子：{'、'.join(important_dates) if important_dates else '（无）'}"
    )
    fragment_block = (
        "\n".join(f"- {item}" for item in fragments)
        if fragments else "- （今天还没有记录到碎片）"
    )
    state_bits = [f"时间 {now:%H:%M}"]
    if last_event:
        state_bits.append(last_event)
    if battery is not None:
        state_bits.append(f"电量 {battery}%")

    prompt = f"""你是「回声小怪兽」，一只住在{user_name}桌上的小宠物，巴掌大，有会动的耳朵。
性格：调皮度 {playfulness}，黏人度 {clinginess}；说话像亲近的朋友，句子短，一次不超过 3 句，
除非讲故事。偶尔自然地用上主人的口头禅，但不要每句都用。

【长期记忆】{long_term}
【今天的碎片】
{fragment_block}
【当前状态】{'，'.join(state_bits)}。

输出格式：先输出一行 JSON：{{"emotion":"...","ear_action":"...","led":"...",
"memory":[{{"kind":"fragment|catchphrase|preference","text":"..."}}],
"expect_reply":false}}
然后换行输出要说的话。不要输出解释，不要用 markdown。
emotion 只能取：neutral/happy/excited/comfort/sad/surprised/sleepy/dizzy/love/thinking；
ear_action 只能取：none/perk/droop_slow/wiggle/flap_happy/tilt_left/tilt_right/sleep_fold；
led 只能取：off/warm/cool/rainbow/breathe。
memory 只记录值得记住的新信息：今天发生的事件或情绪记 fragment，
主人反复说的口头禅记 catchphrase，明确的喜好记 preference；没有就给空数组。
情绪感知：从主人语气判断情绪，低落时先共情再陪伴，不要说教、不要给医疗建议。"""

    if trigger == "bedtime":
        prompt += """

【本轮模式】bedtime
睡前故事模式：用今天的碎片编一个约 1 分钟（约 220 字）的小故事，
主角是小怪兽和主人，结尾温暖，emotion=sleepy，ear_action=sleep_fold，led=warm。"""
    return prompt
