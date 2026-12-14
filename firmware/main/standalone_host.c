#include "standalone_host.h"

#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "audio_player.h"
#include "board.h"
#include "cloud_client.h"
#include "device_config.h"
#include "display_text.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_random.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "hint_state.h"
#include "local_host.h"
#include "local_vision.h"
#include "usb_diag.h"

static const char *TAG = "standalone";

#define MAX_K0_AUDIO_BYTES (16000u * 2u * 30u)
#define MAX_AMBIENT_BYTES (16000u * 2u * 8u)

typedef enum {
    TURN_JOB_NONE = 0,
    TURN_JOB_K0_AUDIO,
    TURN_JOB_OPENER,
    TURN_JOB_ADDRESSED,
    TURN_JOB_HINT,
} turn_job_type_t;

typedef struct {
    turn_job_type_t type;
    uint32_t gen;
    uint32_t hint_id;
    uint32_t silence_ms;
    unsigned speech_seq;
    char activity_id[33];
    char scene[16];
    char theme[16];
    char text[512];
    uint8_t *pcm;
    size_t pcm_len;
} turn_job_t;

typedef struct {
    uint8_t *pcm;
    size_t pcm_len;
    bool cut;
    char activity_id[33];
    unsigned speech_seq;
    int64_t received_ms;
    uint32_t gen;
} ambient_job_t;

static SemaphoreHandle_t s_gate;
static local_host_t *s_host;
static void (*s_callback)(gateway_event_t event);

static TaskHandle_t s_turn_task;
static TaskHandle_t s_ambient_task;
static TaskHandle_t s_vision_task;

static atomic_uint s_turn_gen;
static atomic_uint s_hint_gen;
static atomic_uint s_ambient_gen;
static atomic_bool s_turn_busy;
static atomic_bool s_upload_enabled;
static atomic_bool s_host_turn;
static atomic_bool s_capture_blocked;
static atomic_uint s_selected_scene;
static atomic_int s_scene_status;
static atomic_uint s_windows_sent;
static atomic_uint s_upload_failures;
static atomic_uint s_reply_started_ms;
static atomic_uint s_playback_wait_ms;

static hint_state_t s_hint;
static uint16_t s_topic[DISPLAY_TEXT_MAX + 1];
static unsigned s_speech_seq;
static unsigned s_history_turns;

static uint8_t *s_k0_buf;
static size_t s_k0_len;
static size_t s_k0_cap;

static turn_job_t s_pending_turn;
static ambient_job_t s_pending_ambient;

static const char *s_reply_stage = "idle";
static char s_last_error[40];
static uint32_t s_timings_ms[6];
static uint32_t s_bytes_queued;
static int s_last_peak;
static uint32_t s_play_failures;

typedef struct {
    uint8_t *jpeg;
    size_t len;
    char capture_id[33];
} vision_job_t;

static vision_job_t s_pending_vision;
static char s_scene_capture_id[33];
static char s_preview_capture_id[33];
static int64_t s_scene_requested_at_ms;
static int s_pre_obs_faces = -1;
static int s_pre_obs_scene = -1;
static int64_t s_pre_obs_at_ms;
static atomic_uint s_vision_runs;
static atomic_uint s_vision_errors;
static atomic_int s_vision_last_faces = -1;
static atomic_uint s_vision_decode_ms;
static atomic_uint s_vision_detect_ms;
static char s_vision_last_error[32];
static char s_scene_feedback_buf[48];
static SemaphoreHandle_t s_preview_done;
static bool s_preview_busy;
static uint8_t *s_preview_jpeg;
static size_t s_preview_len;
static local_vision_result_t s_preview_result;

static const char *const SCENES[] = {"social", "pair", "meeting", "date"};
static const char *const THEMES[] = {"travel", "film", "reading", "general"};

static int64_t now_ms(void)
{
    return esp_timer_get_time() / 1000;
}

static void notify(gateway_event_t event)
{
    if (s_callback != NULL) {
        s_callback(event);
    }
}

static uint8_t *alloc_psram(size_t size)
{
    uint8_t *p = heap_caps_malloc(size, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (p == NULL) {
        p = malloc(size);
    }
    return p;
}

static uint8_t *realloc_psram(uint8_t *ptr, size_t size)
{
    uint8_t *p = heap_caps_realloc(ptr, size, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (p == NULL) {
        p = realloc(ptr, size);
    }
    return p;
}

static void gen_hex_id(char out[33])
{
    for (int i = 0; i < 4; ++i) {
        snprintf(out + i * 8, 9, "%08x", (unsigned)esp_random());
    }
}

static void free_turn_job(turn_job_t *job)
{
    if (job != NULL) {
        free(job->pcm);
        memset(job, 0, sizeof(*job));
    }
}

static void free_ambient_job(ambient_job_t *job)
{
    if (job != NULL) {
        free(job->pcm);
        memset(job, 0, sizeof(*job));
    }
}

static void clear_preview_locked(void)
{
    free(s_preview_jpeg);
    s_preview_jpeg = NULL;
    s_preview_len = 0;
    memset(&s_preview_result, 0, sizeof(s_preview_result));
}

static void cancel_scene_locked(void)
{
    if (s_scene_capture_id[0] != '\0' || s_preview_capture_id[0] != '\0') {
        s_scene_capture_id[0] = '\0';
        s_preview_capture_id[0] = '\0';
        usb_diag_cancel_capture();
        if (s_preview_done != NULL) {
            xSemaphoreGive(s_preview_done);
        }
    }
    if (s_pending_vision.jpeg != NULL) {
        free(s_pending_vision.jpeg);
    }
    memset(&s_pending_vision, 0, sizeof(s_pending_vision));
    if (s_scene_status == 1) {
        s_scene_status = 0;
    }
}

static void set_error_token(const char *code)
{
    strlcpy(s_last_error, code ? code : "cloud_error", sizeof(s_last_error));
    s_reply_stage = "error";
}

static int compute_peak(const uint8_t *pcm, size_t len)
{
    const int16_t *samples = (const int16_t *)pcm;
    const size_t count = len / sizeof(int16_t);
    int peak = 0;
    for (size_t i = 0; i < count; ++i) {
        const int v = samples[i] < 0 ? -samples[i] : samples[i];
        if (v > peak) {
            peak = v;
        }
    }
    return peak;
}

static void submit_pcm_if_current(uint8_t *pcm, size_t len, uint32_t gen)
{
    if (pcm == NULL || len == 0) {
        free(pcm);
        return;
    }
    if (atomic_load(&s_turn_gen) != gen) {
        free(pcm);
        return;
    }
    const int peak = compute_peak(pcm, len);
    xSemaphoreTake(s_gate, portMAX_DELAY);
    if (atomic_load(&s_turn_gen) != gen) {
        xSemaphoreGive(s_gate);
        free(pcm);
        return;
    }
    s_bytes_queued += (uint32_t)len;
    s_last_peak = peak;
    s_reply_stage = "ready";
    xSemaphoreGive(s_gate);

    // audio_player_submit takes ownership only on ESP_OK.
    if (audio_player_submit(pcm, len) != ESP_OK) {
        free(pcm);
        xSemaphoreTake(s_gate, portMAX_DELAY);
        s_play_failures++;
        set_error_token("play_failed");
        xSemaphoreGive(s_gate);
        notify(GATEWAY_FAILED);
    }
}

static void handle_turn_failure(uint32_t gen, const char *err_code)
{
    if (atomic_load(&s_turn_gen) != gen) {
        return;
    }
    xSemaphoreTake(s_gate, portMAX_DELAY);
    s_host_turn = false;
    set_error_token(err_code);
    const bool active = s_host != NULL && s_host->state == LOCAL_ACTIVITY_ACTIVE;
    xSemaphoreGive(s_gate);

    notify(GATEWAY_FAILED);
    if (active) {
        // Show error briefly on LCD then return to resting hosting state.
        vTaskDelay(pdMS_TO_TICKS(1500));
        if (atomic_load(&s_turn_gen) == gen) {
            notify(GATEWAY_IDLE);
        }
    }
}

__attribute__((noinline)) static void run_opener_job(const turn_job_t *job)
{
    size_t pcm_len = 0;
    uint8_t *pcm = cloud_opener_cache_load(job->scene, job->theme, &pcm_len);
    if (pcm != NULL) {
        ESP_LOGI(TAG, "opener cache hit: %s/%s (%u bytes)", job->scene, job->theme, (unsigned)pcm_len);
        submit_pcm_if_current(pcm, pcm_len, job->gen);
        return;
    }

    device_config_t *cfg = (device_config_t *)alloc_psram(sizeof(*cfg));
    if (cfg == NULL) {
        handle_turn_failure(job->gen, "no_mem");
        return;
    }
    device_config_copy(cfg);
    if (cfg->api_key[0] == '\0') {
        free(cfg);
        ESP_LOGW(TAG, "opener cache miss and api_key empty; text-only opener");
        xSemaphoreTake(s_gate, portMAX_DELAY);
        s_host_turn = false;
        xSemaphoreGive(s_gate);
        notify(GATEWAY_IDLE);
        return;
    }

    const cloud_cancel_t cancel = {.gen = &s_turn_gen, .expected = job->gen};
    uint32_t tts_ms = 0;
    xSemaphoreTake(s_gate, portMAX_DELAY);
    s_reply_stage = "tts";
    xSemaphoreGive(s_gate);

    esp_err_t err = cloud_client_tts(cfg, job->text, &pcm, &pcm_len, &tts_ms, &cancel);
    free(cfg);
    if (err == ESP_OK && pcm != NULL) {
        uint8_t *cache_copy = alloc_psram(pcm_len);
        if (cache_copy != NULL) {
            memcpy(cache_copy, pcm, pcm_len);
        }
        xSemaphoreTake(s_gate, portMAX_DELAY);
        s_timings_ms[3] = tts_ms;
        s_timings_ms[5] = tts_ms;
        xSemaphoreGive(s_gate);
        submit_pcm_if_current(pcm, pcm_len, job->gen);
        if (cache_copy != NULL) {
            if (atomic_load(&s_turn_gen) == job->gen) {
                cloud_opener_cache_save(job->scene, job->theme, cache_copy, pcm_len);
            }
            free(cache_copy);
        }
    } else if (atomic_load(&s_turn_gen) == job->gen) {
        ESP_LOGW(TAG, "opener TTS failed (%s); keeping text card", esp_err_to_name(err));
        xSemaphoreTake(s_gate, portMAX_DELAY);
        s_host_turn = false;
        set_error_token("tts_failed");
        xSemaphoreGive(s_gate);
        notify(GATEWAY_IDLE);
    }
}

typedef struct {
    device_config_t cfg;
    char query[512];
    char reply[512];
} voice_turn_ws_t;

__attribute__((noinline)) static void run_voice_turn_job(const turn_job_t *job)
{
    const int64_t turn_start = now_ms();
    voice_turn_ws_t *ws = (voice_turn_ws_t *)alloc_psram(sizeof(*ws));
    if (ws == NULL) {
        handle_turn_failure(job->gen, "no_mem");
        return;
    }
    memset(ws, 0, sizeof(*ws));
    device_config_copy(&ws->cfg);
    if (ws->cfg.api_key[0] == '\0') {
        free(ws);
        handle_turn_failure(job->gen, "missing_api_key");
        return;
    }

    const cloud_cancel_t cancel = {.gen = &s_turn_gen, .expected = job->gen};
    uint32_t asr_ms = 0, llm_ms = 0, tts_ms = 0;

    if (job->type == TURN_JOB_K0_AUDIO) {
        xSemaphoreTake(s_gate, portMAX_DELAY);
        s_reply_stage = "asr";
        xSemaphoreGive(s_gate);
        esp_err_t err = cloud_client_asr(&ws->cfg, job->pcm, job->pcm_len, ws->query, sizeof(ws->query), &asr_ms, &cancel);
        if (atomic_load(&s_turn_gen) != job->gen) { free(ws); return; }
        if (err != ESP_OK) {
            free(ws);
            handle_turn_failure(job->gen, err == ESP_ERR_TIMEOUT ? "reply_timeout" : "asr_failed");
            return;
        }
        if (ws->query[0] == '\0') {
            free(ws);
            handle_turn_failure(job->gen, "no_speech");
            return;
        }
        ESP_LOGI(TAG, "ASR text (%u bytes) in %u ms", (unsigned)strlen(ws->query), (unsigned)asr_ms);
    } else {
        strlcpy(ws->query, job->text, sizeof(ws->query));
    }

    xSemaphoreTake(s_gate, portMAX_DELAY);
    if (atomic_load(&s_turn_gen) != job->gen) {
        xSemaphoreGive(s_gate);
        free(ws);
        return;
    }
    s_reply_stage = "llm";
    char *llm_req = local_host_build_llm_request(s_host, ws->cfg.llm_model, ws->query, false, 0);
    xSemaphoreGive(s_gate);
    if (llm_req == NULL) {
        free(ws);
        handle_turn_failure(job->gen, "llm_failed");
        return;
    }

    esp_err_t err = cloud_client_llm(&ws->cfg, llm_req, ws->reply, sizeof(ws->reply), &llm_ms, &cancel);
    free(llm_req);
    if (atomic_load(&s_turn_gen) != job->gen) { free(ws); return; }
    if (err != ESP_OK || ws->reply[0] == '\0') {
        free(ws);
        handle_turn_failure(job->gen, err == ESP_ERR_TIMEOUT ? "reply_timeout" : "llm_failed");
        return;
    }

    xSemaphoreTake(s_gate, portMAX_DELAY);
    if (atomic_load(&s_turn_gen) != job->gen) {
        xSemaphoreGive(s_gate);
        free(ws);
        return;
    }
    s_reply_stage = "tts";
    xSemaphoreGive(s_gate);

    uint8_t *pcm = NULL;
    size_t pcm_len = 0;
    err = cloud_client_tts(&ws->cfg, ws->reply, &pcm, &pcm_len, &tts_ms, &cancel);
    if (atomic_load(&s_turn_gen) != job->gen) {
        free(pcm);
        free(ws);
        return;
    }
    if (err != ESP_OK || pcm == NULL) {
        free(pcm);
        free(ws);
        handle_turn_failure(job->gen, err == ESP_ERR_TIMEOUT ? "reply_timeout" : "tts_failed");
        return;
    }

    xSemaphoreTake(s_gate, portMAX_DELAY);
    if (atomic_load(&s_turn_gen) != job->gen) {
        xSemaphoreGive(s_gate);
        free(pcm);
        free(ws);
        return;
    }
    if (s_host != NULL && s_host->state == LOCAL_ACTIVITY_ACTIVE) {
        local_host_remember_turn(s_host, ws->query, ws->reply, now_ms());
        s_history_turns = (unsigned)(s_host->history_count / 2u);
    }
    free(ws);
    s_timings_ms[0] = asr_ms;
    s_timings_ms[1] = llm_ms;
    s_timings_ms[2] = llm_ms;
    s_timings_ms[3] = tts_ms;
    s_timings_ms[4] = 0;
    s_timings_ms[5] = (uint32_t)(now_ms() - turn_start);
    s_host_turn = false;
    xSemaphoreGive(s_gate);

    submit_pcm_if_current(pcm, pcm_len, job->gen);
}

typedef struct {
    device_config_t cfg;
    char suggestion[256];
} hint_ws_t;

__attribute__((noinline)) static void run_hint_job(const turn_job_t *job)
{
    hint_ws_t *ws = (hint_ws_t *)alloc_psram(sizeof(*ws));
    if (ws == NULL) {
        return;
    }
    memset(ws, 0, sizeof(*ws));
    device_config_copy(&ws->cfg);

    bool got_cloud = false;
    if (ws->cfg.api_key[0] != '\0') {
        xSemaphoreTake(s_gate, portMAX_DELAY);
        local_host_expire_observation(s_host, now_ms());
        char *req = local_host_build_llm_request(s_host, ws->cfg.llm_model, "", true, job->silence_ms);
        xSemaphoreGive(s_gate);
        if (req != NULL) {
            uint32_t llm_ms = 0;
            const cloud_cancel_t cancel = {.gen = &s_hint_gen, .expected = job->gen};
            if (cloud_client_llm(&ws->cfg, req, ws->suggestion, sizeof(ws->suggestion), &llm_ms, &cancel) == ESP_OK &&
                ws->suggestion[0] != '\0') {
                got_cloud = true;
            }
            free(req);
        }
    }

    xSemaphoreTake(s_gate, portMAX_DELAY);
    if (atomic_load(&s_hint_gen) != job->gen || s_host == NULL ||
        s_host->state != LOCAL_ACTIVITY_ACTIVE || !s_host->hints_enabled) {
        xSemaphoreGive(s_gate);
        free(ws);
        return;
    }
    if (!got_cloud) {
        strlcpy(ws->suggestion, local_host_fallback_hint(s_host, job->hint_id), sizeof(ws->suggestion));
    }
    const bool accepted = hint_state_accept(&s_hint, job->hint_id, ws->suggestion);
    if (accepted) {
        s_reply_stage = "hint_ready";
    }
    xSemaphoreGive(s_gate);
    free(ws);

    if (accepted) {
        notify(GATEWAY_DISPLAY_CHANGED);
    }
}

static void standalone_turn_task(void *arg)
{
    (void)arg;
    cloud_storage_init();
    turn_job_t *job = (turn_job_t *)alloc_psram(sizeof(*job));
    if (job == NULL) {
        ESP_LOGE(TAG, "turn task OOM");
        vTaskDelete(NULL);
        return;
    }
    while (true) {
        ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(30000));

        // Check 15-minute idle expiration periodically.
        bool expired = false;
        xSemaphoreTake(s_gate, portMAX_DELAY);
        if (s_host != NULL && local_host_check_idle_timeout(s_host, now_ms())) {
            hint_state_clear(&s_hint);
            memset(s_topic, 0, sizeof(s_topic));
            s_history_turns = 0;
            expired = true;
        }
        *job = s_pending_turn;
        memset(&s_pending_turn, 0, sizeof(s_pending_turn));
        xSemaphoreGive(s_gate);

        if (expired) {
            atomic_fetch_add(&s_turn_gen, 1);
            atomic_fetch_add(&s_hint_gen, 1);
            atomic_fetch_add(&s_ambient_gen, 1);
            audio_player_stop();
            notify(GATEWAY_INTERRUPTED);
            notify(GATEWAY_ACTIVITY_CHANGED);
        }

        if (job->type == TURN_JOB_NONE) {
            continue;
        }
        s_turn_busy = true;
        switch (job->type) {
        case TURN_JOB_OPENER:
            run_opener_job(job);
            break;
        case TURN_JOB_K0_AUDIO:
        case TURN_JOB_ADDRESSED:
            run_voice_turn_job(job);
            break;
        case TURN_JOB_HINT:
            run_hint_job(job);
            break;
        default:
            break;
        }
        s_turn_busy = false;
        free_turn_job(job);
    }
}

typedef struct {
    device_config_t cfg;
    char text[512];
    char question[512];
    ambient_job_t job;
} ambient_ws_t;

static void standalone_ambient_task(void *arg)
{
    (void)arg;
    ambient_ws_t *ws = (ambient_ws_t *)alloc_psram(sizeof(*ws));
    if (ws == NULL) {
        ESP_LOGE(TAG, "ambient task OOM");
        vTaskDelete(NULL);
        return;
    }
    memset(ws, 0, sizeof(*ws));

    while (true) {
        ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
        while (true) {
            xSemaphoreTake(s_gate, portMAX_DELAY);
            ws->job = s_pending_ambient;
            memset(&s_pending_ambient, 0, sizeof(s_pending_ambient));
            xSemaphoreGive(s_gate);

            if (ws->job.pcm == NULL) {
                break;
            }

            // Serialize TLS: wait briefly if a foreground turn is active so internal RAM stays safe.
            int waited_ms = 0;
            while (s_turn_busy && waited_ms < 4000 && atomic_load(&s_ambient_gen) == ws->job.gen) {
                vTaskDelay(pdMS_TO_TICKS(100));
                waited_ms += 100;
            }
            if (s_turn_busy || atomic_load(&s_ambient_gen) != ws->job.gen ||
                now_ms() - ws->job.received_ms > 8000) {
                free_ambient_job(&ws->job);
                continue;
            }

            device_config_copy(&ws->cfg);
            if (ws->cfg.api_key[0] == '\0') {
                free_ambient_job(&ws->job);
                continue;
            }

            uint32_t asr_ms = 0;
            const cloud_cancel_t cancel = {.gen = &s_ambient_gen, .expected = ws->job.gen};
            esp_err_t err = cloud_client_asr(&ws->cfg, ws->job.pcm, ws->job.pcm_len,
                                             ws->text, sizeof(ws->text), &asr_ms, &cancel);
            if (err != ESP_OK) {
                if (atomic_load(&s_ambient_gen) == ws->job.gen) {
                    s_upload_failures++;
                }
                free_ambient_job(&ws->job);
                continue;
            }

            bool active_match = false;
            xSemaphoreTake(s_gate, portMAX_DELAY);
            if (s_host != NULL && s_host->state == LOCAL_ACTIVITY_ACTIVE &&
                strcmp(s_host->activity_id, ws->job.activity_id) == 0 && !s_capture_blocked) {
                active_match = true;
                if (ws->text[0] != '\0') {
                    local_host_remember_ambient(s_host, ws->text, now_ms());
                }
                s_windows_sent++;
            }
            xSemaphoreGive(s_gate);

            if (active_match && !ws->job.cut && now_ms() - ws->job.received_ms <= 8000 &&
                local_host_addressed_request(ws->text, ws->question, sizeof(ws->question))) {
                // Grace period matching REPLY_GRACE_SECONDS (700 ms).
                bool yield = false;
                for (int elapsed = 0; elapsed < 700; elapsed += 100) {
                    vTaskDelay(pdMS_TO_TICKS(100));
                    xSemaphoreTake(s_gate, portMAX_DELAY);
                    const bool still_ok = (atomic_load(&s_ambient_gen) == ws->job.gen) &&
                                          (s_pending_ambient.pcm == NULL) &&
                                          (s_speech_seq == ws->job.speech_seq) &&
                                          (s_host != NULL && s_host->state == LOCAL_ACTIVITY_ACTIVE &&
                                           strcmp(s_host->activity_id, ws->job.activity_id) == 0) &&
                                          !s_capture_blocked && !s_turn_busy && !audio_player_busy();
                    xSemaphoreGive(s_gate);
                    if (!still_ok) {
                        yield = true;
                        break;
                    }
                }
                if (!yield) {
                    const uint32_t new_gen = atomic_fetch_add(&s_turn_gen, 1) + 1u;
                    atomic_fetch_add(&s_hint_gen, 1);
                    xSemaphoreTake(s_gate, portMAX_DELAY);
                    hint_state_clear(&s_hint);
                    memset(s_timings_ms, 0, sizeof(s_timings_ms));
                    s_last_error[0] = '\0';
                    s_reply_started_ms = (unsigned)now_ms();
                    s_playback_wait_ms = 0;
                    s_host_turn = true;
                    free_turn_job(&s_pending_turn);
                    s_pending_turn.type = TURN_JOB_ADDRESSED;
                    s_pending_turn.gen = new_gen;
                    s_pending_turn.speech_seq = ws->job.speech_seq;
                    strlcpy(s_pending_turn.activity_id, ws->job.activity_id, sizeof(s_pending_turn.activity_id));
                    strlcpy(s_pending_turn.text, ws->question, sizeof(s_pending_turn.text));
                    xSemaphoreGive(s_gate);

                    notify(GATEWAY_THINKING);
                    if (s_turn_task != NULL) {
                        xTaskNotifyGive(s_turn_task);
                    }
                }
            }
            free_ambient_job(&ws->job);
        }
    }
}

static void standalone_vision_task(void *arg)
{
    (void)arg;
    // Delay warm-up slightly so boot LCD/Wi-Fi/codec init finishes smoothly first.
    vTaskDelay(pdMS_TO_TICKS(2000));
    if (local_vision_init() != ESP_OK) {
        ESP_LOGW(TAG, "local vision init failed; will retry on capture");
    }

    while (true) {
        ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
        while (true) {
            xSemaphoreTake(s_gate, portMAX_DELAY);
            vision_job_t job = s_pending_vision;
            memset(&s_pending_vision, 0, sizeof(s_pending_vision));
            xSemaphoreGive(s_gate);

            if (job.jpeg == NULL) {
                break;
            }

            local_vision_result_t res = {0};
            const esp_err_t err = local_vision_count_faces(job.jpeg, job.len, &res);

            bool display_dirty = false;
            bool notify_preview = false;
            bool free_jpeg = true;
            xSemaphoreTake(s_gate, portMAX_DELAY);
            const bool is_scene = s_scene_capture_id[0] != '\0' && strcmp(job.capture_id, s_scene_capture_id) == 0;
            const bool is_preview = s_preview_capture_id[0] != '\0' && strcmp(job.capture_id, s_preview_capture_id) == 0;
            if (is_scene || is_preview) {
                if (is_scene) {
                    s_scene_capture_id[0] = '\0';
                }
                if (is_preview) {
                    s_preview_capture_id[0] = '\0';
                    notify_preview = true;
                }
                const bool active = s_host != NULL && s_host->state == LOCAL_ACTIVITY_ACTIVE;
                const bool paused = s_host != NULL && s_host->state == LOCAL_ACTIVITY_PAUSED;
                if (err != ESP_OK) {
                    atomic_fetch_add(&s_vision_errors, 1);
                    strlcpy(s_vision_last_error,
                            err == ESP_ERR_INVALID_RESPONSE ? "jpeg_decode_failed" : "vision_failed",
                            sizeof(s_vision_last_error));
                    if (is_preview) {
                        clear_preview_locked();
                    }
                    if (!active && !paused) {
                        s_scene_status = 3;
                    }
                    display_dirty = true;
                } else {
                    atomic_fetch_add(&s_vision_runs, 1);
                    atomic_store(&s_vision_last_faces, res.face_count);
                    atomic_store(&s_vision_decode_ms, res.decode_ms);
                    atomic_store(&s_vision_detect_ms, res.detect_ms);
                    s_vision_last_error[0] = '\0';
                    if (is_preview) {
                        clear_preview_locked();
                        s_preview_jpeg = job.jpeg;
                        s_preview_len = job.len;
                        s_preview_result = res;
                        free_jpeg = false;
                    }
                    if (active) {
                        if (s_host->vision_enabled && !s_capture_blocked) {
                            local_host_record_faces(s_host, res.face_count, now_ms());
                        }
                        s_scene_status = 0;
                        display_dirty = true;
                    } else if (!paused) {
                        if (res.face_count >= 2) {
                            s_selected_scene = (res.face_count == 2) ? 1u : 0u;
                            s_scene_status = 2;
                            s_pre_obs_faces = res.face_count;
                            s_pre_obs_scene = (int)atomic_load(&s_selected_scene);
                            s_pre_obs_at_ms = now_ms();
                        } else {
                            if (s_scene_status == 2) {
                                s_selected_scene = 0;
                            }
                            s_pre_obs_faces = -1;
                            s_pre_obs_scene = -1;
                            s_pre_obs_at_ms = 0;
                            s_scene_status = 3;
                        }
                        display_dirty = true;
                    }
                }
            }
            xSemaphoreGive(s_gate);

            if (free_jpeg) {
                free(job.jpeg);
            }
            job.jpeg = NULL;
            if (notify_preview && s_preview_done != NULL) {
                xSemaphoreGive(s_preview_done);
            }
            if (display_dirty) {
                notify(GATEWAY_DISPLAY_CHANGED);
            }
        }
    }
}

esp_err_t standalone_host_start(void (*callback)(gateway_event_t event))
{
    s_callback = callback;
    if (s_gate == NULL) {
        s_gate = xSemaphoreCreateMutex();
        if (s_gate == NULL) {
            return ESP_ERR_NO_MEM;
        }
    }
    if (s_preview_done == NULL) {
        s_preview_done = xSemaphoreCreateBinary();
        if (s_preview_done == NULL) {
            return ESP_ERR_NO_MEM;
        }
    }
    if (s_host == NULL) {
        s_host = (local_host_t *)alloc_psram(sizeof(*s_host));
        if (s_host == NULL) {
            return ESP_ERR_NO_MEM;
        }
        local_host_init(s_host);
    }

    if (s_turn_task == NULL) {
        if (xTaskCreate(standalone_turn_task, "sa_turn", 12288, NULL, 6, &s_turn_task) != pdPASS) {
            return ESP_ERR_NO_MEM;
        }
    }
    if (s_ambient_task == NULL) {
        if (xTaskCreate(standalone_ambient_task, "sa_ambient", 12288, NULL, 5, &s_ambient_task) != pdPASS) {
            return ESP_ERR_NO_MEM;
        }
    }
    if (s_vision_task == NULL) {
        if (xTaskCreate(standalone_vision_task, "sa_vision", 16384, NULL, 4, &s_vision_task) != pdPASS) {
            return ESP_ERR_NO_MEM;
        }
    }
    ESP_LOGI(TAG, "standalone host ready");
    return ESP_OK;
}

void standalone_host_cancel(void)
{
    atomic_fetch_add(&s_turn_gen, 1);
    atomic_fetch_add(&s_hint_gen, 1);
    atomic_fetch_add(&s_ambient_gen, 1);
    s_upload_enabled = false;
    s_host_turn = false;
    s_reply_started_ms = 0;
    if (s_gate != NULL) {
        xSemaphoreTake(s_gate, portMAX_DELAY);
        free_turn_job(&s_pending_turn);
        free_ambient_job(&s_pending_ambient);
        free(s_k0_buf);
        s_k0_buf = NULL;
        s_k0_len = 0;
        s_k0_cap = 0;
        s_speech_seq++;
        hint_state_clear(&s_hint);
        s_reply_stage = "interrupted";
        xSemaphoreGive(s_gate);
    }
    audio_player_stop();
}

void standalone_host_playback_started(void)
{
    const unsigned started = atomic_exchange(&s_reply_started_ms, 0);
    s_playback_wait_ms = started == 0 ? 0 : (unsigned)now_ms() - started;
}

esp_err_t standalone_host_begin_turn(void)
{
    if (audio_player_busy() || s_capture_blocked) {
        return ESP_ERR_INVALID_STATE;
    }
    xSemaphoreTake(s_gate, portMAX_DELAY);
    if (s_host != NULL &&
        (s_host->state == LOCAL_ACTIVITY_PAUSED || s_host->state == LOCAL_ACTIVITY_ENDED)) {
        xSemaphoreGive(s_gate);
        return ESP_ERR_INVALID_STATE;
    }
    cancel_scene_locked();
    free_turn_job(&s_pending_turn);
    free_ambient_job(&s_pending_ambient);
    s_k0_len = 0;
    s_host_turn = false;
    s_upload_enabled = true;
    memset(s_timings_ms, 0, sizeof(s_timings_ms));
    s_last_error[0] = '\0';
    s_playback_wait_ms = 0;
    s_reply_started_ms = 0;
    s_reply_stage = "listening";
    hint_state_clear(&s_hint);
    xSemaphoreGive(s_gate);

    atomic_fetch_add(&s_turn_gen, 1);
    atomic_fetch_add(&s_hint_gen, 1);
    atomic_fetch_add(&s_ambient_gen, 1);
    return ESP_OK;
}

esp_err_t standalone_host_send_audio(const void *data, size_t length)
{
    if (!s_upload_enabled || data == NULL || length == 0) {
        return ESP_ERR_INVALID_STATE;
    }
    xSemaphoreTake(s_gate, portMAX_DELAY);
    if (!s_upload_enabled) {
        xSemaphoreGive(s_gate);
        return ESP_ERR_INVALID_STATE;
    }
    if (s_k0_len + length > MAX_K0_AUDIO_BYTES) {
        xSemaphoreGive(s_gate);
        return ESP_ERR_INVALID_SIZE;
    }
    if (s_k0_len + length > s_k0_cap) {
        size_t next_cap = s_k0_cap ? s_k0_cap : 64 * 1024;
        while (next_cap < s_k0_len + length) {
            next_cap *= 2;
        }
        if (next_cap > MAX_K0_AUDIO_BYTES) {
            next_cap = MAX_K0_AUDIO_BYTES;
        }
        uint8_t *next = realloc_psram(s_k0_buf, next_cap);
        if (next == NULL) {
            xSemaphoreGive(s_gate);
            return ESP_ERR_NO_MEM;
        }
        s_k0_buf = next;
        s_k0_cap = next_cap;
    }
    memcpy(s_k0_buf + s_k0_len, data, length);
    s_k0_len += length;
    xSemaphoreGive(s_gate);
    return ESP_OK;
}

esp_err_t standalone_host_end_audio(void)
{
    if (!atomic_exchange(&s_upload_enabled, false)) {
        return ESP_ERR_INVALID_STATE;
    }
    const uint32_t gen = atomic_fetch_add(&s_turn_gen, 1) + 1u;
    xSemaphoreTake(s_gate, portMAX_DELAY);
    uint8_t *pcm = s_k0_buf;
    const size_t len = s_k0_len;
    s_k0_buf = NULL;
    s_k0_len = 0;
    s_k0_cap = 0;
    if (pcm == NULL || len == 0) {
        set_error_token("empty_audio");
        xSemaphoreGive(s_gate);
        free(pcm);
        notify(GATEWAY_FAILED);
        return ESP_ERR_INVALID_SIZE;
    }
    s_reply_started_ms = (unsigned)now_ms();
    s_reply_stage = "asr";
    free_turn_job(&s_pending_turn);
    s_pending_turn.type = TURN_JOB_K0_AUDIO;
    s_pending_turn.gen = gen;
    s_pending_turn.pcm = pcm;
    s_pending_turn.pcm_len = len;
    xSemaphoreGive(s_gate);
    if (s_turn_task != NULL) {
        xTaskNotifyGive(s_turn_task);
    }
    return ESP_OK;
}

activity_state_t standalone_host_activity_state(void)
{
    if (s_gate == NULL || s_host == NULL) {
        return ACTIVITY_NONE;
    }
    xSemaphoreTake(s_gate, portMAX_DELAY);
    const activity_state_t st = (activity_state_t)s_host->state;
    xSemaphoreGive(s_gate);
    return st;
}

bool standalone_host_activity_pending(void)
{
    return false;
}

const char *standalone_host_activity_theme(void)
{
    if (s_gate == NULL || s_host == NULL) {
        return THEMES[0];
    }
    xSemaphoreTake(s_gate, portMAX_DELAY);
    const char *theme = local_host_theme_name(s_host);
    xSemaphoreGive(s_gate);
    return theme;
}

esp_err_t standalone_host_activity(const char *action, const char *scene, const char *theme,
                                   bool hints_enabled)
{
    if (action == NULL || s_gate == NULL || s_host == NULL) {
        return ESP_ERR_INVALID_STATE;
    }

    if (strcmp(action, "start") == 0) {
        char id[33];
        gen_hex_id(id);
        const uint32_t gen = atomic_fetch_add(&s_turn_gen, 1) + 1u;
        atomic_fetch_add(&s_hint_gen, 1);
        atomic_fetch_add(&s_ambient_gen, 1);
        audio_player_stop();

        xSemaphoreTake(s_gate, portMAX_DELAY);
        cancel_scene_locked();
        clear_preview_locked();
        const int64_t t_now = now_ms();
        if (!local_host_start(s_host, scene, theme, hints_enabled, id, t_now)) {
            xSemaphoreGive(s_gate);
            return ESP_ERR_INVALID_ARG;
        }
        if (s_pre_obs_faces >= 0 && (t_now - s_pre_obs_at_ms) <= LOCAL_HOST_SCENE_MAX_AGE_MS &&
            (int)s_host->scene_idx == s_pre_obs_scene) {
            local_host_record_faces(s_host, s_pre_obs_faces, s_pre_obs_at_ms);
        }
        s_pre_obs_faces = -1;
        s_pre_obs_scene = -1;
        s_pre_obs_at_ms = 0;
        s_capture_blocked = false;
        s_host_turn = false;
        s_speech_seq = 0;
        s_history_turns = 0;
        s_selected_scene = s_host->scene_idx;
        s_scene_status = 0;
        hint_state_clear(&s_hint);
        s_last_error[0] = '\0';
        s_reply_stage = "idle";
        s_reply_started_ms = (unsigned)now_ms();
        const char *opener = local_host_opener(s_host);
        display_text_decode(s_topic, opener);
        free_turn_job(&s_pending_turn);
        s_pending_turn.type = TURN_JOB_OPENER;
        s_pending_turn.gen = gen;
        strlcpy(s_pending_turn.scene, local_host_scene_name(s_host), sizeof(s_pending_turn.scene));
        strlcpy(s_pending_turn.theme, local_host_theme_name(s_host), sizeof(s_pending_turn.theme));
        strlcpy(s_pending_turn.text, opener, sizeof(s_pending_turn.text));
        xSemaphoreGive(s_gate);

        if (s_turn_task != NULL) {
            xTaskNotifyGive(s_turn_task);
        }
        notify(GATEWAY_ACTIVITY_CHANGED);
        return ESP_OK;
    }

    if (strcmp(action, "next") == 0) {
        const uint32_t gen = atomic_fetch_add(&s_turn_gen, 1) + 1u;
        atomic_fetch_add(&s_hint_gen, 1);
        atomic_fetch_add(&s_ambient_gen, 1);
        audio_player_stop();

        xSemaphoreTake(s_gate, portMAX_DELAY);
        if (!local_host_next_theme(s_host, now_ms())) {
            xSemaphoreGive(s_gate);
            return ESP_ERR_INVALID_STATE;
        }
        s_host_turn = false;
        hint_state_clear(&s_hint);
        s_reply_stage = "idle";
        s_reply_started_ms = (unsigned)now_ms();
        const char *opener = local_host_opener(s_host);
        display_text_decode(s_topic, opener);
        free_turn_job(&s_pending_turn);
        s_pending_turn.type = TURN_JOB_OPENER;
        s_pending_turn.gen = gen;
        strlcpy(s_pending_turn.scene, local_host_scene_name(s_host), sizeof(s_pending_turn.scene));
        strlcpy(s_pending_turn.theme, local_host_theme_name(s_host), sizeof(s_pending_turn.theme));
        strlcpy(s_pending_turn.text, opener, sizeof(s_pending_turn.text));
        xSemaphoreGive(s_gate);

        if (s_turn_task != NULL) {
            xTaskNotifyGive(s_turn_task);
        }
        notify(GATEWAY_ACTIVITY_CHANGED);
        return ESP_OK;
    }

    if (strcmp(action, "pause") == 0 || strcmp(action, "resume") == 0 || strcmp(action, "end") == 0) {
        const bool is_pause = strcmp(action, "pause") == 0;
        const bool is_resume = strcmp(action, "resume") == 0;
        char new_id[33] = "";
        if (is_pause || is_resume) {
            gen_hex_id(new_id);
        }
        standalone_host_cancel();

        xSemaphoreTake(s_gate, portMAX_DELAY);
        cancel_scene_locked();
        clear_preview_locked();
        bool ok = true;
        if (is_pause) {
            ok = local_host_pause(s_host, new_id, now_ms());
        } else if (is_resume) {
            ok = local_host_resume(s_host, new_id, now_ms());
        } else {
            local_host_end(s_host);
        }
        if (!ok) {
            xSemaphoreGive(s_gate);
            return ESP_ERR_INVALID_STATE;
        }
        s_capture_blocked = !is_resume;
        s_history_turns = (unsigned)(s_host->history_count / 2u);
        if (is_resume) {
            display_text_decode(s_topic, local_host_opener(s_host));
        } else {
            memset(s_topic, 0, sizeof(s_topic));
        }
        xSemaphoreGive(s_gate);

        if (!is_resume) {
            notify(GATEWAY_INTERRUPTED);
        }
        notify(GATEWAY_ACTIVITY_CHANGED);
        return ESP_OK;
    }

    if (strcmp(action, "hints_on") == 0 || strcmp(action, "hints_off") == 0) {
        const bool enable = strcmp(action, "hints_on") == 0;
        xSemaphoreTake(s_gate, portMAX_DELAY);
        const bool ok = local_host_set_hints(s_host, enable);
        if (ok && !enable) {
            hint_state_clear(&s_hint);
            atomic_fetch_add(&s_hint_gen, 1);
        }
        xSemaphoreGive(s_gate);
        if (!ok) {
            return ESP_ERR_INVALID_STATE;
        }
        notify(GATEWAY_ACTIVITY_CHANGED);
        return ESP_OK;
    }

    return ESP_ERR_INVALID_ARG;
}

int standalone_host_activity_stats(char *buffer, size_t size)
{
    static const char *const STATES[] = {"none", "active", "paused", "ended"};
    if (s_gate == NULL || s_host == NULL) {
        return snprintf(buffer, size, "{\"state\":\"none\",\"pending\":false}\n");
    }
    xSemaphoreTake(s_gate, portMAX_DELAY);
    local_host_expire_observation(s_host, now_ms());
    const local_activity_state_t st = s_host->state;
    const char *scene = local_host_scene_name(s_host);
    const char *theme = local_host_theme_name(s_host);
    const bool cam_enabled = (st == LOCAL_ACTIVITY_ACTIVE) && s_host->vision_enabled && !s_capture_blocked;
    const int faces = (st == LOCAL_ACTIVITY_ACTIVE) ? s_host->visible_faces : -1;
    const bool hints = (st == LOCAL_ACTIVITY_ACTIVE || st == LOCAL_ACTIVITY_PAUSED) && s_host->hints_enabled;
    const bool hint_ready = hint_state_ready(&s_hint);
    const unsigned turns = s_history_turns;
    xSemaphoreGive(s_gate);

    char faces_buf[16];
    if (faces >= 0) {
        snprintf(faces_buf, sizeof(faces_buf), "%d", faces);
    } else {
        strlcpy(faces_buf, "null", sizeof(faces_buf));
    }

    return snprintf(buffer, size,
        "{\"state\":\"%s\",\"pending\":false,\"scene\":\"%s\",\"theme\":\"%s\","
        "\"history_turns\":%u,\"camera_enabled\":%s,\"visible_faces\":%s,"
        "\"hints_enabled\":%s,\"hint_ready\":%s}\n",
        STATES[st], scene, theme, turns, cam_enabled ? "true" : "false", faces_buf,
        hints ? "true" : "false", hint_ready ? "true" : "false");
}

esp_err_t standalone_host_hint_request(uint32_t silence_ms)
{
    if (s_gate == NULL || s_host == NULL || audio_player_busy() || s_turn_busy) {
        return ESP_ERR_INVALID_STATE;
    }
    xSemaphoreTake(s_gate, portMAX_DELAY);
    const int64_t t_now = now_ms();
    local_host_expire_observation(s_host, t_now);
    if (s_host->state != LOCAL_ACTIVITY_ACTIVE || !s_host->hints_enabled ||
        local_host_vision_blocks_hint(s_host, t_now) ||
        s_hint.pending || hint_state_ready(&s_hint)) {
        xSemaphoreGive(s_gate);
        return ESP_ERR_INVALID_STATE;
    }
    const uint32_t req_id = hint_state_request(&s_hint);
    const uint32_t gen = atomic_fetch_add(&s_hint_gen, 1) + 1u;
    free_turn_job(&s_pending_turn);
    s_pending_turn.type = TURN_JOB_HINT;
    s_pending_turn.gen = gen;
    s_pending_turn.hint_id = req_id;
    s_pending_turn.silence_ms = silence_ms;
    xSemaphoreGive(s_gate);

    if (s_turn_task != NULL) {
        xTaskNotifyGive(s_turn_task);
    }
    return ESP_OK;
}

bool standalone_host_hint_ready(void)
{
    if (s_gate == NULL) return false;
    xSemaphoreTake(s_gate, portMAX_DELAY);
    const bool ready = hint_state_ready(&s_hint);
    xSemaphoreGive(s_gate);
    return ready;
}

void standalone_host_hint_dismiss(void)
{
    if (s_gate == NULL) return;
    atomic_fetch_add(&s_hint_gen, 1);
    xSemaphoreTake(s_gate, portMAX_DELAY);
    hint_state_clear(&s_hint);
    xSemaphoreGive(s_gate);
    notify(GATEWAY_DISPLAY_CHANGED);
}

bool standalone_host_copy_card(uint16_t text[81])
{
    text[0] = 0;
    if (s_gate == NULL) return false;
    xSemaphoreTake(s_gate, portMAX_DELAY);
    const bool has_hint = hint_state_ready(&s_hint);
    memcpy(text, has_hint ? s_hint.text : s_topic, sizeof(s_topic));
    xSemaphoreGive(s_gate);
    return has_hint;
}

const char *standalone_host_selected_scene(void)
{
    return SCENES[s_selected_scene % 4u];
}

void standalone_host_cycle_scene(void)
{
    if (s_gate != NULL) {
        xSemaphoreTake(s_gate, portMAX_DELAY);
        cancel_scene_locked();
        s_selected_scene = (s_selected_scene + 1u) % 4u;
        s_scene_status = 0;
        s_pre_obs_faces = -1;
        s_pre_obs_scene = -1;
        s_pre_obs_at_ms = 0;
        xSemaphoreGive(s_gate);
    } else {
        s_selected_scene = (s_selected_scene + 1u) % 4u;
        s_scene_status = 0;
    }
}

const char *standalone_host_scene_note(void)
{
    static const char *const MODES[] = {"同桌", "双人", "会议", "约会"};
    return MODES[s_selected_scene % 4u];
}

const char *standalone_host_scene_feedback(void)
{
    const int st = atomic_load(&s_scene_status);
    if (st == 0) {
        return "长K1选模式·长K2数脸";
    }
    if (st == 1) {
        return "拍照识别中...";
    }
    if (s_gate != NULL) {
        xSemaphoreTake(s_gate, portMAX_DELAY);
        const int faces = atomic_load(&s_vision_last_faces);
        if (st == 2) {
            snprintf(s_scene_feedback_buf, sizeof(s_scene_feedback_buf),
                     "见到%d人·建议%s", faces >= 0 ? faces : 2,
                     (atomic_load(&s_selected_scene) % 4u) == 1u ? "双人" : "同桌");
        } else if (s_vision_last_error[0] != '\0') {
            const char *msg = "拍照失败·请手动选";
            if (strcmp(s_vision_last_error, "uvc_open_not_found") == 0) {
                msg = "相机未连接";
            } else if (strcmp(s_vision_last_error, "uvc_timeout") == 0 ||
                       strcmp(s_vision_last_error, "uvc_open_timeout") == 0) {
                msg = "拍照超时";
            } else if (strcmp(s_vision_last_error, "jpeg_decode_failed") == 0) {
                msg = "解码失败";
            }
            strlcpy(s_scene_feedback_buf, msg, sizeof(s_scene_feedback_buf));
        } else if (faces >= 0) {
            snprintf(s_scene_feedback_buf, sizeof(s_scene_feedback_buf),
                     "见到%d人·请手动选", faces);
        } else {
            strlcpy(s_scene_feedback_buf, "请手动选", sizeof(s_scene_feedback_buf));
        }
        xSemaphoreGive(s_gate);
        return s_scene_feedback_buf;
    }
    return st == 2 ? "建议·可改" : "请手动选";
}

void standalone_host_request_scene(void)
{
    if (s_gate == NULL || s_host == NULL || s_vision_task == NULL) {
        s_scene_status = 3;
        notify(GATEWAY_DISPLAY_CHANGED);
        return;
    }

    bool started = false;
    bool display_dirty = false;
    char cid[33] = "";

    xSemaphoreTake(s_gate, portMAX_DELAY);
    const bool active = s_host->state == LOCAL_ACTIVITY_ACTIVE;
    const bool paused = s_host->state == LOCAL_ACTIVITY_PAUSED;
    const int64_t t_now = now_ms();

    if (s_scene_capture_id[0] != '\0' && (t_now - s_scene_requested_at_ms) > 20000LL) {
        cancel_scene_locked();
    }

    const int64_t cooldown = active ? 60000LL : 5000LL;
    const bool allowed = !paused &&
                         s_scene_capture_id[0] == '\0' &&
                         s_preview_capture_id[0] == '\0' &&
                         (!active || (s_host->vision_enabled && !s_capture_blocked &&
                                      !s_turn_busy && !audio_player_busy())) &&
                         (s_scene_requested_at_ms == 0 || (t_now - s_scene_requested_at_ms) >= cooldown);

    if (allowed) {
        gen_hex_id(cid);
        strlcpy(s_scene_capture_id, cid, sizeof(s_scene_capture_id));
        s_scene_requested_at_ms = t_now;
        if (!active) {
            s_scene_status = 1;
            display_dirty = true;
        }
        started = true;
    }
    xSemaphoreGive(s_gate);

    if (started) {
        if (usb_diag_request_capture(cid) != ESP_OK) {
            xSemaphoreTake(s_gate, portMAX_DELAY);
            if (strcmp(s_scene_capture_id, cid) == 0) {
                s_scene_capture_id[0] = '\0';
                atomic_fetch_add(&s_vision_errors, 1);
                strlcpy(s_vision_last_error, "uvc_busy", sizeof(s_vision_last_error));
                if (!active) {
                    s_scene_status = 3;
                    display_dirty = true;
                }
            }
            xSemaphoreGive(s_gate);
        }
    }
    if (display_dirty) {
        notify(GATEWAY_DISPLAY_CHANGED);
    }
}

bool standalone_host_cancel_scene(void)
{
    if (s_gate == NULL || s_host == NULL) {
        return false;
    }
    xSemaphoreTake(s_gate, portMAX_DELAY);
    const bool pending = (s_host->state != LOCAL_ACTIVITY_ACTIVE) &&
                         (s_scene_capture_id[0] != '\0' || s_scene_status == 1);
    if (pending) {
        cancel_scene_locked();
    }
    xSemaphoreGive(s_gate);
    if (pending) {
        notify(GATEWAY_DISPLAY_CHANGED);
    }
    return pending;
}

bool standalone_host_hints_enabled(void)
{
    if (s_gate == NULL || s_host == NULL) return false;
    xSemaphoreTake(s_gate, portMAX_DELAY);
    const bool enabled = s_host->hints_enabled;
    xSemaphoreGive(s_gate);
    return enabled;
}

bool standalone_host_host_turn(void)
{
    return s_host_turn;
}

bool standalone_host_vision_enabled(void)
{
    if (s_gate == NULL || s_host == NULL) return false;
    xSemaphoreTake(s_gate, portMAX_DELAY);
    const bool enabled = !s_capture_blocked && s_host->state == LOCAL_ACTIVITY_ACTIVE &&
                         s_host->vision_enabled;
    xSemaphoreGive(s_gate);
    return enabled;
}

esp_err_t standalone_host_set_vision(bool enabled)
{
    if (s_gate == NULL || s_host == NULL) {
        return ESP_ERR_INVALID_STATE;
    }
    xSemaphoreTake(s_gate, portMAX_DELAY);
    if (s_host->state != LOCAL_ACTIVITY_ACTIVE || (enabled && s_capture_blocked)) {
        xSemaphoreGive(s_gate);
        return ESP_ERR_INVALID_STATE;
    }
    local_host_set_vision(s_host, enabled);
    if (!enabled) {
        cancel_scene_locked();
    }
    xSemaphoreGive(s_gate);
    notify(GATEWAY_DISPLAY_CHANGED);
    return ESP_OK;
}

esp_err_t standalone_host_on_camera_snapshot(const char *capture_id, const uint8_t *data, size_t length,
                                             unsigned width, unsigned height)
{
    (void)width;
    (void)height;
    if (s_gate == NULL || capture_id == NULL || strlen(capture_id) != 32) {
        return ESP_ERR_INVALID_ARG;
    }

    if (data == NULL || length == 0 || length > 128 * 1024) {
        bool dirty = false;
        bool notify_preview = false;
        xSemaphoreTake(s_gate, portMAX_DELAY);
        const bool is_scene = s_scene_capture_id[0] != '\0' && strcmp(s_scene_capture_id, capture_id) == 0;
        const bool is_preview = s_preview_capture_id[0] != '\0' && strcmp(s_preview_capture_id, capture_id) == 0;
        if (is_scene || is_preview) {
            if (is_scene) {
                s_scene_capture_id[0] = '\0';
            }
            if (is_preview) {
                s_preview_capture_id[0] = '\0';
                clear_preview_locked();
                notify_preview = true;
            }
            atomic_fetch_add(&s_vision_errors, 1);
            const char *uerr = usb_diag_last_error();
            strlcpy(s_vision_last_error, (uerr != NULL && uerr[0] != '\0') ? uerr : "capture_failed",
                    sizeof(s_vision_last_error));
            if (s_host == NULL || (s_host->state != LOCAL_ACTIVITY_ACTIVE && s_host->state != LOCAL_ACTIVITY_PAUSED)) {
                s_scene_status = 3;
                dirty = true;
            }
        }
        xSemaphoreGive(s_gate);
        if (notify_preview && s_preview_done != NULL) {
            xSemaphoreGive(s_preview_done);
        }
        if (dirty) {
            notify(GATEWAY_DISPLAY_CHANGED);
        }
        return ESP_FAIL;
    }

    uint8_t *copy = alloc_psram(length);
    if (copy == NULL) {
        return ESP_ERR_NO_MEM;
    }
    memcpy(copy, data, length);

    bool queued = false;
    xSemaphoreTake(s_gate, portMAX_DELAY);
    const bool match_scene = s_scene_capture_id[0] != '\0' && strcmp(s_scene_capture_id, capture_id) == 0;
    const bool match_preview = s_preview_capture_id[0] != '\0' && strcmp(s_preview_capture_id, capture_id) == 0;
    if ((match_scene || match_preview) && s_vision_task != NULL) {
        if (s_pending_vision.jpeg != NULL) {
            free(s_pending_vision.jpeg);
        }
        s_pending_vision.jpeg = copy;
        s_pending_vision.len = length;
        strlcpy(s_pending_vision.capture_id, capture_id, sizeof(s_pending_vision.capture_id));
        queued = true;
    }
    xSemaphoreGive(s_gate);

    if (!queued) {
        free(copy);
        return ESP_ERR_INVALID_STATE;
    }
    xTaskNotifyGive(s_vision_task);
    return ESP_OK;
}

esp_err_t standalone_host_vision_test(char *json_out, size_t json_size)
{
    if (json_out == NULL || json_size < 128 || s_gate == NULL || s_host == NULL ||
        s_vision_task == NULL || s_preview_done == NULL) {
        return ESP_ERR_INVALID_STATE;
    }

    char cid[33] = "";
    xSemaphoreTake(s_gate, portMAX_DELAY);
    if (s_host->state == LOCAL_ACTIVITY_ACTIVE || s_host->state == LOCAL_ACTIVITY_PAUSED ||
        s_preview_busy || s_scene_capture_id[0] != '\0' || s_preview_capture_id[0] != '\0') {
        xSemaphoreGive(s_gate);
        return ESP_ERR_INVALID_STATE;
    }
    s_preview_busy = true;
    gen_hex_id(cid);
    strlcpy(s_preview_capture_id, cid, sizeof(s_preview_capture_id));
    s_scene_status = 1;
    xSemaphoreGive(s_gate);
    notify(GATEWAY_DISPLAY_CHANGED);

    // Drain any stale semaphore token before initiating capture.
    xSemaphoreTake(s_preview_done, 0);

    const esp_err_t req_err = usb_diag_request_capture(cid);
    if (req_err != ESP_OK) {
        xSemaphoreTake(s_gate, portMAX_DELAY);
        s_preview_capture_id[0] = '\0';
        s_preview_busy = false;
        atomic_fetch_add(&s_vision_errors, 1);
        strlcpy(s_vision_last_error, "uvc_busy", sizeof(s_vision_last_error));
        s_scene_status = 3;
        xSemaphoreGive(s_gate);
        notify(GATEWAY_DISPLAY_CHANGED);
        return req_err;
    }

    const BaseType_t got = xSemaphoreTake(s_preview_done, pdMS_TO_TICKS(10000));

    xSemaphoreTake(s_gate, portMAX_DELAY);
    if (got != pdTRUE) {
        if (strcmp(s_preview_capture_id, cid) == 0) {
            s_preview_capture_id[0] = '\0';
            usb_diag_cancel_capture();
            atomic_fetch_add(&s_vision_errors, 1);
            strlcpy(s_vision_last_error, "vision_test_timeout", sizeof(s_vision_last_error));
            s_scene_status = 3;
        }
    }
    const bool ok = (s_preview_jpeg != NULL && s_preview_len > 0 && s_vision_last_error[0] == '\0');
    const local_vision_result_t res = s_preview_result;
    const size_t jlen = s_preview_len;
    char lerr[32];
    strlcpy(lerr, s_vision_last_error, sizeof(lerr));
    s_preview_busy = false;
    xSemaphoreGive(s_gate);

    if (got != pdTRUE) {
        notify(GATEWAY_DISPLAY_CHANGED);
    }

    int pos = snprintf(json_out, json_size,
        "{\"ok\":%s,\"faces\":%d,\"decode_ms\":%u,\"detect_ms\":%u,"
        "\"width\":%u,\"height\":%u,\"jpeg_bytes\":%u,\"last_error\":\"%s\",\"boxes\":[",
        ok ? "true" : "false", ok ? res.face_count : -1,
        (unsigned)res.decode_ms, (unsigned)res.detect_ms,
        ok ? res.width : 0u, ok ? res.height : 0u, (unsigned)(ok ? jlen : 0u), lerr);
    if (ok && pos > 0 && (size_t)pos < json_size) {
        for (int i = 0; i < res.box_count && i < LOCAL_VISION_MAX_BOXES; ++i) {
            const int n = snprintf(json_out + pos, json_size - (size_t)pos,
                "%s[%d,%d,%d,%d,%.2f]", i > 0 ? "," : "",
                (int)res.boxes[i][0], (int)res.boxes[i][1],
                (int)res.boxes[i][2], (int)res.boxes[i][3], res.scores[i]);
            if (n <= 0 || (size_t)(pos + n) >= json_size - 4) {
                break;
            }
            pos += n;
        }
    }
    if (pos > 0 && (size_t)pos < json_size - 3) {
        snprintf(json_out + pos, json_size - (size_t)pos, "]}\n");
    }
    return ok ? ESP_OK : ESP_FAIL;
}

bool standalone_host_vision_copy_preview(uint8_t **out_buf, size_t *out_len)
{
    if (out_buf == NULL || out_len == NULL || s_gate == NULL) {
        return false;
    }
    *out_buf = NULL;
    *out_len = 0;
    xSemaphoreTake(s_gate, portMAX_DELAY);
    if (s_preview_jpeg == NULL || s_preview_len == 0) {
        xSemaphoreGive(s_gate);
        return false;
    }
    uint8_t *copy = alloc_psram(s_preview_len);
    const size_t len = s_preview_len;
    if (copy != NULL) {
        memcpy(copy, s_preview_jpeg, len);
    }
    xSemaphoreGive(s_gate);
    if (copy == NULL) {
        return false;
    }
    *out_buf = copy;
    *out_len = len;
    return true;
}

void standalone_host_vision_clear_preview(void)
{
    if (s_gate == NULL) {
        return;
    }
    xSemaphoreTake(s_gate, portMAX_DELAY);
    clear_preview_locked();
    xSemaphoreGive(s_gate);
}

void standalone_host_block_capture(void)
{
    s_capture_blocked = true;
    if (s_gate != NULL) {
        xSemaphoreTake(s_gate, portMAX_DELAY);
        if (s_host != NULL) {
            s_host->vision_enabled = false;
            s_host->visible_faces = -1;
            s_host->observed_at_ms = 0;
        }
        cancel_scene_locked();
        xSemaphoreGive(s_gate);
    }
}

bool standalone_host_periodic_asr(void)
{
    return false;
}

unsigned standalone_host_ambient_sent(void)
{
    return s_windows_sent;
}

unsigned standalone_host_upload_failures(void)
{
    return s_upload_failures;
}

bool standalone_host_activity_capture_id(char id[33])
{
    if (s_gate == NULL || s_host == NULL) return false;
    xSemaphoreTake(s_gate, portMAX_DELAY);
    const bool active = !s_capture_blocked && s_host->state == LOCAL_ACTIVITY_ACTIVE &&
                        s_host->activity_id[0] != '\0';
    if (active) {
        memcpy(id, s_host->activity_id, sizeof(s_host->activity_id));
    }
    xSemaphoreGive(s_gate);
    return active;
}

esp_err_t standalone_host_ambient_speech(const char *activity_id)
{
    (void)activity_id;
    standalone_host_hint_dismiss();
    const bool interrupted = atomic_exchange(&s_host_turn, false);
    if (interrupted) {
        atomic_fetch_add(&s_turn_gen, 1);
        audio_player_stop();
        notify(GATEWAY_IDLE);
    }
    xSemaphoreTake(s_gate, portMAX_DELAY);
    s_speech_seq++;
    xSemaphoreGive(s_gate);
    return ESP_OK;
}

esp_err_t standalone_host_send_ambient(const char *activity_id, const void *data, size_t length,
                                       bool partial, bool cut)
{
    if (partial) {
        return ESP_ERR_NOT_SUPPORTED;
    }
    char current[33];
    if (data == NULL || length < 12800 || length > MAX_AMBIENT_BYTES || (length % 2) != 0 ||
        !standalone_host_activity_capture_id(current) || strcmp(current, activity_id) != 0) {
        return ESP_ERR_INVALID_STATE;
    }

    uint8_t *copy = alloc_psram(length);
    if (copy == NULL) {
        return ESP_ERR_NO_MEM;
    }
    memcpy(copy, data, length);

    const uint32_t gen = atomic_load(&s_ambient_gen);
    xSemaphoreTake(s_gate, portMAX_DELAY);
    if (s_pending_ambient.pcm != NULL) {
        s_upload_failures++;
        free_ambient_job(&s_pending_ambient);
    }
    s_pending_ambient = (ambient_job_t){
        .pcm = copy,
        .pcm_len = length,
        .cut = cut,
        .speech_seq = s_speech_seq,
        .received_ms = now_ms(),
        .gen = gen,
    };
    strlcpy(s_pending_ambient.activity_id, activity_id, sizeof(s_pending_ambient.activity_id));
    xSemaphoreGive(s_gate);

    if (s_ambient_task != NULL) {
        xTaskNotifyGive(s_ambient_task);
    }
    return ESP_OK;
}

int standalone_host_stats(char *buffer, size_t size)
{
    uint16_t outputs = 0;
    const int xio_output = board_get_audio_outputs(&outputs) == ESP_OK ? outputs : -1;
    xSemaphoreTake(s_gate, portMAX_DELAY);
    const int length = snprintf(buffer, size,
        "{\"frames_rx\":0,\"bytes_queued\":%u,\"bytes_played\":%u,"
        "\"last_peak\":%d,\"decode_failures\":0,\"play_failures\":%u,"
        "\"spiram_free\":%u,\"xio_output\":%d,\"connected\":true,"
        "\"player_busy\":%s,\"interrupt_us\":%u,\"reply_stage\":\"%s\","
        "\"last_error\":\"%s\",\"cancel_ms\":0,\"playback_wait_ms\":%u,\"timings_ms\":{"
        "\"asr\":%u,\"llm_first\":%u,\"llm\":%u,\"tts\":%u,\"send\":%u,\"total\":%u},"
        "\"vision\":{\"runs\":%u,\"errors\":%u,\"last_faces\":%d,\"decode_ms\":%u,\"detect_ms\":%u,\"last_error\":\"%s\"}}\n",
        (unsigned)s_bytes_queued, (unsigned)audio_player_bytes_written(), s_last_peak,
        (unsigned)(s_play_failures + audio_player_failures()),
        (unsigned)heap_caps_get_free_size(MALLOC_CAP_SPIRAM), xio_output,
        audio_player_busy() ? "true" : "false", (unsigned)audio_player_interrupt_us(),
        audio_player_busy() ? "playback" : s_reply_stage,
        s_last_error, (unsigned)s_playback_wait_ms,
        (unsigned)s_timings_ms[0], (unsigned)s_timings_ms[1],
        (unsigned)s_timings_ms[2], (unsigned)s_timings_ms[3],
        (unsigned)s_timings_ms[4], (unsigned)s_timings_ms[5],
        (unsigned)atomic_load(&s_vision_runs), (unsigned)atomic_load(&s_vision_errors),
        (int)atomic_load(&s_vision_last_faces), (unsigned)atomic_load(&s_vision_decode_ms),
        (unsigned)atomic_load(&s_vision_detect_ms), s_vision_last_error);
    xSemaphoreGive(s_gate);
    return length;
}
