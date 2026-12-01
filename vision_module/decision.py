# -*- coding: utf-8 -*-
"""
Step 5: 规则决策器 —— 场景状态 -> 产品下一步动作
核心设计:
  1. 打扰度分级: 沉默=0, 表情/动作=1, 抛话题=2
  2. 冷却时间: 抛过话题后一段时间内不再主动说话
  3. 沉默是最高频的正确答案
原型阶段输入是单张图片, 冷却时间用进程内时间戳模拟;
接时序模块后, 由"冷场持续秒数"替代单帧判断。
"""
import time

_last_speak_ts = 0.0        # 上次主动说话的时间戳(进程内)
COOLDOWN_SECONDS = 180      # 主动话题冷却: 3 分钟


def decide(scene):
    """输入 analyze_image 的返回值, 输出决策 dict。"""
    global _last_speak_ts
    persons = scene.get("persons", [])

    if not persons:
        return {"action": "idle", "disturbance": 0,
                "reason": "画面中没有人, 保持待机"}

    now = time.time()
    cooling = (now - _last_speak_ts) < COOLDOWN_SECONDS

    negative = [p for p in persons if p["emotion"] == "negative"]
    sad = [p for p in persons
           if p.get("emotion_detail") in ("sadness", "fear")]
    # 低参与口径与 pipeline.py 保持一致
    low = [p for p in persons
           if p["emotion"] in ("negative", "unknown")
           or (p["emotion"] == "neutral" and p["gaze"] == "away")]
    progress = scene.get("chat_progress", "ongoing_chat")

    # 规则0: 有人伤心 -> 现场温和介入(最高优先级, 即使氛围看起来正常也要管)
    # 产品定位: 公共场合的破冰引导者, 没有后台主人——
    # 介入方式 = 安抚表情/动作 + 现场抛一个轻量包容话题, 把伤心者自然带回对话
    if sad:
        _last_speak_ts = now
        return {
            "action": "raise_topic",
            "mode": "gentle",            # 温和模式: 轻声、不点名、不带压力
            "disturbance": 2,
            "reason": "检测到有人情绪低落(%s), 做出安抚动作并现场抛一个"
                      "轻松包容的话题, 引导大家把TA带进聊天(不当众点名)"
                      % ",".join(p.get("emotion_detail", "sadness") for p in sad),
            "target_ids": [p["id"] for p in sad],
            "topic_hint": "轻声接个话: 说到这个, 大家有没有遇到过特别治愈的小事?",
        }

    # 规则1: 疑似冷场 且 不在冷却期 -> 主动抛话题
    if progress == "possible_cold_scene" and not cooling:
        _last_speak_ts = now
        return {
            "action": "raise_topic",
            "disturbance": 2,
            "reason": "检测到疑似冷场(%d/%d人低参与), 主动抛一个轻话题"
                      % (len(low), len(persons)),
            "topic_hint": "聊点轻松的: 最近有什么好看的剧或者周末安排吗?",
        }

    # 规则2: 冷场但正在冷却 -> 沉默(避免话痨)
    if progress == "possible_cold_scene" and cooling:
        return {"action": "stay_silent", "disturbance": 0,
                "reason": "疑似冷场, 但刚抛过话题, 处于冷却期不打扰"}

    # 规则3: 有人情绪负面 -> 做表情/动作缓和, 不开口
    if negative:
        return {"action": "express_emotion", "disturbance": 1,
                "reason": "有人情绪偏低, 做个可爱动作把气氛带回来",
                "target_ids": [p["id"] for p in negative]}

    # 规则4: 氛围活跃 -> 沉默欣赏
    if progress == "active_chat":
        return {"action": "stay_silent", "disturbance": 0,
                "reason": "氛围活跃, 聊天进展良好, 不打扰"}

    # 默认: 安静陪伴
    return {"action": "stay_silent", "disturbance": 0,
            "reason": "聊天正常进行, 保持安静陪伴"}
