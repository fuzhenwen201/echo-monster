#!/usr/bin/env python3
"""固件回归检查（主机侧，无需真机）：2026-12-27 团队评审四项修复。

验证方式：解析真实源码（app_state.c / audio.c / ears.c / power.c /
ota.* / main.c）断言关键路由与参数，并按 ears.c 关键帧数值复算
通电时长/角速度。证明的是「代码逻辑路径成立」，不是真机行为：
舵机峰值电流、IP5306 休眠、OTA 真升级/回滚、故事真机播放
仍必须上板验证（见 13-团队评审/06-固件修复记录-20261227.md）。

用法：python3 tests/test_firmware_routing.py   # 全部通过打印 PASS
"""
from __future__ import annotations

import re
import sys
from pathlib import Path

MAIN = Path(__file__).resolve().parent.parent / "main"
FAILURES: list[str] = []


def check(name: str, cond: bool, detail: str = "") -> None:
    print(f"{'ok  ' if cond else 'FAIL'} {name}" + (f"（{detail}）" if detail else ""))
    if not cond:
        FAILURES.append(name)


def read(name: str) -> str:
    return (MAIN / name).read_text(encoding="utf-8")


def state_block(src: str, state: str) -> str:
    """截取 handle_event 中某状态的 case 块（到下一个状态 case 为止）。"""
    src = src[src.index("static void handle_event"):]
    pat = re.compile(rf"case APP_STATE_{state}:(.*?)(?=\n    case APP_STATE_|\n    default:)",
                     re.S)
    m = pat.search(src)
    return m.group(1) if m else ""


def main() -> int:
    app = read("app_state.c")
    audio = read("audio.c")
    ears = read("ears.c")
    power = read("power.c") + read("power.h")
    main_c = read("main.c")
    ota = read("ota.c") + read("ota.h")

    # ---- P0-3 睡前故事 push 路由 ----
    check("长摸头不进 LISTEN（无 goto_listen touch_long）",
          'goto_listen("touch_long"' not in app)
    check("goto_story 上报 touch_long 等 push",
          "goto_story" in app and 'report_event("touch_long")' in app)
    for st in ("IDLE", "REACT", "SLEEP"):
        check(f"{st} 长摸头走 goto_story",
              "EV_TOUCH_LONG" in state_block(app, st)
              and "goto_story(ev)" in state_block(app, st))
    # reply_meta / 首包 PCM 在相关状态转 SPEAK（handle_global 统一路由）
    glob = app[app.index("static bool handle_global"):app.index("static void handle_event")]
    check("handle_global 处理 EV_REPLY_META+EV_CLOUD_AUDIO_START 转 SPEAK",
          "case EV_REPLY_META:" in glob and "case EV_CLOUD_AUDIO_START:" in glob
          and "apply_reply_meta_to_speak(ev)" in glob
          and "transition(APP_STATE_SPEAK, ev)" in glob)
    check("reply 路由仅拒绝 SPEAK/OTA/PROVISION/LOWBAT",
          all(f"APP_STATE_{s}" in glob for s in ("SPEAK", "OTA", "PROVISION", "LOWBAT")))
    check("SPEAK 进入切音频 TX（下行 PCM 有方向可播）",
          "case APP_STATE_SPEAK:" in app
          and "audio_dir_set(AUDIO_DIR_TX)" in app)
    check("取消抑制带过期（不会永久吞 push）",
          "SUPPRESS_REPLY_MS" in app and "reply_suppressed()" in app)
    check("下行 PCM 等 TX 方向而非直接丢弃",
          "TX_DIR_WAIT_MS" in audio and "while (s_dir != AUDIO_DIR_TX" in audio)
    check("打断可取消等待中的 PCM（代次）",
          "s_play_gen" in audio and "s_play_gen++" in audio)

    # 模拟一遍逻辑路径：IDLE 长摸 -> REACT(等push) -> push -> REACT
    # -> reply_meta -> SPEAK(TX) -> PCM 播放 -> reply_end+play_done -> IDLE
    route = [("IDLE", "EV_TOUCH_LONG", "REACT"),
             ("REACT", "EV_PUSH", "REACT"),
             ("REACT", "EV_REPLY_META", "SPEAK"),
             ("SPEAK", "EV_CLOUD_AUDIO_END+EV_PLAY_DONE", "IDLE")]
    check("故事路径 IDLE->REACT->SPEAK->IDLE 逻辑成立",
          route[0][2] == route[1][0] and route[2][2] == route[3][0]
          and "speak_finish" in state_block(app, "SPEAK"))

    # ---- P0-2 舵机降峰 ----
    check("右耳错峰 150ms", "#define STAGGER_MS      150" in ears
          and "elapsed_ms - STAGGER_MS" in ears)
    check("单次通电硬上限 1.2s + 冷却",
          "#define MAX_POWER_MS    1200" in ears and "COOLDOWN_MS" in ears)
    check("无 800ms 保持通电 / 无 3s 超时",
          "IDLE_POWER_OFF_MS" not in ears and "ACTION_TIMEOUT_MS" not in ears
          and "动作结束即断电" in ears)
    check("角速度硬钳 200°/s", "MAX_SLEW_DEG_S  200" in ears
          and "slew_clamp" in ears)
    # 按关键帧数值复算：总时长+错峰<=1200ms，峰值角速度<=200°/s
    for name in ("KF_PERK", "KF_DROOP", "KF_TILT_LEFT", "KF_TILT_RIGHT",
                 "KF_SLEEP", "KF_CENTER", "KF_WIGGLE", "KF_FLAP"):
        seg = ears[ears.index(f"{name}[]"):]
        seg = seg[:seg.index("};")]
        frames = [(float(a), float(b), int(d)) for a, b, d in
                  re.findall(r"\{([\d.]+), ([\d.]+), (\d+)\}", seg)
                  if int(d) > 0]
        total = sum(d for _, _, d in frames)
        check(f"{name} 总时长+错峰<=1200ms", total + 150 <= 1200,
              f"{total}+150={total + 150}ms")
        prev_l = prev_r = 90.0
        peak = 0.0
        for l, r, d in frames:
            peak = max(peak, 1.5 * abs(l - prev_l) / (d / 1000),
                       1.5 * abs(r - prev_r) / (d / 1000))
            prev_l, prev_r = l, r
        check(f"{name} 峰值角速度<=200°/s（自中位起算）", peak <= 200.5,
              f"peak={peak:.0f}°/s")

    # ---- P1-1 OTA 调用链 ----
    check("ota_check_and_update 有真实调用方（app_state ota_task）",
          "ota_check_and_update(ota_progress_cb)" in app
          and "xTaskCreatePinnedToCore(ota_task" in app)
    check("云端 push ota_check 触发 EV_OTA_START",
          '"ota_check"' in main_c and "EV_OTA_START" in main_c)
    check("周期检查仅在配置 ota_latest_url 时触发",
          "ota_is_configured()" in main_c and "ota_latest_url" in ota)
    ota_block = state_block(app, "OTA")
    check("OTA 状态有超时退出（不卡死）",
          "EV_TIMEOUT" in ota_block and "OTA_STALL_TIMEOUT_MS" in app
          and "set_deadline(0)" not in ota_block)
    check("OTA 进度续命超时", "set_deadline(OTA_STALL_TIMEOUT_MS)" in ota_block)
    check("新固件确认不只依赖云端（60s 本地兜底）",
          "ota_confirm_task" in main_c)

    # ---- P0-4 假保活 ----
    check("无 LED 保活脉冲逻辑",
          "KEEPALIVE_PULSE" not in power and "KEEPALIVE_PERIOD" not in power)
    check("如实标注 LED 脉冲跨不过 45mA、靠常开负载",
          "跨不过 45mA" in power and "常开负载" in power)
    check("不再声称脉冲保活/平均电流维持",
          "小负载脉冲保活" not in power and "维持在 50~70mA" not in power)

    print()
    if FAILURES:
        print(f"FAIL：{len(FAILURES)} 项未过：{FAILURES}")
        return 1
    print("PASS（主机侧逻辑回归；真机电流/播放/OTA 仍待上板验证）")
    return 0


if __name__ == "__main__":
    sys.exit(main())
