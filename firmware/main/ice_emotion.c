/**
 * ice_emotion.c  ——  破冰之子 / ESP32-S3 端情绪状态机与回复策略
 *
 * 职责（对应方案文档 4.4 节）：
 *   1. 接收网关下发的 {"t":"emotion", ...}，维护「用户情绪轨迹」；
 *   2. 决定这一轮该用什么语气（tone）、该说什么（strategy），
 *      以及是否要放慢/提前收尾 —— 供 TTS 参数与兜底话术使用；
 *   3. 全部为纯 C，无动态内存、无浮点重依赖，可直接在 ESP-IDF 任务里运行，
 *      也能在宿主上用 gcc 编译做单元测试（见 test_ice_emotion.c）。
 *
 * 设计原则：板端只做"裁决"，不做识别。识别在云端，板端负责
 *   - 丢掉迟到的、置信度低的情绪结论（防止误判把语气带偏）
 *   - 对强度做平滑（防止一句话的抖动导致声音忽快忽慢）
 *   - 保护用户：连续负面情绪时主动降速、减少话量、不再主动找话题
 */

#include <string.h>
#include <stdio.h>
#include <stdint.h>
#include <stdbool.h>


/* 放在 firmware/main/ 下，与 CMakeLists 同目录 */
#include "ice_emotion.h"

/* ===================================================================== */
/* 内部工具                                                              */
/* ===================================================================== */

static inline float clampf(float v, float lo, float hi)
{
    return v < lo ? lo : (v > hi ? hi : v);
}

static int emotion_index(const char *name)
{
    if (!name) return ICE_EMO_NEUTRAL;
    for (int i = 0; i < ICE_EMO_COUNT; i++) {
        if (strcmp(name, ice_emotion_names[i]) == 0) return i;
    }
    return ICE_EMO_COUNT;            /* 未知标签 */
}

bool ice_emotion_is_negative(int e)
{
    return e == ICE_EMO_ANXIOUS || e == ICE_EMO_SAD || e == ICE_EMO_ANGRY;
}

void ice_emotion_init(ice_mood_t *m)
{
    memset(m, 0, sizeof(*m));
    m->smoothed_intensity = 0.3f;
    m->confidence = 0.0f;
    m->current = ICE_EMO_NEUTRAL;
    m->trend = ICE_TREND_STEADY;
    m->tone = ICE_TONE_WARM;
    m->strategy = ICE_STRAT_OPEN;
    m->rate = 0.98f;
    m->pitch = 1.00f;
    m->pause_ms = 120;
}

/** 平滑后的强度：0.6*新值 + 0.4*旧值，避免一句话就让声音变调 */
static void smooth_intensity(ice_mood_t *m, float intensity)
{
    if (m->rounds == 0) {
        m->smoothed_intensity = intensity;
    } else {
        m->smoothed_intensity = 0.6f * intensity + 0.4f * m->smoothed_intensity;
    }
}

/** 按平滑强度映射语速/音调/停顿：强度越高，越明显地"放慢/压低/多留白" */
static void map_style(ice_mood_t *m, int emo, float intensity, int tone)
{
    float k = clampf(intensity, 0.0f, 1.0f);
    /* 基准：中性语气 */
    float rate = 0.98f, pitch = 1.00f, pause = 120.0f;

    switch (emo) {
    case ICE_EMO_HAPPY:
        rate  = 1.02f + 0.05f * k;
        pitch = 1.00f + 0.03f * k;
        pause = 110.0f - 30.0f * k;
        break;
    case ICE_EMO_ANXIOUS:
    case ICE_EMO_SAD:
        rate  = 0.98f - 0.10f * k;
        pitch = 1.00f - 0.03f * k;
        pause = 120.0f + 120.0f * k;
        break;
    case ICE_EMO_ANGRY:
        rate  = 0.98f - 0.06f * k;
        pitch = 1.00f - 0.01f * k;
        pause = 120.0f + 80.0f * k;
        break;
    case ICE_EMO_CONFUSED:
        rate  = 0.98f - 0.05f * k;
        pitch = 1.00f;
        pause = 120.0f + 100.0f * k;
        break;
    default:
        break;
    }

    /* 连续负面 >2 轮：整体再稳一点，别急着推进 */
    if (m->consecutive_negative >= 2) {
        rate  -= 0.03f;
        pause += 60.0f;
    }
    /* 用户情绪在缓和：可以稍微恢复活力 */
    if (m->trend == ICE_TREND_CALMER) {
        rate  += 0.02f;
        pitch += 0.01f;
    }

    m->rate  = clampf(rate, 0.85f, 1.10f);
    m->pitch = clampf(pitch, 0.95f, 1.05f);
    m->pause_ms = (int)clampf(pause, 60.0f, 400.0f);
    m->tone = tone;
}

/* ===================================================================== */
/* 核心接口                                                              */
/* ===================================================================== */

bool ice_emotion_apply(ice_mood_t *m,
                       const char *emotion,
                       float intensity,
                       float confidence,
                       const char *trend,
                       uint32_t request_id)
{
    /* 1) 迟到/过期帧直接丢弃 —— 旧轮次的情绪不能影响新一轮 */
    if (request_id != 0 && request_id <= m->last_req_id) {
        m->dropped++;
        return false;
    }

    int emo = emotion_index(emotion);
    if (emo >= ICE_EMO_COUNT) {          /* 云端给了不认识的标签 */
        emo = ICE_EMO_NEUTRAL;
        confidence *= 0.5f;
    }

    /* 2) 置信度门限：低于 0.35 的判定不改变语气，只记日志 */
    if (confidence < ICE_EMO_CONF_MIN && m->rounds > 0) {
        m->last_req_id = request_id;
        m->confidence = confidence;
        m->dropped++;
        return false;
    }

    if (request_id != 0) m->last_req_id = request_id;

    /* 3) 轨迹判定：板端用统一规则自算，网关给的字符串只作解释性参考，
     *    防止两边口径漂移（例如网关把"由负转正"标成 calmer，板端却认为 steady） */
    int prev = m->current;
    int trend_code = ICE_TREND_STEADY;
    if (m->rounds > 0) {
        if (emo == prev) {
            if (m->smoothed_intensity > intensity + 0.08f)      trend_code = ICE_TREND_CALMER;
            else if (m->smoothed_intensity < intensity - 0.08f) trend_code = ICE_TREND_WARMER;
        } else if (ice_emotion_is_negative(prev) &&
                   (emo == ICE_EMO_NEUTRAL || emo == ICE_EMO_HAPPY)) {
            trend_code = ICE_TREND_CALMER;                       /* 由负转中性/正向 */
        } else if (ice_emotion_is_negative(emo) &&
                   (prev == ICE_EMO_NEUTRAL || prev == ICE_EMO_HAPPY)) {
            trend_code = ICE_TREND_LOW_TURN;                     /* 转阴，需要更温和 */
        }
    }
    (void)trend;   /* 保留参数以兼容协议，实际以板端判断为准 */
    m->trend = trend_code;
    m->previous = prev;
    m->current = emo;
    m->confidence = confidence;
    m->rounds++;

    if (ice_emotion_is_negative(emo)) m->consecutive_negative++;
    else                               m->consecutive_negative = 0;

    /* 4) 平滑强度 + 语气映射 */
    smooth_intensity(m, clampf(intensity, 0.0f, 1.0f));

    int tone;
    switch (emo) {
    case ICE_EMO_HAPPY:  tone = ICE_TONE_BRIGHT;  break;
    case ICE_EMO_ANXIOUS: tone = ICE_TONE_SOOTHE; break;
    case ICE_EMO_SAD:    tone = ICE_TONE_SOFT;    break;
    case ICE_EMO_ANGRY:  tone = ICE_TONE_CALM;    break;
    case ICE_EMO_CONFUSED: tone = ICE_TONE_CLEAR; break;
    default:             tone = ICE_TONE_WARM;    break;
    }
    map_style(m, emo, m->smoothed_intensity, tone);

    /* 5) 对话策略 */
    if (m->consecutive_negative >= 2)      m->strategy = ICE_STRAT_COMFORT;
    else if (emo == ICE_EMO_CONFUSED)      m->strategy = ICE_STRAT_REPHRASE;
    else if (emo == ICE_EMO_HAPPY)         m->strategy = ICE_STRAT_DEEPEN;
    else if (emo == ICE_EMO_ANXIOUS)       m->strategy = ICE_STRAT_LOWER_BAR;
    else if (m->trend == ICE_TREND_CALMER) m->strategy = ICE_STRAT_OPEN;
    else                                   m->strategy = ICE_STRAT_OPEN;

    return true;
}

bool ice_emotion_accept_proactive(const ice_mood_t *m)
{
    /* 连续两轮负面 -> 禁止主动找话题（宁可沉默，不添压） */
    if (m->consecutive_negative >= 2) return false;
    /* 用户刚表现出困惑/生气 -> 这一轮先别主动开口 */
    if (m->current == ICE_EMO_ANGRY && m->smoothed_intensity > 0.5f) return false;
    return true;
}

uint32_t ice_emotion_silence_ms(const ice_mood_t *m, uint32_t base_ms)
{
    /* 用户越低落/越紧张，留给对方的沉默就越长 */
    float k;
    switch (m->current) {
    case ICE_EMO_SAD:
    case ICE_EMO_ANXIOUS: k = 1.6f; break;
    case ICE_EMO_ANGRY:   k = 1.4f; break;
    case ICE_EMO_HAPPY:   k = 0.85f; break;
    default:              k = 1.0f;  break;
    }
    uint32_t out = (uint32_t)(base_ms * k);
    if (out < 5000) out = 5000;
    if (out > 45000) out = 45000;
    return out;
}

int ice_emotion_decorate(const ice_mood_t *m, char *text, size_t cap,
                         const char *prefix, const char *suffix)
{
    (void)m;                          /* 预留：将来可按情绪换口头语表 */
    if (!text || cap == 0) return -1;
    size_t len = strlen(text);
    size_t pl = prefix ? strlen(prefix) : 0;
    size_t sl = suffix ? strlen(suffix) : 0;
    if (len + pl + sl + 1 > cap) {
        /* 空间不够：退而求其次，只加"嗯，"这种 3 字节级别的前缀 */
        if (pl <= 9 && len + pl + 1 <= cap) {
            memmove(text + pl, text, len + 1);
            memcpy(text, prefix, pl);
            return 0;
        }
        return -1;
    }
    memmove(text + pl, text, len + 1);
    if (prefix) memcpy(text, prefix, pl);
    if (suffix) memcpy(text + pl + len, suffix, sl + 1);
    return 0;
}

int ice_emotion_tts_params(const ice_mood_t *m, ice_tts_params_t *out)
{
    if (!out) return -1;
    out->rate = m->rate;
    out->pitch = m->pitch;
    out->volume = (m->current == ICE_EMO_SAD || m->current == ICE_EMO_ANXIOUS)
                  ? 46 : 50;
    out->instruction = ice_emotion_instruction(m->tone);
    out->lead_tag = ice_emotion_tag(m->tone);
    return 0;
}

/* ---- 文案表：兜底话术与 TTS 标签 ---- */

const char *ice_emotion_tag(int tone)
{
    switch (tone) {
    case ICE_TONE_BRIGHT:  return "[excited]";
    case ICE_TONE_SOOTHE:  return "[empathetic]";
    case ICE_TONE_SOFT:    return "[empathetic]";
    case ICE_TONE_CALM:    return "[serious]";
    case ICE_TONE_CLEAR:   return "[curious]";
    default:               return "[curious]";
    }
}

const char *ice_emotion_instruction(int tone)
{
    switch (tone) {
    case ICE_TONE_BRIGHT:
        return "请用轻松愉快、带笑意的语气说，句尾自然上扬，节奏轻快。";
    case ICE_TONE_SOOTHE:
        return "请用放慢、平稳、让人安心的语气说，音量稍低，句尾平稳收住，句间多停顿。";
    case ICE_TONE_SOFT:
        return "请用轻柔、温暖、略低的语气说，语速慢，多留停顿，不要抬高音调。";
    case ICE_TONE_CALM:
        return "请用平静克制、不反驳的语气说，语速放慢，句尾下沉，音量适中。";
    case ICE_TONE_CLEAR:
        return "请用清楚耐心、放慢一点的语气说，重点词稍加重，句间停顿明显。";
    default:
        return "请用温和自然、像朋友聊天的语气说，语速中等偏慢，句尾略降。";
    }
}

const char *ice_emotion_fallback_line(int tone)
{
    switch (tone) {
    case ICE_TONE_BRIGHT:  return "看你这么开心，我也来劲了，再多说点嘛。";
    case ICE_TONE_SOOTHE:  return "其实第一次见面紧张特别正常，我们不聊学的东西，就随便扯扯，怎么样。";
    case ICE_TONE_SOFT:    return "嗯，那我先不催你说话，想聊了我都在。";
    case ICE_TONE_CALM:    return "好，我先少说两句，你想聊哪块都行。";
    case ICE_TONE_CLEAR:   return "我刚说得绕了，换个说法。";
    default:               return "嗯，那你平时最喜欢干点什么呀。";
    }
}

const char *ice_mood_str(int v, const char *const *names, int count)
{
    if (v < 0 || v >= count) return "?";
    return names[v];
}

const char *const ice_emotion_names[ICE_EMO_COUNT] = {
    "neutral", "happy", "anxious", "sad", "angry", "confused",
};
const char *const ice_trend_names[ICE_TREND_COUNT] = { "steady", "calmer", "warmer", "low_turn" };
const char *const ice_strategy_names[ICE_STRAT_COUNT] = {
    /* ICE_STRAT_OPEN */        "open",
    /* ICE_STRAT_DEEPEN */      "deepen",
    /* ICE_STRAT_LOWER_BAR */   "lower_bar",
    /* ICE_STRAT_COMFORT */     "comfort",
    /* ICE_STRAT_REPHRASE */    "rephrase",
};
const char *const ice_tone_names[ICE_TONE_COUNT] = {
    /* ICE_TONE_WARM */    "warm",
    /* ICE_TONE_BRIGHT */  "bright",
    /* ICE_TONE_SOOTHE */  "soothe",
    /* ICE_TONE_SOFT */    "soft",
    /* ICE_TONE_CALM */    "calm",
    /* ICE_TONE_CLEAR */   "clear",
};

/* ---- 调试：一行摘要，写进串口日志 ---- */
void ice_emotion_dump(const ice_mood_t *m, char *buf, size_t cap)
{
    if (!buf || cap == 0) return;
    snprintf(buf, cap,
             "emo=%s(int=%.2f,conf=%.2f,trend=%s,tone=%s,rate=%.2f,pitch=%.2f,neg_streak=%u)",
             ice_emotion_names[m->current], m->smoothed_intensity, m->confidence,
             ice_trend_names[m->trend], ice_mood_str(m->tone, ice_tone_names, ICE_TONE_COUNT),
             m->rate, m->pitch, (unsigned)m->consecutive_negative);
}
