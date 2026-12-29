/**
 * ice_emotion_link.h —— 情绪状态机与固件主流程的桥接
 *
 * 放在：firmware/main/ice_emotion_link.h
 *
 * 设计目标：对 app_main.c 与 gateway_client.c 只暴露 4 个函数，
 * 不破坏现有状态机，不影响原有 session.state / tts.* 流程。
 */
#pragma once

#include <stdbool.h>
#include <stdint.h>
#include <stddef.h>

#include "ice_emotion.h"

#ifdef __cplusplus
extern "C" {
#endif

/** 初始化（app_main 启动时调用一次） */
void ice_emotion_link_init(void);

/**
 * 处理一条网关推送的情绪事件。
 * 在 gateway_client.c 的 handle_json() 中，检测到 "event":"emotion.update" 时调用。
 *
 * @param emotion   "neutral"/"happy"/"anxious"/"sad"/"angry"/"confused"
 * @param intensity 0~1
 * @param confidence 0~1
 * @param trend     "steady"/"calmer"/"warmer"/"low_turn"，可为 NULL
 * @param request_id 轮次号，0 表示不校验
 * @return true = 已采纳
 */
bool ice_emotion_link_update(const char *emotion, float intensity,
                             float confidence, const char *trend,
                             uint32_t request_id);

/** 取当前情绪状态（只读） */
const ice_mood_t *ice_emotion_link_state(void);

/** 情绪对应的短标签，用于屏幕显示（如 "anxious"），未知返回 "neutral" */
const char *ice_emotion_link_name(void);

/** 是否允许主动找话题（供冷场轻提示判断） */
bool ice_emotion_link_accept_proactive(void);

/** 按情绪调整冷场阈值 */
uint32_t ice_emotion_link_silence_ms(uint32_t base_ms);

/** 开始新一轮时调用，记录轮次号用于丢弃迟到帧 */
void ice_emotion_link_begin_turn(uint32_t request_id);

/** 收到 gateway 的 trajectory.update：记录社交状态与建议沉默时长 */
void ice_emotion_link_state_update(const char *state, uint32_t silence_ms);

/** 当前社交状态（cold_start/warming/engaged/cooling/stalled），未知返回 "cold_start" */
const char *ice_emotion_link_trajectory_name(void);

/** 当前建议的回复后沉默（ms），0 表示未设置 */
uint32_t ice_emotion_link_silence_hint(void);

#ifdef __cplusplus
}
#endif
