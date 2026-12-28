"""三层记忆的 JSON 文件存储（05-固件方案.md 第 7 节）。

云端为准、设备只是缓存。三层：
1. 工作记忆：最近 10 轮对话上下文        -> <data>/<device>/working.json
2. 当天碎片：今天的事件/情绪/人物，按日归档 -> <data>/<device>/fragments/YYYY-MM-DD.json
3. 长期人格：口头禅/偏好/称呼/重要日期/性格 -> <data>/<device>/long_term.json

隐私（05 文档第 7 节）：原始音频不落盘（本模块只存文本）；记忆可一键
导出/删除，见 export_device() / delete_device()，上层接 HTTP 接口即可。
"""
from __future__ import annotations

import json
import re
import shutil
import threading
from datetime import date, datetime
from pathlib import Path
from typing import Any

MAX_WORKING_ROUNDS = 10  # 工作记忆保留最近 10 轮（05 文档第 7 节）
_SAFE_DEVICE = re.compile(r"[^A-Za-z0-9._-]+")


def _default_long_term() -> dict[str, Any]:
    return {
        "user_name": "主人",
        "personality": {"playfulness": 0.6, "clinginess": 0.7},
        "catchphrases": [],
        "preferences": [],
        "important_dates": [],
    }


class MemoryStore:
    """线程安全的 JSON 文件记忆存储。写入走临时文件+原子改名，防半截文件。"""

    def __init__(self, data_dir: str | Path = "data") -> None:
        self.root = Path(data_dir)
        self.root.mkdir(parents=True, exist_ok=True)
        self._lock = threading.Lock()

    # ---------- 路径 ----------
    def _device_dir(self, device_id: str) -> Path:
        # device_id 来自网络，必须清洗，禁止路径穿越
        safe = _SAFE_DEVICE.sub("_", device_id or "unknown")[:64] or "unknown"
        path = self.root / safe
        path.mkdir(parents=True, exist_ok=True)
        return path

    @staticmethod
    def _read_json(path: Path, default: Any) -> Any:
        try:
            return json.loads(path.read_text(encoding="utf-8"))
        except (OSError, json.JSONDecodeError):
            return default

    @staticmethod
    def _write_json(path: Path, payload: Any) -> None:
        path.parent.mkdir(parents=True, exist_ok=True)
        tmp = path.with_suffix(path.suffix + ".tmp")
        tmp.write_text(
            json.dumps(payload, ensure_ascii=False, indent=2), encoding="utf-8"
        )
        tmp.replace(path)

    # ---------- 读取快照（拼 prompt 用） ----------
    def snapshot(self, device_id: str, day: date | None = None) -> dict[str, Any]:
        day = day or date.today()
        with self._lock:
            base = self._device_dir(device_id)
            long_term = {**_default_long_term(),
                         **self._read_json(base / "long_term.json", {})}
            fragments = self._read_json(
                base / "fragments" / f"{day.isoformat()}.json", []
            )
            working = self._read_json(base / "working.json", [])
        return {
            "long_term": long_term,
            # prompt 里只带碎片文本，按时间顺序
            "fragments": [f["text"] for f in fragments if f.get("text")],
            "working": working,
        }

    # ---------- 写入 ----------
    def add_turn(self, device_id: str, user_text: str, reply_text: str) -> None:
        """一轮对话进工作记忆，只保留最近 MAX_WORKING_ROUNDS 轮。"""
        with self._lock:
            path = self._device_dir(device_id) / "working.json"
            working = self._read_json(path, [])
            working.append({
                "ts": datetime.now().isoformat(timespec="seconds"),
                "user": user_text,
                "assistant": reply_text,
            })
            self._write_json(path, working[-MAX_WORKING_ROUNDS:])

    def add_memory_items(
        self, device_id: str, items: list[dict[str, str]]
    ) -> list[dict[str, str]]:
        """把 LLM 抽取的 memory 字段分层写入，返回实际写入的条目。

        fragment -> 当天碎片；catchphrase/preference -> 长期人格（去重）。
        """
        written: list[dict[str, str]] = []
        if not items:
            return written
        with self._lock:
            base = self._device_dir(device_id)
            frag_path = base / "fragments" / f"{date.today().isoformat()}.json"
            fragments = self._read_json(frag_path, [])
            long_term = {**_default_long_term(),
                         **self._read_json(base / "long_term.json", {})}
            frag_changed = lt_changed = False
            for item in items:
                kind, text = item.get("kind"), (item.get("text") or "").strip()
                if not text:
                    continue
                if kind == "fragment":
                    if text not in [f.get("text") for f in fragments]:
                        fragments.append({
                            "ts": datetime.now().isoformat(timespec="seconds"),
                            "text": text,
                        })
                        frag_changed = True
                        written.append(item)
                elif kind in ("catchphrase", "preference"):
                    key = "catchphrases" if kind == "catchphrase" else "preferences"
                    if text not in long_term[key]:
                        long_term[key].append(text)
                        lt_changed = True
                        written.append(item)
            if frag_changed:
                self._write_json(frag_path, fragments)
            if lt_changed:
                self._write_json(base / "long_term.json", long_term)
        return written

    def add_fragment(self, device_id: str, text: str) -> None:
        """本地事件等非 LLM 来源的碎片（如 battery_low 一般不记，shake 可记）。"""
        self.add_memory_items(device_id, [{"kind": "fragment", "text": text}])

    # ---------- 每日汇总（占位） ----------
    def daily_summary(self, device_id: str, day: date | None = None) -> dict[str, Any]:
        """每日离线汇总占位实现：把当天碎片拼成摘要落盘。

        真实产品应在此调用 LLM 做离线汇总，并把反复出现的偏好/口头禅
        晋升进 long_term.json（05 文档第 7 节「每日离线汇总」）。
        这里先用规则拼接，保证数据通路完整、可测。
        """
        day = day or date.today()
        with self._lock:
            base = self._device_dir(device_id)
            fragments = self._read_json(
                base / "fragments" / f"{day.isoformat()}.json", []
            )
            texts = [f["text"] for f in fragments if f.get("text")]
            summary = {
                "date": day.isoformat(),
                "fragment_count": len(texts),
                "summary": "；".join(texts) if texts else "今天没有记录到碎片。",
                "placeholder": True,  # 提醒：这是规则拼接，不是 LLM 汇总
            }
            self._write_json(base / "summaries" / f"{day.isoformat()}.json", summary)
            return summary

    # ---------- 导出 / 删除（隐私接口） ----------
    def export_device(self, device_id: str) -> dict[str, Any]:
        """导出该设备全部记忆（供用户查看/带走）。"""
        with self._lock:
            base = self._device_dir(device_id)
            fragments: dict[str, Any] = {}
            frag_dir = base / "fragments"
            if frag_dir.exists():
                for path in sorted(frag_dir.glob("*.json")):
                    fragments[path.stem] = self._read_json(path, [])
            return {
                "device_id": device_id,
                "long_term": self._read_json(base / "long_term.json",
                                             _default_long_term()),
                "working": self._read_json(base / "working.json", []),
                "fragments": fragments,
            }

    def delete_device(self, device_id: str) -> bool:
        """删除该设备全部记忆。只删 root 之内的目录，防误删。"""
        with self._lock:
            base = self._device_dir(device_id)
            if self.root.resolve() not in base.resolve().parents:
                return False
            shutil.rmtree(base, ignore_errors=True)
            return not base.exists()
