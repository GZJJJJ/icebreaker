"""情绪轨迹状态机（方向二）+ 响应时机自适应（方向三）

为什么需要这两层
----------------
单轮情绪识别只知道"用户此刻什么心情"，但它回答不了三个社交破冰的真问题：

  1. 用户现在愿意聊吗？       -> 需要看连续几轮的走向，不是某一轮
  2. 我该主动开口还是该等？   -> 需要"社交状态"而不是"情绪标签"
  3. 我话该多长、该不该追问？ -> 需要把状态翻译成可执行的策略

本模块在单轮情绪之上增加一个 5 状态机：
    cold_start -> warming -> engaged -> cooling -> stalled
并输出一个 ReplyPolicy（要不要说、说多长、等多久、是否主动找话题）。

它同时服务于三条链路：
    话术（LLM prompt） / 语音（TTS 参数） / 时机（是否主动、留白多久）

接入方式
--------
    gateway/server.py 的 run_reply() 中，拿到 frame 之后：
        trajectory = get_trajectory()
        state = trajectory.observe(frame)
        policy = state.reply_policy()
        ...
        await send_json(ws, "trajectory.update", **state.for_wire())
        LLM prompt 追加 state.prompt_hint()
        TTS 用 policy.tts_params(frame)

    gateway/server.py 的 hint 逻辑（冷场轻提示）用 policy.wants_proactive
"""

from __future__ import annotations

import time
from dataclasses import dataclass, field
from typing import Any, Optional

try:
    from emotion import EmotionFrame, edge_tts_params
except ImportError:  # pragma: no cover
    EmotionFrame = Any  # type: ignore
    edge_tts_params = None  # type: ignore


# ---------------------------------------------------------------------------
# 1. 社交状态定义
# ---------------------------------------------------------------------------
# 每个状态对应一套社交策略。阈值都经过刻意设计：
#  - 单轮积极不足以说 engaged（需要连续 2 轮）
#  - 单轮负面不足以说 stalled（可能是"我有点紧张"这类自我介绍）
#  - cooling 需要"负面或沉默"连续出现

STATES = ("cold_start", "warming", "engaged", "cooling", "stalled")


@dataclass
class Step:
    """一次观察的快照，用来做状态转移判定。"""
    emotion: str
    intensity: float
    confidence: float
    at: float
    is_silent: bool = False       # 这一轮用户基本没说话，只是沉默


@dataclass
class TrajectoryState:
    state: str = "cold_start"
    turns: int = 0
    # 连续积极 / 连续负面 / 连续沉默 的计数
    pos_streak: int = 0
    neg_streak: int = 0
    silent_streak: int = 0
    # 最近若干轮的快照，用于趋势判定
    history: list[Step] = field(default_factory=list)
    # 上一次状态改变的时间，用于"别太快下结论"
    last_change_at: float = 0.0

    # ------------------------------------------------------------------
    # 状态转移
    # ------------------------------------------------------------------
    def observe(self, frame: EmotionFrame, is_silent: bool = False) -> "TrajectoryState":
        emo = frame.emotion
        now = time.time()

        if is_silent:
            self.silent_streak += 1
            self.neg_streak += 1
            self.pos_streak = 0
        else:
            self.silent_streak = 0

        if emo in ("happy",):
            self.pos_streak += 1
            self.neg_streak = 0
        elif emo in ("anxious", "sad", "angry"):
            self.neg_streak += 1
            self.pos_streak = 0
        else:  # neutral / confused
            # 中性不重置负面连续性（可能是"嗯""哦"这类应付）
            if not is_silent:
                pass

        self.history.append(Step(emo, frame.intensity, frame.confidence, now, is_silent))
        if len(self.history) > 8:
            self.history.pop(0)
        self.turns += 1

        prev = self.state
        self.state = self._decide()
        if self.state != prev:
            self.last_change_at = now
        return self

    def _decide(self) -> str:
        # 沉默或负面连着来 -> 往冷却/停滞走
        if self.neg_streak >= 3:
            return "stalled"
        if self.neg_streak >= 2:
            return "cooling"
        # 连续积极 -> 投入
        if self.pos_streak >= 2:
            return "engaged"
        # 第 1 轮或有积极信号但还不多 -> 升温
        if self.turns <= 2:
            return "warming" if self.turns > 1 else "cold_start"
        if self.pos_streak >= 1 and self.neg_streak == 0:
            return "warming"
        return self.state if self.state in ("engaged", "cooling", "stalled", "warming") else "warming"

    # ------------------------------------------------------------------
    # 策略
    # ------------------------------------------------------------------
    def reply_policy(self, frame: Optional[EmotionFrame] = None) -> "ReplyPolicy":
        return ReplyPolicy.from_state(self.state, self, frame)

    def for_wire(self) -> dict[str, Any]:
        return {
            "state": self.state,
            "turns": self.turns,
            "pos_streak": self.pos_streak,
            "neg_streak": self.neg_streak,
            "silent_streak": self.silent_streak,
        }

    def prompt_hint(self) -> str:
        return STATE_HINT.get(self.state, STATE_HINT["cold_start"])

    def reset(self) -> None:
        self.state = "cold_start"
        self.turns = 0
        self.pos_streak = self.neg_streak = self.silent_streak = 0
        self.history.clear()
        self.last_change_at = 0.0


# ---------------------------------------------------------------------------
# 2. 每个状态的对话提示（给 LLM）
# ---------------------------------------------------------------------------
STATE_HINT = {
    "cold_start": (
        "\n【社交状态】cold_start（刚开场，双方还不熟）"
        "\n- 第一句话要短、具体、容易接，别一上来就抛复杂问题。"
        "\n- 可以自我披露一点，降低对方压力。"
    ),
    "warming": (
        "\n【社交状态】warming（用户开始愿意聊）"
        "\n- 顺着用户刚说的点接住，不要再换新话题。"
        "\n- 可以适当追问一个细节，表现好奇。"
        "\n- 回复不超过 2 句。"
    ),
    "engaged": (
        "\n【社交状态】engaged（用户很投入）"
        "\n- 别打断、别总结，让对方多说。"
        "\n- 用短句回应（'真的吗''然后呢'），把舞台留给用户。"
    ),
    "cooling": (
        "\n【社交状态】cooling（用户话变少/情绪转低）"
        "\n- 先别推进新话题，给一个很容易回答的小问题或一句话认可。"
        "\n- 距离感要拿捏：别追问'你怎么了'，换成'不想聊这个也完全没问题'。"
    ),
    "stalled": (
        "\n【社交状态】stalled（连续冷下来/沉默）"
        "\n- 这一轮不要追问，可以简短换一个更轻的话题，或直接留白。"
        "\n- 允许说'我们先歇会儿也行'，给用户退出空间。"
    ),
}


# ---------------------------------------------------------------------------
# 3. 回复策略（方向三：响应时机自适应）
# ---------------------------------------------------------------------------
@dataclass
class ReplyPolicy:
    # 要不要说话
    speak: bool = True
    # 是否主动找话题（冷场轻提示）
    wants_proactive: bool = False
    # 最多几句
    max_sentences: int = 2
    # 建议留给用户的沉默（ms）
    silence_ms: int = 0
    # 语气参数（延续方向一的情绪化 TTS）
    tts_style: Optional[dict[str, str]] = None
    # 给板端的"说话时机"提示
    pacing: str = "normal"      # normal / slow / fast / hold

    @classmethod
    def from_state(cls, state: str, traj: "TrajectoryState",
                   frame: Optional[EmotionFrame] = None) -> "ReplyPolicy":
        # 基础策略
        if state == "cold_start":
            p = cls(max_sentences=1, silence_ms=800, pacing="normal")
        elif state == "warming":
            p = cls(max_sentences=2, silence_ms=600, pacing="normal")
        elif state == "engaged":
            p = cls(max_sentences=1, silence_ms=300, pacing="fast")
        elif state == "cooling":
            p = cls(max_sentences=1, silence_ms=1200, pacing="slow")
        else:  # stalled
            p = cls(speak=False, wants_proactive=False, max_sentences=0,
                    silence_ms=1800, pacing="hold")

        # 主动话题只在"没到僵局"且用户情绪不是强负面时允许
        p.wants_proactive = state in ("warming", "engaged", "cold_start")

        # 情绪化 TTS 参数
        if frame is not None and edge_tts_params is not None:
            style = edge_tts_params(frame.emotion, frame.intensity)
            # 状态本身也影响语速：冷却时更慢
            if state in ("cooling", "stalled") and frame.emotion in ("neutral", "happy"):
                style = dict(style)
                style["rate"] = _bump_pct(style.get("rate", "+0%"), -4)
            p.tts_style = style
        return p


def _bump_pct(val: str, delta: int) -> str:
    """把 '+8%' 变成 '+4%'（夹在合理范围）。"""
    if not val.endswith("%"):
        return val
    n = int(val[:-1]) + delta
    n = max(-15, min(12, n))
    return f"{n:+d}%"


# ---------------------------------------------------------------------------
# 4. 全局单例（一个会话一个）
# ---------------------------------------------------------------------------
_trajectory: Optional[TrajectoryState] = None


def get_trajectory() -> TrajectoryState:
    global _trajectory
    if _trajectory is None:
        _trajectory = TrajectoryState()
    return _trajectory


def reset_trajectory() -> None:
    global _trajectory
    _trajectory = TrajectoryState()
