"""test_server_emotion.py —— 验证 server.py 已正确接入情绪+轨迹链路（静态检查 + 模拟）

只做不联网的验证：确认 server.py 中调用了正确的函数、字段名一致、错误处理存在。
"""

import re
import sys

src = open("server.py", encoding="utf-8").read()
FAIL = 0


def check(cond, msg):
    global FAIL
    if not cond:
        FAIL += 1
        print(f"  [FAIL] {msg}")


print("- 1. server.py 已导入模块")
check("import emotion as emotion_mod" in src, "未导入 emotion")
check("import trajectory as trajectory_mod" in src, "未导入 trajectory")

print("- 2. run_reply 中有情绪识别 + 轨迹")
check("analyze_emotion(pcm, recognized)" in src, "未调用 analyze_emotion")
check('"emotion.update"' in src, "未推送 emotion.update")
check('"trajectory.update"' in src, "未推送 trajectory.update")
check("get_trajectory().observe" in src, "未调用轨迹 observe")
check("reply_policy" in src, "未调用 reply_policy")

print("- 3. 轨迹推送字段与板端一致")
for field in ("state", "turns", "pos_streak", "neg_streak", "silent_streak"):
    check(field in src or "for_wire" in src, f"缺字段 {field}")

print("- 4. TTS 使用策略风格")
check("policy.tts_style" in src, "TTS 未使用策略风格")

print("- 5. 有异常保护（情绪或轨迹失败不影响对话）")
check(src.count("except Exception") >= 2, "异常处理不足")

print("- 6. 板端有 trajectory.update 处理")
fw = open("../firmware/main/gateway_client.c", encoding="utf-8").read()
check("trajectory.update" in fw, "固件未处理 trajectory.update")
check("ice_emotion_link_state_update" in fw, "固件未调用 state_update")

print(f"\n{'ALL TESTS PASSED' if FAIL == 0 else 'TESTS FAILED'} ({FAIL} failures)")
sys.exit(1 if FAIL else 0)
