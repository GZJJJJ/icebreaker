/**
 * ice_emotion.h —— 破冰小子 ESP32-S3 端情绪状态机（ESP-IDF 版）
 *
 * 适配自原 openvela 版本，改动仅：
 *   - 头文件路径与包含方式（-Iinclude 下直接 #include）
 *   - 不使用 GCC 扩展属性
 *
 * 依赖：仅 <stdint.h> <stdbool.h> <stddef.h>，无堆分配，结构体 < 256 字节。
 * 放在：firmware/main/ice_emotion.h
 */
#pragma once

#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

/* ---------- 枚举（与网关 emotion.py 的 EMOTIONS 顺序一致） ---------- */
enum {
    ICE_EMO_NEUTRAL = 0,
    ICE_EMO_HAPPY,
    ICE_EMO_ANXIOUS,
    ICE_EMO_SAD,
    ICE_EMO_ANGRY,
    ICE_EMO_CONFUSED,
    ICE_EMO_COUNT
};

enum {
    ICE_TREND_STEADY = 0,
    ICE_TREND_CALMER,
    ICE_TREND_WARMER,
    ICE_TREND_LOW_TURN,
    ICE_TREND_COUNT
};

enum {
    ICE_TONE_WARM = 0,
    ICE_TONE_BRIGHT,
    ICE_TONE_SOOTHE,
    ICE_TONE_SOFT,
    ICE_TONE_CALM,
    ICE_TONE_CLEAR,
    ICE_TONE_COUNT
};

enum {
    ICE_STRAT_OPEN = 0,
    ICE_STRAT_DEEPEN,
    ICE_STRAT_LOWER_BAR,
    ICE_STRAT_COMFORT,
    ICE_STRAT_REPHRASE,
    ICE_STRAT_COUNT
};

#define ICE_EMO_CONF_MIN   0.35f
#define ICE_EMO_WINDOW     6

extern const char *const ice_emotion_names[ICE_EMO_COUNT];
extern const char *const ice_trend_names[ICE_TREND_COUNT];
extern const char *const ice_tone_names[ICE_TONE_COUNT];
extern const char *const ice_strategy_names[ICE_STRAT_COUNT];

typedef struct {
    int      current;
    int      previous;
    int      trend;
    int      tone;
    int      strategy;

    float    smoothed_intensity;
    float    confidence;
    float    rate;
    float    pitch;
    int      pause_ms;

    uint8_t  history[ICE_EMO_WINDOW];
    uint8_t  hist_len;
    uint8_t  hist_head;

    uint32_t rounds;
    uint32_t consecutive_negative;
    uint32_t last_req_id;
    uint32_t dropped;
} ice_mood_t;

typedef struct {
    float       rate;
    float       pitch;
    int         volume;
    const char *instruction;
    const char *lead_tag;
} ice_tts_params_t;

void ice_emotion_init(ice_mood_t *m);

bool ice_emotion_apply(ice_mood_t *m,
                       const char *emotion,
                       float intensity,
                       float confidence,
                       const char *trend,
                       uint32_t request_id);

bool ice_emotion_accept_proactive(const ice_mood_t *m);
uint32_t ice_emotion_silence_ms(const ice_mood_t *m, uint32_t base_ms);
int ice_emotion_decorate(const ice_mood_t *m, char *text, size_t cap,
                         const char *prefix, const char *suffix);
int ice_emotion_tts_params(const ice_mood_t *m, ice_tts_params_t *out);

const char *ice_emotion_tag(int tone);
const char *ice_emotion_instruction(int tone);
const char *ice_emotion_fallback_line(int tone);
bool ice_emotion_is_negative(int e);

void ice_emotion_dump(const ice_mood_t *m, char *buf, size_t cap);
const char *ice_mood_str(int v, const char *const *names, int count);

#ifdef __cplusplus
}
#endif
