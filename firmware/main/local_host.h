#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define LOCAL_HOST_MAX_HISTORY_TURNS 6
#define LOCAL_HOST_MAX_HISTORY_MSGS (LOCAL_HOST_MAX_HISTORY_TURNS * 2)
#define LOCAL_HOST_MAX_AMBIENT 12
#define LOCAL_HOST_MAX_EARLIER 128
#define LOCAL_HOST_AMBIENT_CHARS 501
#define LOCAL_HOST_EARLIER_CHARS 256
#define LOCAL_HOST_MSG_CHARS 512
#define LOCAL_HOST_IDLE_MS (15LL * 60LL * 1000LL)
#define LOCAL_HOST_SCENE_MAX_AGE_MS (120LL * 1000LL)

typedef enum {
    LOCAL_ACTIVITY_NONE = 0,
    LOCAL_ACTIVITY_ACTIVE = 1,
    LOCAL_ACTIVITY_PAUSED = 2,
    LOCAL_ACTIVITY_ENDED = 3,
} local_activity_state_t;

typedef struct {
    char role[16];
    char content[LOCAL_HOST_MSG_CHARS];
} local_host_msg_t;

typedef struct {
    local_activity_state_t state;
    unsigned scene_idx;
    unsigned theme_idx;
    bool hints_enabled;
    bool vision_enabled;
    int visible_faces;
    int64_t observed_at_ms;
    char activity_id[33];
    int64_t last_input_ms;

    local_host_msg_t history[LOCAL_HOST_MAX_HISTORY_MSGS];
    size_t history_count;

    char ambient[LOCAL_HOST_MAX_AMBIENT][LOCAL_HOST_AMBIENT_CHARS];
    size_t ambient_count;

    char earlier[LOCAL_HOST_MAX_EARLIER][LOCAL_HOST_EARLIER_CHARS];
    size_t earlier_head;
    size_t earlier_count;
} local_host_t;

void local_host_init(local_host_t *host);
bool local_host_start(local_host_t *host, const char *scene, const char *theme,
                      bool hints_enabled, const char *activity_id, int64_t now_ms);
bool local_host_next_theme(local_host_t *host, int64_t now_ms);
bool local_host_pause(local_host_t *host, const char *new_activity_id, int64_t now_ms);
bool local_host_resume(local_host_t *host, const char *new_activity_id, int64_t now_ms);
void local_host_end(local_host_t *host);
bool local_host_set_hints(local_host_t *host, bool enabled);
bool local_host_set_vision(local_host_t *host, bool enabled);
void local_host_record_faces(local_host_t *host, int count, int64_t now_ms);
void local_host_expire_observation(local_host_t *host, int64_t now_ms);
bool local_host_vision_blocks_hint(const local_host_t *host, int64_t now_ms);
bool local_host_check_idle_timeout(local_host_t *host, int64_t now_ms);

const char *local_host_scene_name(const local_host_t *host);
const char *local_host_theme_name(const local_host_t *host);
const char *local_host_opener(const local_host_t *host);
const char *local_host_opener_for(const char *scene, const char *theme);
const char *local_host_fallback_hint(const local_host_t *host, unsigned index);

void local_host_remember_ambient(local_host_t *host, const char *text, int64_t now_ms);
void local_host_remember_turn(local_host_t *host, const char *user_text,
                              const char *assistant_text, int64_t now_ms);
size_t local_host_build_context(const local_host_t *host, const char *query,
                                char *out, size_t out_size);

bool local_host_addressed_request(const char *text, char *question_out, size_t question_size);

char *local_host_build_llm_request(const local_host_t *host, const char *model,
                                   const char *user_text, bool is_hint, uint32_t silence_ms);
char *local_host_build_tts_request(const char *model, const char *voice, const char *text);
char *local_host_build_bailian_tts_request(const char *model, const char *voice, const char *text);
bool local_host_parse_bailian_tts_url(const char *json, char *url_out, size_t url_size);
bool local_host_strip_wav_header(const uint8_t *wav, size_t wav_len, size_t *pcm_offset);
bool local_host_parse_asr_response(const char *json, char *out, size_t out_size);
bool local_host_parse_llm_response(const char *json, char *out, size_t out_size);
