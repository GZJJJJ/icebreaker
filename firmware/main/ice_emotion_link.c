/**
 * ice_emotion_link.c —— 情绪状态机与固件主流程的桥接实现
 *
 * 放在：firmware/main/ice_emotion_link.c
 *
 * 线程安全：Gateway 的 WebSocket 回调运行在 esp_websocket_client 的任务里，
 * 而 app_main 的按键/音频任务也会读状态，因此用一把互斥锁保护。
 * 读取接口返回的是快照（用户无需持有锁）。
 */

#include "ice_emotion_link.h"

#include <string.h>

#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"

static const char *TAG = "emotion";

static ice_mood_t s_mood;
static SemaphoreHandle_t s_lock;
static uint32_t s_cur_req_id;

static void lock(void)
{
    if (s_lock) {
        xSemaphoreTake(s_lock, portMAX_DELAY);
    }
}

static void unlock(void)
{
    if (s_lock) {
        xSemaphoreGive(s_lock);
    }
}

void ice_emotion_link_init(void)
{
    /* 用递归锁更安全：init 可能在非任务上下文被再次调用 */
    if (s_lock == NULL) {
        s_lock = xSemaphoreCreateMutex();
    }
    ice_emotion_init(&s_mood);
    s_cur_req_id = 0;
    ESP_LOGI(TAG, "emotion state machine ready");
}

bool ice_emotion_link_update(const char *emotion, float intensity,
                             float confidence, const char *trend,
                             uint32_t request_id)
{
    if (s_lock == NULL) {
        ice_emotion_link_init();
    }

    /* 未显式给轮次时，用当前轮次号；这能防止上一轮的迟到帧覆盖本轮 */
    uint32_t rid = request_id ? request_id : s_cur_req_id;

    bool ok = false;
    lock();
    ok = ice_emotion_apply(&s_mood, emotion, intensity, confidence, trend, rid);
    if (ok) {
        char buf[160];
        ice_emotion_dump(&s_mood, buf, sizeof(buf));
        ESP_LOGI(TAG, "accepted rid=%u %s", (unsigned)rid, buf);
    } else {
        ESP_LOGW(TAG, "dropped rid=%u (late or low-confidence)", (unsigned)rid);
    }
    unlock();
    return ok;
}

const ice_mood_t *ice_emotion_link_state(void)
{
    return &s_mood;
}

const char *ice_emotion_link_name(void)
{
    int idx = s_mood.current;
    if (idx < 0 || idx >= ICE_EMO_COUNT) {
        return ice_emotion_names[ICE_EMO_NEUTRAL];
    }
    return ice_emotion_names[idx];
}

bool ice_emotion_link_accept_proactive(void)
{
    return ice_emotion_accept_proactive(&s_mood);
}

uint32_t ice_emotion_link_silence_ms(uint32_t base_ms)
{
    return ice_emotion_silence_ms(&s_mood, base_ms);
}

void ice_emotion_link_begin_turn(uint32_t request_id)
{
    lock();
    s_cur_req_id = request_id;
    unlock();
}

/* ---- 社交状态（方向二/三）：由网关 trajectory.update 下发 ---- */
static char s_trajectory[16] = "cold_start";
static uint32_t s_silence_hint;

void ice_emotion_link_state_update(const char *state, uint32_t silence_ms)
{
    if (state != NULL && state[0] != '\0') {
        strncpy(s_trajectory, state, sizeof(s_trajectory) - 1);
        s_trajectory[sizeof(s_trajectory) - 1] = '\0';
    }
    s_silence_hint = silence_ms;
}

const char *ice_emotion_link_trajectory_name(void)
{
    return s_trajectory;
}

uint32_t ice_emotion_link_silence_hint(void)
{
    return s_silence_hint;
}
