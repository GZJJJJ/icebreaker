"""情绪识别（双供应商自适应版）—— 跑在 Gateway 侧。

工作方式
--------
原方案设想用多模态模型直接听音频拿情绪；但网关当前栈没有"听声音"的接口，
因此拆成两路再融合：

    A 路（声音）：本地计算韵律特征（F0/语速/停顿/能量），纯 numpy，零成本、零延迟
    B 路（文字）：文本模型对转写做情绪分类（可关）
        供应商自适应：有 DASHSCOPE_API_KEY（项目当前默认栈：百炼）用百炼，
        否则退回 SILICONFLOW_API_KEY（SiliconFlow）

两路加权融合，冲突时以降级策略处理。代价是准确率低于多模态 omni，
但不需要新增账号与凭据。

接入点
------
    gateway/server.py 的 run_reply() 中，ASR 之后、LLM 之前：
        frame = await analyze_emotion(pcm, recognized)
        await send_json(ws, "emotion.update", **frame.for_wire())

    gateway/providers.py 的 System prompt 追加 frame.prompt_hint()
    gateway/providers.py 的 EdgeTtsProvider 传入 frame.tts_params()

依赖：numpy、httpx（已在网关环境中，httpx 本就是 requirements）
"""

from __future__ import annotations

import asyncio
import io
import json
import math
import os
import wave
from dataclasses import dataclass, field
from typing import Any, Optional

import numpy as np

EMOTIONS = ("neutral", "happy", "anxious", "sad", "angry", "confused")

SILICONFLOW_CHAT_URL = "https://api.siliconflow.cn/v1/chat/completions"


# ---------------------------------------------------------------------------
# 1. 数据结构
# ---------------------------------------------------------------------------
@dataclass
class Prosody:
    duration_ms: int = 0
    speech_ratio: float = 0.0
    rms_mean: float = 0.0
    energy_db: float = 0.0
    f0_mean_hz: float = 0.0
    f0_std_hz: float = 0.0
    speech_rate_sps: float = 0.0
    pause_ratio: float = 0.0
    max_pause_ms: int = 0

    def as_dict(self) -> dict[str, Any]:
        return {k: (round(v, 3) if isinstance(v, float) else v)
                for k, v in self.__dict__.items()}


@dataclass
class EmotionFrame:
    text: str
    emotion: str
    intensity: float
    confidence: float
    trend: str = "steady"
    evidence: list[str] = field(default_factory=list)
    prosody: Optional[Prosody] = None
    source: str = "fused"

    # -- 下发给板端（与 firmware 的 ice_emotion_link 字段对齐） --
    def for_wire(self, request_id: int = 0) -> dict[str, Any]:
        return {
            "emotion": self.emotion,
            "intensity": round(self.intensity, 2),
            "confidence": round(self.confidence, 2),
            "trend": self.trend,
            "request_id": request_id,
            "source": self.source,
        }

    # -- 给 LLM 的提示（内容侧随情绪调整） --
    def prompt_hint(self) -> str:
        return build_prompt_hint(self)

    # -- 给 Edge TTS 的参数（声音侧随情绪调整） --
    def tts_params(self) -> dict[str, Any]:
        return edge_tts_params(self.emotion, self.intensity)


# ---------------------------------------------------------------------------
# 2. 本地韵律分析（与固件 / 原方案同算法，纯 numpy）
# ---------------------------------------------------------------------------
def _pcm_to_float(pcm: bytes, sample_rate: int) -> np.ndarray:
    if len(pcm) % 2:
        pcm = pcm[:-1]
    x = np.frombuffer(pcm, dtype="<i2").astype(np.float32) / 32768.0
    return x


def analyze_prosody(pcm: bytes, sample_rate: int = 16000,
                    frame_ms: int = 25, hop_ms: int = 10) -> Prosody:
    """从 PCM16 单声道音频提取韵律特征。"""
    x = _pcm_to_float(pcm, sample_rate)
    dur_ms = int(1000 * len(x) / sample_rate)
    if len(x) < sample_rate // 2:
        return Prosody(duration_ms=dur_ms)

    win = int(sample_rate * frame_ms / 1000)
    hop = int(sample_rate * hop_ms / 1000)
    n = 1 + max(0, (len(x) - win) // hop)
    if n <= 2:
        return Prosody(duration_ms=dur_ms)

    idx = np.arange(win)[None, :] + hop * np.arange(n)[:, None]
    frames = x[idx]

    rms = np.sqrt((frames ** 2).mean(axis=1) + 1e-12)
    floor = np.percentile(rms, 10) + 1e-6
    voiced = rms > max(floor * 3.0, 0.004)

    # 语速：滞回阈值检测音节起始
    env = np.convolve(rms, np.ones(5) / 5, mode="same")
    v_env = env[voiced] if voiced.any() else env
    med = float(np.median(v_env))
    hi = float(np.percentile(v_env, 90))
    thr_hi = med + 0.25 * max(hi - med, 1e-6)
    thr_lo = med + 0.02 * max(hi - med, 1e-6)
    onsets = 0
    armed = True
    for v in env:
        if armed and v > thr_hi:
            onsets += 1
            armed = False
        elif not armed and v < thr_lo:
            armed = True
    voiced_sec = max(0.2, voiced.sum() * hop_ms / 1000)
    speech_rate = onsets / voiced_sec
    if onsets == 0 and voiced.sum() * hop_ms >= 300:
        speech_rate = 3.0

    # 基频（自相关，80~400Hz）
    f0s: list[float] = []
    fmin, fmax = 80, 400
    for i in np.where(voiced)[0]:
        f = frames[i] - frames[i].mean()
        if float(np.dot(f, f)) < 1e-6:
            continue
        ac = np.correlate(f, f, mode="full")[win - 1:]
        lo, hi_l = int(sample_rate / fmax), min(int(sample_rate / fmin), len(ac) - 1)
        if hi_l <= lo + 2:
            continue
        lag = lo + int(np.argmax(ac[lo:hi_l]))
        if ac[lag] > 0.45 * ac[0]:
            f0s.append(sample_rate / lag)

    f0 = np.array(f0s) if f0s else np.array([0.0])
    f0v = f0[f0 > 0]

    # 静音段
    pauses_ms: list[int] = []
    run = 0
    for v in (~voiced):
        if v:
            run += 1
        else:
            if run:
                pauses_ms.append(run * hop_ms)
            run = 0

    return Prosody(
        duration_ms=dur_ms,
        speech_ratio=float(voiced.mean()) if len(voiced) else 0.0,
        rms_mean=float(rms[voiced].mean()) if voiced.any() else 0.0,
        energy_db=float(20 * math.log10(max(1e-6, float(rms[voiced].mean()) if voiced.any() else 1e-6))),
        f0_mean_hz=float(f0v.mean()) if len(f0v) else 0.0,
        f0_std_hz=float(f0v.std()) if len(f0v) else 0.0,
        speech_rate_sps=float(speech_rate),
        pause_ratio=float((~voiced).mean()),
        max_pause_ms=int(max(pauses_ms) if pauses_ms else 0),
    )


def prosody_emotion(p: Prosody) -> tuple[str, float, float, list[str]]:
    """仅凭声音的粗判。返回 (emotion, intensity, confidence, evidence)。

    刻意保守：音高/SES 特征在 16k 采样、单声道、短句上噪声很大，
    宁判 neutral，也不要误判去"哄"一个其实没情绪的人。
    """
    if p.duration_ms < 600 or p.speech_ratio < 0.15:
        return "neutral", 0.3, 0.15, ["声音:有效语音过短"]

    ev: list[str] = []
    score: dict[str, float] = {e: 0.0 for e in EMOTIONS}

    # 焦虑：语速快 + 音高起伏大 + 停顿碎
    if p.speech_rate_sps > 5.0:
        score["anxious"] += 0.35
        ev.append("语速偏快")
    if p.f0_std_hz > 40:
        score["anxious"] += 0.30
        score["happy"] += 0.10
        ev.append("音高起伏大")
    if p.pause_ratio > 0.5 and p.speech_rate_sps > 4.5:
        score["anxious"] += 0.15

    # 低落：语速慢 + 停顿多 + 音高低
    if p.speech_rate_sps < 2.5:
        score["sad"] += 0.35
        ev.append("语速慢")
    if p.pause_ratio > 0.45:
        score["sad"] += 0.30
        ev.append("停顿多")
    if 0 < p.f0_mean_hz < 150:
        score["sad"] += 0.15
        ev.append("音高偏低")

    # 开心：音高偏高 + 起伏大 + 语速中快
    if p.f0_mean_hz > 220 and p.f0_std_hz > 30:
        score["happy"] += 0.35
        ev.append("音高偏高且起伏")
    if 3.5 < p.speech_rate_sps < 6.5 and p.pause_ratio < 0.3:
        score["happy"] += 0.15

    # 生气：能量高 + 语速快 + 停停顿少
    if p.energy_db > -18 and p.speech_rate_sps > 5.0 and p.pause_ratio < 0.25:
        score["angry"] += 0.30
        ev.append("音量大且急促")

    best = max(score, key=lambda k: score[k])
    top = score[best]
    if top < 0.35:
        return "neutral", 0.35, 0.25, ["声音:无明显情绪线索"]

    inten = min(1.0, 0.4 + top * 0.6)
    conf = min(0.6, 0.25 + top * 0.5)
    return best, inten, conf, [f"声音:{'; '.join(ev[:3])}"]


# ---------------------------------------------------------------------------
# 3. 文字情绪（SiliconFlow 文本模型）
# ---------------------------------------------------------------------------
_LEX = {
    "happy": ["哈哈", "开心", "太好了", "好耶", "太棒", "有意思", "笑死", "喜欢", "超喜欢"],
    "anxious": ["紧张", "怎么办", "怕", "不安", "不敢", "慌", "忐忑", "担心"],
    "sad": ["唉", "算了", "没意思", "好累", "累死", "不开心", "难过", "失望", "孤独"],
    "angry": ["烦", "无语", "别问了", "烦不烦", "烦死", "闭嘴", "吵"],
    "confused": ["没听懂", "没听清", "啥意思", "再说一遍", "啊？"],
}


def lexicon_emotion(text: str) -> tuple[str, float, list[str]]:
    hits: dict[str, list[str]] = {}
    for emo, words in _LEX.items():
        found = [w for w in words if w in text]
        if found:
            hits[emo] = found
    if not hits:
        return "neutral", 0.3, []
    emo = max(hits, key=lambda k: len(hits[k]))
    return emo, min(0.8, 0.4 + 0.15 * len(hits[emo])), [f"文字:{w}" for w in hits[emo]]


_TEXT_PROMPT = """你是情绪分类器。根据用户这句话的内容判断情绪。
只输出一行 JSON，不要解释：{"emotion":"neutral|happy|anxious|sad|angry|confused","confidence":0~1}
判断规则：
- 只是陈述事实、回答提问 -> neutral
- 不要过度解读；判断不准时 confidence 给低值（<0.5）
- 这是初次见面的社交场景，情绪通常比较轻，不要判得很极端"""


DASHSCOPE_CHAT_URL = "https://dashscope.aliyuncs.com/compatible-mode/v1/chat/completions"


async def classify_text(api_key: str, text: str,
                        model: str = "Qwen/Qwen2.5-7B-Instruct",
                        timeout: float = 5.0,
                        base_url: str = SILICONFLOW_CHAT_URL) -> tuple[str, float, str]:
    """用文本模型判情绪。默认走 SiliconFlow，可传 base_url 走百炼。

    失败时抛异常，由上层降级。
    """
    import httpx

    async with httpx.AsyncClient(timeout=timeout) as client:
        resp = await client.post(
            base_url,
            headers={"Authorization": f"Bearer {api_key}"},
            json={
                "model": model,
                "messages": [
                    {"role": "system", "content": _TEXT_PROMPT},
                    {"role": "user", "content": text},
                ],
                "max_tokens": 60,
                "temperature": 0,
            },
        )
        resp.raise_for_status()
        content = resp.json()["choices"][0]["message"]["content"]
    content = content.strip()
    if content.startswith("```"):
        content = content.strip("`").replace("json", "", 1).strip()
    data = json.loads(content)
    emo = data.get("emotion", "neutral")
    if emo not in EMOTIONS:
        emo = "neutral"
    return emo, float(data.get("confidence", 0.4)), "文字模型判定"


# ---------------------------------------------------------------------------
# 4. 融合 + 轨迹
# ---------------------------------------------------------------------------
_TREND_NEGATIVE_TO_OK = {"anxious", "sad", "angry"}


def fuse(audio_res: tuple, text_res: Optional[tuple]) -> EmotionFrame:
    """两路加权融合。声音权重更高（需求 2 强调的是"从语音判断"）。"""
    a_emo, a_int, a_conf, a_ev = audio_res
    if text_res is None:
        emo, conf, ev = a_emo, a_conf, a_ev
        source = "audio"
    else:
        t_emo, t_conf, t_note = text_res
        if a_emo == t_emo:
            emo = a_emo
            conf = min(1.0, 0.5 * a_conf + 0.5 * t_conf + 0.2)
            ev = a_ev + [t_note]
        elif a_conf >= 0.45:
            emo, conf, ev = a_emo, a_conf * 0.85, a_ev + [f"{t_note}:{t_emo}(采信声音)"]
        elif t_conf >= 0.6:
            emo, conf, ev = t_emo, t_conf * 0.85, a_ev + [f"{t_note}:{t_emo}"]
        else:
            emo, conf, ev = "neutral", 0.3, a_ev + [f"{t_note}:{t_emo}(冲突,取中性)"]
        source = "fused"

    return EmotionFrame(
        text="", emotion=emo, intensity=float(a_int),
        confidence=float(min(1.0, conf)), evidence=ev[:4], source=source,
    )


def compute_trend(history: list[str], cur: str) -> str:
    if not history:
        return "steady"
    prev = history[-1]
    if cur == prev:
        return "steady"
    if prev in _TREND_NEGATIVE_TO_OK and cur in ("neutral", "happy"):
        return "calmer"
    if prev in ("neutral", "happy") and cur in _TREND_NEGATIVE_TO_OK:
        return "low_turn"
    return "steady"


# ---------------------------------------------------------------------------
# 5. 主入口（供 server.py 调用）
# ---------------------------------------------------------------------------
_history: list[str] = []


async def analyze_emotion(pcm: bytes, text: str,
                          sample_rate: int = 16000) -> EmotionFrame:
    """识别一轮用户情绪。任何失败都返回合法帧，绝不抛异常。"""
    prosody = analyze_prosody(pcm, sample_rate)
    audio_res = prosody_emotion(prosody)

    text_res: Optional[tuple] = None
    enable_text = os.getenv("ICEBREAK_EMOTION_TEXT", "1") == "1"
    # 供应商自适应：有百炼 Key 用百炼（项目当前默认栈），否则退回 SiliconFlow
    dash_key = os.getenv("DASHSCOPE_API_KEY", "")
    sf_key = os.getenv("SILICONFLOW_API_KEY", "")
    if dash_key:
        api_key = dash_key
        base_url = DASHSCOPE_CHAT_URL
        default_model = os.getenv("ICEBREAK_EMOTION_MODEL", "qwen-flash")
    else:
        api_key = sf_key
        base_url = SILICONFLOW_CHAT_URL
        default_model = os.getenv("ICEBREAK_EMOTION_MODEL", "Qwen/Qwen2.5-7B-Instruct")
    if enable_text and api_key and text.strip():
        try:
            model = default_model
            timeout = float(os.getenv("ICEBREAK_EMOTION_TIMEOUT", "5"))
            emo, conf, note = await asyncio.wait_for(
                classify_text(api_key, text, model, timeout, base_url), timeout=timeout + 1)
            text_res = (emo, conf, note)
        except Exception as e:  # noqa: BLE001
            text_res = None
            _lex = lexicon_emotion(text)
            if _lex[0] != "neutral":
                text_res = (_lex[0], _lex[1], "词典兜底")

    frame = fuse(audio_res, text_res)
    frame.text = text
    frame.prosody = prosody
    frame.trend = compute_trend(_history, frame.emotion)
    _history.append(frame.emotion)
    if len(_history) > 8:
        _history.pop(0)
    return frame


def reset_history() -> None:
    _history.clear()


# ---------------------------------------------------------------------------
# 6. 情绪 → 内容 / 声音
# ---------------------------------------------------------------------------
TALK_STRATEGY = {
    "neutral": "正常推进话题。",
    "happy": "顺着用户的兴致往下聊，不要立刻换话题。",
    "anxious": "先一句话承接感受，再给一个很小、很好回答的问题。不要说'别紧张'。",
    "sad": "先陪伴，不急着给建议、不强行打气，用短句留白。",
    "angry": "先认可对方的情绪，不辩解、不反问，把主动权交回用户。",
    "confused": "换个更简单的说法重述，一次只说一件事。",
}


def build_prompt_hint(frame: EmotionFrame) -> str:
    lines = [
        "",
        "【用户当前情绪】（仅用于调整你的表达，不要把标签念出来）",
        f"- 情绪：{frame.emotion}（强度 {frame.intensity:.2f}，置信 {frame.confidence:.2f}）",
        f"- 应对：{TALK_STRATEGY.get(frame.emotion, TALK_STRATEGY['neutral'])}",
    ]
    if frame.evidence:
        lines.append(f"- 依据：{'; '.join(frame.evidence)}")
    if frame.trend == "calmer":
        lines.append("- 情绪在缓和：可以自然把话题往前带。")
    elif frame.trend == "low_turn":
        lines.append("- 情绪转阴：更温和，先别推进新话题。")
    return "\n".join(lines)


# Edge TTS 只支持 prosody 层面的控制（rate/pitch/volume），没有情感标签
_EDGE_STYLE = {
    "neutral": dict(rate="+0%", pitch="+0Hz", volume="+0%"),
    "happy": dict(rate="+8%", pitch="+3Hz", volume="+0%"),
    "anxious": dict(rate="-8%", pitch="-2Hz", volume="-3%"),
    "sad": dict(rate="-12%", pitch="-4Hz", volume="-5%"),
    "angry": dict(rate="-6%", pitch="-2Hz", volume="+0%"),
    "confused": dict(rate="-5%", pitch="+0Hz", volume="+0%"),
}


def edge_tts_params(emotion: str, intensity: float = 0.5) -> dict[str, str]:
    """返回 edge_tts.Communicate 的 rate/pitch/volume 参数。

    幅度故意很小：Edge TTS 对 prosody 很敏感，调过大会"机器人腔"。
    """
    base = _EDGE_STYLE.get(emotion, _EDGE_STYLE["neutral"])
    k = max(0.0, min(1.0, intensity))

    def scale(val: str, factor: float) -> str:
        n = int(val.rstrip("%Hz"))
        if val.endswith("%"):
            return f"{int(n * factor * (0.5 + k)):+d}%"
        return f"{int(n * factor * (0.5 + k)):+d}Hz"

    return {
        "rate": scale(base["rate"], 1.0),
        "pitch": scale(base["pitch"], 1.0),
        "volume": scale(base["volume"], 1.0),
    }
