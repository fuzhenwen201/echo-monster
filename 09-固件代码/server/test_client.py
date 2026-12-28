#!/usr/bin/env python3
"""自测客户端：模拟设备跑一轮 mock 对话，校验协议顺序与字段。

用法（先另开终端启动 server.py）：
    python3 test_client.py                 # 一轮对话：hello->utterance->PCM->reply
    python3 test_client.py --bedtime       # 额外测 event touch_long 触发睡前故事 push
    python3 test_client.py --url ws://127.0.0.1:8765/v1/device --token <device_token>

全部断言通过打印 PASS 并以退出码 0 结束，否则打印 FAIL 原因、退出码 1。
"""
from __future__ import annotations

import argparse
import asyncio
import array
import json
import math
import sys

import websockets

from persona import EAR_ACTIONS, EMOTIONS, LED_MODES

SAMPLE_RATE = 16000
UPLINK_FRAME_BYTES = 640  # 上行 20ms/帧（05 文档 6.2 节）


def make_pcm(seconds: float = 1.0, freq: float = 440.0) -> bytes:
    """生成一段正弦 PCM，冒充用户说话（MockASR 不听内容，只看时长）。"""
    count = int(SAMPLE_RATE * seconds)
    samples = array.array(
        "h",
        (int(6000 * math.sin(2 * math.pi * freq * n / SAMPLE_RATE))
         for n in range(count)),
    )
    return samples.tobytes()


async def recv_reply(ws, timeout: float = 15.0) -> dict:
    """收一轮回复直到 reply_end，返回汇总并做协议断言。"""
    meta = None
    audio_bytes = 0
    audio_frames = 0
    frame_sizes: list[int] = []
    push = None
    partial = None
    while True:
        message = await asyncio.wait_for(ws.recv(), timeout)
        if isinstance(message, (bytes, bytearray)):
            assert meta is not None, "收到音频帧但还没收到 reply_meta（顺序错误）"
            assert len(message) % 2 == 0, "PCM 帧字节数应为偶数（16bit 样本）"
            audio_bytes += len(message)
            audio_frames += 1
            frame_sizes.append(len(message))
            continue
        msg = json.loads(message)
        kind = msg.get("type")
        print(f"  <- {kind}: {json.dumps(msg, ensure_ascii=False)[:160]}")
        if kind == "asr_partial":
            partial = msg
        elif kind == "push":
            push = msg
        elif kind == "reply_meta":
            meta = msg
            assert meta["emotion"] in EMOTIONS, f"emotion 非法：{meta['emotion']}"
            assert meta["ear_action"] in EAR_ACTIONS, \
                f"ear_action 非法：{meta['ear_action']}"
            assert meta["led"] in LED_MODES or meta["led"].startswith("#"), \
                f"led 非法：{meta['led']}"
            assert meta.get("text"), "reply_meta.text 为空"
        elif kind == "reply_end":
            break
        elif kind == "error":
            raise AssertionError(f"服务端返回 error：{msg}")
        else:
            raise AssertionError(f"收到未知消息 type={kind}")
    assert meta is not None, "一轮结束却没收到 reply_meta"
    assert audio_bytes > 0, "没收到任何 TTS 音频"
    # 下行分帧应在 40~100ms（1280~3200 字节），最后一帧允许更短
    for size in frame_sizes[:-1]:
        assert 1280 <= size <= 3200, f"下行帧 {size} 字节不在 40~100ms 范围"
    return {"meta": meta, "push": push, "partial": partial,
            "audio_bytes": audio_bytes, "audio_frames": audio_frames,
            "audio_seconds": audio_bytes / (SAMPLE_RATE * 2)}


async def run(args: argparse.Namespace) -> None:
    headers = {"X-Device-Id": args.device_id}
    if args.token:
        headers["Authorization"] = f"Bearer {args.token}"
    # websockets 新版参数名 additional_headers，旧版 extra_headers
    try:
        ws = await websockets.connect(args.url, additional_headers=headers)
    except TypeError:
        ws = await websockets.connect(args.url, extra_headers=headers)
    async with ws:
        hello = {
            "type": "hello", "device_id": args.device_id, "fw": "1.0.0",
            "audio": {"rate": 16000, "bits": 16, "ch": 1, "codec": "pcm"},
            "persona_ver": 3, "battery": 82, "charging": False,
        }
        await ws.send(json.dumps(hello))
        print(f"-> hello（device={args.device_id}）")

        utt_id = "u-test-0001"
        await ws.send(json.dumps(
            {"type": "utterance_start", "utt_id": utt_id, "trigger": "touch"}))
        pcm = make_pcm(1.0)
        for offset in range(0, len(pcm), UPLINK_FRAME_BYTES):
            await ws.send(pcm[offset:offset + UPLINK_FRAME_BYTES])
        await ws.send(json.dumps(
            {"type": "utterance_end", "utt_id": utt_id, "duration_ms": 1000}))
        print(f"-> utterance {utt_id}：上行 PCM {len(pcm)} 字节")
        result = await recv_reply(ws)
        print(f"一轮对话 OK：emotion={result['meta']['emotion']} "
              f"ear={result['meta']['ear_action']} led={result['meta']['led']} "
              f"音频 {result['audio_frames']} 帧 / {result['audio_seconds']:.2f}s "
              f"回复「{result['meta']['text']}」")

        if args.bedtime:
            await ws.send(json.dumps(
                {"type": "event", "event": "touch_long", "ts": 1766700000}))
            print("-> event touch_long（应触发睡前故事 push）")
            story = await recv_reply(ws)
            assert story["push"] and story["push"]["kind"] == "bedtime_story", \
                "没收到 bedtime_story push"
            assert story["meta"]["emotion"] == "sleepy", \
                f"睡前故事 emotion 应为 sleepy，实际 {story['meta']['emotion']}"
            print(f"睡前故事 OK：音频 {story['audio_seconds']:.2f}s "
                  f"故事开头「{story['meta']['text'][:40]}…」")


def main() -> int:
    parser = argparse.ArgumentParser(description="回声小怪兽协议自测客户端")
    parser.add_argument("--url", default="ws://127.0.0.1:8765/v1/device")
    parser.add_argument("--device-id", default="a1b2c3")
    parser.add_argument("--token", default="",
                        help="服务端设了 DEVICE_TOKEN 时必填")
    parser.add_argument("--bedtime", action="store_true",
                        help="额外测试 touch_long 触发睡前故事")
    args = parser.parse_args()
    try:
        asyncio.run(run(args))
    except Exception as exc:  # noqa: BLE001 - 自测脚本统一报 FAIL
        print(f"FAIL：{type(exc).__name__}: {exc}")
        return 1
    print("PASS")
    return 0


if __name__ == "__main__":
    sys.exit(main())
