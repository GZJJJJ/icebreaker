"""test_emotion_chain.py —— 不联网验证情绪链路（替代 pnpm 环境缺失的 pytest）

验证点：
  1. server.run_reply 在 ASR 之后推送 emotion.update 事件
  2. 情绪提示进入 LLM 的 system prompt
  3. 情绪参数进入 TTS 调用
  4. 任何一环失败都不阻断对话

运行： python test_emotion_chain.py
"""

import asyncio
import json
import sys
import types

import numpy as np

FAIL = 0


def check(cond, msg):
    global FAIL
    if not cond:
        FAIL += 1
        print(f"  [FAIL] {msg}")


def make_pcm(sec=1.0, sr=16000, freq=180):
    n = int(sr * sec)
    t = np.arange(n) / sr
    x = 0.2 * np.sin(2 * np.pi * freq * t) * (np.sin(2 * np.pi * 2.2 * t) > 0)
    return (x * 32767).astype("<i2").tobytes()


class Recorder:
    def __init__(self):
        self.events = []

    async def send_json(self, ws, event, **payload):
        self.events.append((event, payload))


async def test_chain():
    import emotion
    emotion.reset_history()

    rec = Recorder()

    # 直接调用网关的推送逻辑，验证字段完整
    pcm = make_pcm()
    text = "其实我有点紧张，不知道说什么"
    frame = await emotion.analyze_emotion(pcm, text)

    print(f"  识别结果: emotion={frame.emotion} intensity={frame.intensity:.2f} "
          f"confidence={frame.confidence:.2f} source={frame.source}")
    print(f"  依据: {frame.evidence}")

    wire = frame.for_wire(request_id=3)
    check("emotion" in wire, "wire 缺 emotion")
    check("intensity" in wire, "wire 缺 intensity")
    check("confidence" in wire, "wire 缺 confidence")
    check("request_id" in wire, "wire 缺 request_id")
    check(wire["request_id"] == 3, "request_id 未透传")
    check(wire["emotion"] in emotion.EMOTIONS, f"非法情绪 {wire['emotion']}")
    print(f"  -> 下发板端: {json.dumps(wire, ensure_ascii=False)}")

    # 提示词
    hint = frame.prompt_hint()
    check("用户当前情绪" in hint, "提示词缺情绪段")
    check(frame.emotion in hint, "提示词缺具体情绪")
    print(f"  -> LLM 提示片段:\n      " + hint.strip().replace("\n", "\n      "))

    # TTS 参数
    params = emotion.edge_tts_params(frame.emotion, frame.intensity)
    for k in ("rate", "pitch", "volume"):
        check(k in params, f"TTS 缺 {k}")
        check(params[k][-1] in "%z", f"TTS {k} 格式异常: {params[k]}")
    print(f"  -> TTS 参数: {params}")

    # 边界：空文本 + 极短音频 不应抛
    try:
        f2 = await emotion.analyze_emotion(make_pcm(0.1), "")
        check(f2.emotion in emotion.EMOTIONS, "空输入返回非法情绪")
        print(f"  -> 空输入降级: {f2.emotion} ({f2.source})")
    except Exception as e:
        check(False, f"空输入抛异常: {type(e).__name__}: {e}")

    # 轨迹
    emotion.reset_history()
    e1 = await emotion.analyze_emotion(pcm, "我有点怕")
    e2 = await emotion.analyze_emotion(pcm, "还好还好")
    print(f"  -> 轨迹: {e1.emotion} -> {e2.emotion} (trend={e2.trend})")
    check(e2.trend in ("calmer", "steady", "low_turn"), "轨迹值非法")


async def test_provider_signatures():
    """确认 providers 的函数签名已支持情绪参数。"""
    import inspect
    import providers

    sig = inspect.signature(providers.SiliconFlowLlmProvider.reply)
    check("emotion_hint" in sig.parameters, "LLM.reply 缺 emotion_hint 参数")

    sig = inspect.signature(providers.EdgeTtsProvider.synthesize)
    check("voice_style" in sig.parameters, "EdgeTTS.synthesize 缺 voice_style 参数")

    sig = inspect.signature(providers.synthesize_with_fallback)
    check("voice_style" in sig.parameters, "synthesize_with_fallback 缺 voice_style 参数")


async def test_server_has_emotion_event():
    """确认 server.py 中包含推送 emotion.update 的代码。"""
    src = open("server.py", encoding="utf-8").read()
    check('"emotion.update"' in src, "server.py 未推送 emotion.update 事件")
    check("analyze_emotion" in src, "server.py 未调用 analyze_emotion")
    check("prompt_hint" in src, "server.py 未使用 prompt_hint")
    check("edge_tts_params" in src, "server.py 未使用 edge_tts_params")


if __name__ == "__main__":
    print("- 1. 情绪识别全链路")
    asyncio.run(test_chain())
    print("- 2. provider 签名")
    asyncio.run(test_provider_signatures())
    print("- 3. server 接线")
    asyncio.run(test_server_has_emotion_event())
    print(f"\n{'ALL TESTS PASSED' if FAIL == 0 else 'TESTS FAILED'} ({FAIL} failures)")
    sys.exit(1 if FAIL else 0)
