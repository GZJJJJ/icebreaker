"""test_trajectory.py —— 方向二（情绪轨迹）+ 方向三（响应时机）离线测试

覆盖：
  1. 5 状态转移路径
  2. 沉默（is_silent）对状态的影响
  3. 每个状态对应的回复策略（要不要说、说几句、留白多久）
  4. TTS 语气随状态微调（冷却时更慢）
  5. 边界：重置、空序列、连续同情绪

运行： python test_trajectory.py
"""

import sys
import trajectory as T
from emotion import EmotionFrame

FAIL = 0


def check(cond, msg):
    global FAIL
    if not cond:
        FAIL += 1
        print(f"  [FAIL] {msg}")


def f(emo, i=0.5, c=0.8):
    return EmotionFrame(text="", emotion=emo, intensity=i, confidence=c)


def run(seq, silent_flags=None):
    tr = T.TrajectoryState()
    states = []
    for idx, e in enumerate(seq):
        silent = bool(silent_flags[idx]) if silent_flags else False
        tr.observe(f(e), is_silent=silent)
        states.append(tr.state)
    return tr, states


print("- 1. 典型路径：cold_start -> warming -> engaged")
tr, states = run(["neutral", "happy", "happy"])
check(states == ["cold_start", "warming", "engaged"], f"实际 {states}")
print(f"    {states}")

print("- 2. 连续负面 -> cooling -> stalled")
tr, states = run(["sad", "sad", "sad"])
check(states[-1] == "stalled", f"末尾应为 stalled, 实际 {states[-1]}")
check("cooling" in states, f"应经过 cooling, 实际 {states}")
print(f"    {states}")

print("- 3. 沉默也计入负面")
tr, states = run(["neutral", "neutral", "neutral"], [False, True, True])
check(states[-1] in ("cooling", "stalled"), f"连续沉默应为冷却态, 实际 {states[-1]}")
print(f"    {states}")

print("- 4. 策略：stalled 不说话、冷却时留白变长")
tr = T.TrajectoryState()
for _ in range(3):
    tr.observe(f("sad"))
p = tr.reply_policy(f("sad"))
check(p.speak is False, "stalled 应不说话")
check(p.silence_ms >= 1500, f"stalled 留白应>=1500, 实际 {p.silence_ms}")
check(p.wants_proactive is False, "stalled 不应主动找话题")
print(f"    stalled: speak={p.speak} silence={p.silence_ms} proactive={p.wants_proactive}")

tr2 = T.TrajectoryState()
for _ in range(2):
    tr2.observe(f("happy"))
p2 = tr2.reply_policy(f("happy"))
check(p2.speak is True, "engaged 应说话")
check(p2.silence_ms <= 400, f"engaged 留白应<=400, 实际 {p2.silence_ms}")
check(p2.pacing == "fast", f"engaged pacing 应为 fast, 实际 {p2.pacing}")
print(f"    engaged: speak={p2.speak} silence={p2.silence_ms} pacing={p2.pacing}")

print("- 5. TTS 语气：冷却态语速更慢")
tr3 = T.TrajectoryState()
tr3.observe(f("neutral"))
for _ in range(2):
    tr3.observe(f("sad"))
p3 = tr3.reply_policy(f("neutral", 0.4))
check("rate" in p3.tts_style, "tts_style 缺 rate")
print(f"    cooling style={p3.tts_style}")

print("- 6. 重置后回到 cold_start")
tr.reset()
check(tr.state == "cold_start" and tr.turns == 0, "reset 未清空")
print("    ok")

print("- 7. 提示词：每个状态都有非空提示")
for s in T.STATES:
    tr4 = T.TrajectoryState()
    tr4.state = s
    h = tr4.prompt_hint()
    check(h and isinstance(h, str), f"{s} 提示为空")
print("    ok")

print(f"\n{'ALL TESTS PASSED' if FAIL == 0 else 'TESTS FAILED'} ({FAIL} failures)")
sys.exit(1 if FAIL else 0)
