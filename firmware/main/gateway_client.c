#include "gateway_client.h"

#include <stdlib.h>
#include <stdatomic.h>
#include <string.h>
#include <unistd.h>

#include "cJSON.h"
#include "esp_check.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_netif.h"
#include "esp_timer.h"
#include "esp_random.h"
#include "esp_websocket_client.h"
#include "mbedtls/base64.h"
#include "freertos/semphr.h"
#include "audio_player.h"
#include "ima_adpcm.h"
#include "board.h"
#include "usb_diag.h"
#include "hint_state.h"
#include "lwip/inet.h"
#include "lwip/sockets.h"
#include "gateway_discovery.h"
#include "network_config.h"
#include "serial_gateway.h"
#include "nvs.h"

static const char *TAG = "gateway";
static esp_websocket_client_handle_t s_client;

bool gateway_client_uses_usb(void)
{
    return strcmp(ICEBREAKER_GATEWAY_URI, "usb") == 0;
}

static int send_binary(const void *data, size_t length, TickType_t timeout)
{
    if (gateway_client_uses_usb()) return serial_gateway_send('B', data, length, timeout);
    return esp_websocket_client_send_bin(s_client, data, length, timeout);
}
static atomic_bool s_connected;
bool gateway_client_online(void) { return s_connected; }
static atomic_bool s_upload_enabled;
static atomic_int s_activity_state = ACTIVITY_NONE;
static atomic_bool s_activity_pending;
static atomic_int s_activity_theme;
static atomic_bool s_hints_enabled;
static char s_activity_id[33];
static const char *THEMES[] = {"travel", "film", "reading", "general"};
static const char *s_activity_scene = "social";
static unsigned s_history_turns;
static hint_state_t s_hint;
static uint16_t s_topic[DISPLAY_TEXT_MAX + 1];
static const char *const SCENES[] = {"social", "pair", "meeting", "date"};
static atomic_uint s_selected_scene;
static char s_scene_request[33];
static bool s_camera_armed;
static bool s_standby_request;
static bool s_scene_waiting;
static void set_standby_camera_locked(bool enabled);
static char s_latest_scene[33], s_voice_id[17];
static int64_t s_latest_scene_at, s_voice_until, s_scene_retry_after;
static atomic_bool s_hands_free, s_camera_off, s_user_paused;
static atomic_bool s_automatic_activity;
static unsigned s_pending_foreground;
static atomic_uint s_first_foreground;
static atomic_int s_scene_status; // Manual, pending, suggested, or inconclusive.
static int64_t s_scene_requested_at; // Protected by s_gate.
static unsigned s_speech_seq;
static bool s_allow_opener;
static atomic_bool s_supports_hosting;
static atomic_bool s_companion;
static atomic_uint s_last_voice_ms;
static atomic_bool s_host_turn;
static atomic_bool s_vision_enabled;
static atomic_bool s_vision_requested;
static atomic_int s_visible_faces = -1;
static atomic_bool s_capture_blocked;
static atomic_bool s_join_or_resume;
static SemaphoreHandle_t s_gate;
typedef struct {
    uint8_t *packet;
    size_t length;
    bool partial;
} ambient_upload_t;
static ambient_upload_t s_next_upload;
static ambient_upload_t s_first_voice; // Kept on the board until a matching new activity is acknowledged.
static void clear_first_voice(void)
{
    free(s_first_voice.packet);
    s_first_voice = (ambient_upload_t){0};
    s_voice_id[0] = 0;
    s_voice_until = 0;
    s_pending_foreground = 0;
}

static TaskHandle_t s_uploader;
static atomic_uint s_windows_sent, s_upload_failures;
static bool s_report_gap;
static void (*s_callback)(gateway_event_t event);
static unsigned s_turn;
static char s_session_id[32];
static bool s_awaiting_start;
static bool s_accept_reply;
static bool s_collecting_tts;
static bool s_tts_adpcm;
static bool s_wait_metrics;
static const char *s_reply_stage = "idle";
static char s_last_error[40];
static uint32_t s_timings_ms[6];
static int s_cancel_ms;
static atomic_uint s_reply_started_ms;
static atomic_uint s_playback_wait_ms;
static char *s_rx_payload;
static size_t s_rx_capacity;
static size_t s_rx_length;

// TTS audio is collected for the whole reply, then written in one continuous
// pass. Playing each 100 ms frame as it arrives leaves gaps between frames
// that are audible as buzzing.
static uint8_t *s_tts_buf;
static size_t s_tts_len;
static size_t s_tts_cap;

static volatile uint32_t s_frames_rx;
static volatile uint32_t s_bytes_queued;
static volatile int s_last_peak;
static volatile uint32_t s_decode_failures;
static volatile uint32_t s_play_failures;

#define TTS_BUFFER_LIMIT (900 * 1024)

int gateway_client_stats(char *buffer, size_t size)
{
    uint16_t outputs = 0;
    const int xio_output = board_get_audio_outputs(&outputs) == ESP_OK ? outputs : -1;
    xSemaphoreTake(s_gate, portMAX_DELAY);
    const int length = snprintf(buffer, size,
                    "{\"frames_rx\":%u,\"bytes_queued\":%u,\"bytes_played\":%u,"
                    "\"last_peak\":%d,\"decode_failures\":%u,\"play_failures\":%u,"
                    "\"spiram_free\":%u,\"xio_output\":%d,\"connected\":%s,"
                    "\"player_busy\":%s,\"interrupt_us\":%u,\"reply_stage\":\"%s\","
                    "\"last_error\":\"%s\",\"cancel_ms\":%d,\"playback_wait_ms\":%u,\"timings_ms\":{"
                    "\"asr\":%u,\"llm_first\":%u,\"llm\":%u,\"tts\":%u,\"send\":%u,\"total\":%u}}\n",
                    (unsigned)s_frames_rx, (unsigned)s_bytes_queued,
                    (unsigned)audio_player_bytes_written(), s_last_peak,
                    (unsigned)s_decode_failures,
                    (unsigned)(s_play_failures + audio_player_failures()),
                    (unsigned)heap_caps_get_free_size(MALLOC_CAP_SPIRAM), xio_output,
                    s_connected ? "true" : "false", audio_player_busy() ? "true" : "false",
                    (unsigned)audio_player_interrupt_us(),
                    audio_player_busy() ? "playback" : s_reply_stage,
                    s_last_error, s_cancel_ms, (unsigned)s_playback_wait_ms,
                    (unsigned)s_timings_ms[0], (unsigned)s_timings_ms[1],
                    (unsigned)s_timings_ms[2], (unsigned)s_timings_ms[3],
                    (unsigned)s_timings_ms[4], (unsigned)s_timings_ms[5]);
    xSemaphoreGive(s_gate);
    return length;
}

static void tts_buffer_reset(void)
{
    free(s_tts_buf);
    s_tts_buf = NULL;
    s_tts_len = 0;
    s_tts_cap = 0;
    s_collecting_tts = false;
    s_tts_adpcm = false;
}

static uint8_t *tts_buffer_reserve(size_t length)
{
    if (length == 0 || s_tts_len + length > TTS_BUFFER_LIMIT) {
        return NULL;
    }
    if (s_tts_len + length > s_tts_cap) {
        size_t next_cap = s_tts_cap ? s_tts_cap : 64 * 1024;
        while (next_cap < s_tts_len + length) {
            next_cap *= 2;
        }
        if (next_cap > TTS_BUFFER_LIMIT) {
            next_cap = TTS_BUFFER_LIMIT;
        }
        uint8_t *next = heap_caps_realloc(s_tts_buf, next_cap,
                                          MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        if (next == NULL) {
            next = heap_caps_realloc(s_tts_buf, next_cap, MALLOC_CAP_8BIT);
        }
        if (next == NULL) {
            return NULL;
        }
        s_tts_buf = next;
        s_tts_cap = next_cap;
    }
    uint8_t *dest = s_tts_buf + s_tts_len;
    s_tts_len += length;
    s_bytes_queued += (uint32_t)length;
    return dest;
}

static int16_t *unpack_audio(const cJSON *root, const uint8_t *packet, size_t length, size_t *samples)
{
    if (!s_tts_adpcm) {
        if (length % 2) return NULL;
        uint8_t *dest = tts_buffer_reserve(length);
        if (dest) memcpy(dest, packet, length);
        *samples = length / 2;
        return (int16_t *)dest;
    }
    const cJSON *count = cJSON_GetObjectItemCaseSensitive(root, "samples");
    const cJSON *predictor = cJSON_GetObjectItemCaseSensitive(root, "predictor");
    const cJSON *index = cJSON_GetObjectItemCaseSensitive(root, "step_index");
    if (!cJSON_IsNumber(count) || count->valuedouble != count->valueint ||
        count->valueint < 1 || count->valueint > 6400 || (size_t)(count->valueint + 1) / 2 != length ||
        !cJSON_IsNumber(predictor) || predictor->valuedouble != predictor->valueint ||
        predictor->valueint < -32768 || predictor->valueint > 32767 ||
        !cJSON_IsNumber(index) || index->valuedouble != index->valueint ||
        index->valueint < 0 || index->valueint > 88) return NULL;
    *samples = (size_t)count->valueint;
    int16_t *dest = (int16_t *)tts_buffer_reserve(*samples * sizeof(int16_t));
    if (dest) ima_decode(packet, *samples, predictor->valueint, index->valueint, dest);
    return dest;
}

static void cancel_locked(void)
{
    free(s_next_upload.packet);
    s_next_upload = (ambient_upload_t){0};
    s_report_gap = false;
    s_scene_request[0] = 0;
    s_latest_scene[0] = 0;
    s_standby_request = false;
    clear_first_voice();
    s_scene_status = 0;
    s_allow_opener = false;
    s_host_turn = false;
    ++s_speech_seq;
    hint_state_clear(&s_hint);
    s_accept_reply = false;
    s_awaiting_start = false;
    s_upload_enabled = false;
    s_wait_metrics = false;
    s_reply_started_ms = 0;
    s_reply_stage = "interrupted";
    tts_buffer_reset();
    audio_player_stop();
}

void gateway_client_cancel(void)
{
    if (s_gate == NULL) {
        audio_player_stop();
        return;
    }
    xSemaphoreTake(s_gate, portMAX_DELAY);
    cancel_locked();
    xSemaphoreGive(s_gate);
}

void gateway_client_playback_started(void)
{
    // Called while the player holds its own gate; never acquire the Gateway gate here.
    const unsigned started = atomic_exchange(&s_reply_started_ms, 0);
    s_playback_wait_ms = started == 0 ? 0 : (unsigned)(esp_timer_get_time() / 1000) - started;
}

void gateway_client_playback_finished(void)
{
    // Player callback holds its own lock. Never take s_gate here.
    s_host_turn = false;
}

void gateway_client_note_voice(void)
{
    s_last_voice_ms = (unsigned)(esp_timer_get_time() / 1000);
}

static void notify(gateway_event_t event)
{
    if (s_callback != NULL) {
        s_callback(event);
    }
}

bool gateway_client_standby(void)
{
    return s_hands_free && s_connected && !s_user_paused && !s_activity_pending && !s_upload_enabled &&
           (s_activity_state == ACTIVITY_NONE || s_activity_state == ACTIVITY_ENDED);
}

bool gateway_client_standby_camera(void) { return gateway_client_standby() && !s_camera_off; }
bool gateway_client_automatic_activity(void) { return s_automatic_activity; }
unsigned gateway_client_foreground_reference(void) { return s_first_foreground; }
bool gateway_client_standby_listening(void)
{
    if (!s_gate) return false;
    xSemaphoreTake(s_gate, portMAX_DELAY);
    if (s_first_voice.packet && esp_timer_get_time() >= s_voice_until) clear_first_voice();
    bool listening = gateway_client_standby() && !audio_player_busy() && !s_awaiting_start && !s_accept_reply;
    xSemaphoreGive(s_gate);
    return listening;
}

static void fail_reply(void)
{
    s_activity_pending = false;
    const bool wait_metrics = s_wait_metrics;
    cancel_locked();
    s_wait_metrics = wait_metrics;
    s_reply_stage = "error";
    notify(GATEWAY_FAILED);
}

static void handle_json(cJSON *root)
{
    const cJSON *name = cJSON_GetObjectItemCaseSensitive(root, "event");
    const cJSON *state = cJSON_GetObjectItemCaseSensitive(root, "state");
    const cJSON *text = cJSON_GetObjectItemCaseSensitive(root, "text");
    if (!cJSON_IsString(name)) {
        return;
    }
    if (strcmp(name->valuestring, "gateway.ready") == 0) {
        s_vision_enabled = false;
        s_vision_requested = false;
        s_visible_faces = -1;
        s_join_or_resume = false;
        s_capture_blocked = false;
        s_supports_hosting = cJSON_IsTrue(cJSON_GetObjectItem(root, "hosting_v2"));
        s_companion = cJSON_IsTrue(cJSON_GetObjectItem(root, "companion_v1"));
        s_latest_scene[0] = 0;
        s_standby_request = false;
        clear_first_voice();
        s_scene_retry_after = s_scene_requested_at = 0;
        s_scene_waiting = false;
        s_activity_state = ACTIVITY_NONE;
        s_automatic_activity = false;
        s_activity_pending = false;
        s_history_turns = 0;
        s_hints_enabled = false;
        hint_state_clear(&s_hint);
        s_reply_stage = "idle";
#ifdef ICEBREAKER_TEXT_UI_TEST
        gateway_client_send_event("{\"event\":\"device.ready\",\"camera_capture\":true,\"ambient_context\":false,\"text_ui_test\":true}");
#else
        s_hands_free = s_companion && s_supports_hosting && cJSON_IsTrue(cJSON_GetObjectItem(root, "auto_presence_v1"));
        char ready[240];
        snprintf(ready, sizeof(ready), "{\"event\":\"device.ready\",\"camera_capture\":true,\"ambient_context\":true,\"hosting_v2\":true,\"companion_v1\":true,\"auto_presence_v1\":true,\"tts_ima_v1\":true,\"standby_camera\":%s}", s_camera_off ? "false" : "true");
        gateway_client_send_event(ready);
        ESP_LOGI(TAG, "hands-free standby=%d camera=%d", (int)s_hands_free, (int)!s_camera_off);
#endif
        notify(GATEWAY_READY);
        return;
    }
    if (strcmp(name->valuestring, "camera.standby.set") == 0) {
        const cJSON *enabled = cJSON_GetObjectItem(root, "enabled");
        if (gateway_client_uses_usb() && gateway_client_standby() && cJSON_IsBool(enabled) &&
            cJSON_IsTrue(cJSON_GetObjectItem(root, "consent"))) {
            set_standby_camera_locked(cJSON_IsTrue(enabled));
            notify(GATEWAY_DISPLAY_CHANGED);
        }
        return;
    }
    if (strcmp(name->valuestring, "scene.capture") == 0 || strcmp(name->valuestring, "scene.updated") == 0 ||
        strcmp(name->valuestring, "scene.suggestion") == 0 || strcmp(name->valuestring, "scene.error") == 0) {
        const cJSON *id = cJSON_GetObjectItem(root, "capture_id");
        if (!s_scene_request[0] || !cJSON_IsString(id) || strcmp(id->valuestring, s_scene_request) ||
            s_activity_pending || (s_activity_state == ACTIVITY_ACTIVE && (!s_vision_enabled || s_capture_blocked)) ||
            s_activity_state == ACTIVITY_PAUSED) return;
        if (s_standby_request && !gateway_client_standby_camera()) return;
        if (strcmp(name->valuestring, "scene.capture") == 0) {
            if (!s_camera_armed || esp_timer_get_time() - s_scene_requested_at > 20000000) return;
            s_camera_armed = false;
            esp_err_t result = usb_diag_request_capture(s_scene_request);
            if (result == ESP_OK) return;
            if (result == ESP_ERR_INVALID_STATE) {
                s_scene_waiting = true;
                return;
            }
            s_scene_status = 3;
            s_scene_retry_after = esp_timer_get_time() + 30000000;
            char error[128];
            snprintf(error, sizeof(error),
                     "{\"event\":\"camera.capture.error\",\"code\":\"busy\",\"capture_id\":\"%.32s\"}",
                     s_scene_request);
            gateway_client_send_event(error);
        } else if (s_activity_state == ACTIVITY_ACTIVE || s_standby_request) {
            const cJSON *count = cJSON_GetObjectItem(root, "stable_faces");
            s_visible_faces = cJSON_IsNumber(count) && count->valueint >= 0 && count->valueint <= 99
                                  ? count->valueint : -1;
            if (s_standby_request && !strcmp(name->valuestring, "scene.updated")) {
                memcpy(s_latest_scene, s_scene_request, sizeof(s_latest_scene));
                s_latest_scene_at = esp_timer_get_time();
            }
            if (!strcmp(name->valuestring, "scene.error")) {
                const cJSON *code = cJSON_GetObjectItem(root, "code");
                bool transient = cJSON_IsString(code) && (!strcmp(code->valuestring, "frame_lost") ||
                                                         !strcmp(code->valuestring, "scene_expired"));
                s_scene_retry_after = esp_timer_get_time() + (transient ? 300000 : 30000000);
            }
            s_standby_request = false;
            s_scene_request[0] = 0;
            s_scene_status = 0;
        } else {
            const cJSON *count = cJSON_GetObjectItem(root, "visible_faces");
            bool was_suggested = s_scene_status == 2;
            s_scene_status = cJSON_IsNumber(count) && count->valueint >= 2 ? 2 : 3;
            if (s_scene_status == 2) s_selected_scene = count->valueint == 2 ? 1 : 0;
            else if (was_suggested) s_selected_scene = 0;
        }
        notify(GATEWAY_DISPLAY_CHANGED);
        return;
    }
    if (strcmp(name->valuestring, "host.offer") == 0) {
        const cJSON *id = cJSON_GetObjectItem(root, "activity_id");
        const cJSON *token = cJSON_GetObjectItem(root, "token");
        const cJSON *seq = cJSON_GetObjectItem(root, "speech_seq");
        const bool opener = cJSON_IsTrue(cJSON_GetObjectItem(root, "opener"));
        unsigned last_voice = atomic_load(&s_last_voice_ms);
        bool speaking = last_voice && (unsigned)(esp_timer_get_time() / 1000) - last_voice < 750;
        if (!cJSON_IsString(id) || strcmp(id->valuestring, s_activity_id) ||
            !cJSON_IsString(token) || strlen(token->valuestring) != 16 ||
            strspn(token->valuestring, "0123456789abcdef") != 16 ||
            s_activity_state != ACTIVITY_ACTIVE || s_capture_blocked || s_activity_pending || s_awaiting_start ||
            s_upload_enabled || s_accept_reply || audio_player_busy() || speaking ||
            (opener ? !s_allow_opener : !cJSON_IsNumber(seq) || seq->valuedouble != s_speech_seq)) return;
        s_allow_opener = false;
        snprintf(s_session_id, sizeof(s_session_id), "%s", token->valuestring);
        char request[144];
        snprintf(request, sizeof(request), "{\"event\":\"host.accept\",\"token\":\"%s\",\"activity_id\":\"%s\"}",
                 s_session_id, s_activity_id);
        s_awaiting_start = gateway_client_send_event(request) == ESP_OK;
        s_host_turn = s_awaiting_start;
        if (s_host_turn) notify(GATEWAY_THINKING);
        return;
    }
    if (strcmp(name->valuestring, "host.yield") == 0) {
        const cJSON *id = cJSON_GetObjectItem(root, "activity_id");
        const cJSON *token = cJSON_GetObjectItem(root, "token");
        if (s_host_turn && cJSON_IsString(id) && !strcmp(id->valuestring, s_activity_id) &&
            cJSON_IsString(token) && !strcmp(token->valuestring, s_session_id)) {
            unsigned seq = s_speech_seq;
            cancel_locked();
            // A visual departure doesn't advance the microphone's speech sequence.
            s_speech_seq = seq;
            notify(GATEWAY_IDLE);
        }
        return;
    }
    if (strcmp(name->valuestring, "host.expired") == 0) {
        const cJSON *token = cJSON_GetObjectItem(root, "token");
        if (s_awaiting_start && cJSON_IsString(token) && !strcmp(token->valuestring, s_session_id)) {
            s_awaiting_start = false;
            s_host_turn = false;
            notify(GATEWAY_IDLE);
        }
        return;
    }
    if (strcmp(name->valuestring, "activity.state") == 0 && cJSON_IsString(state)) {
        bool automatic_start = !strcmp(state->valuestring, "active") &&
            cJSON_IsTrue(cJSON_GetObjectItem(root, "hands_free")) && !s_join_or_resume &&
            (s_activity_state == ACTIVITY_NONE || s_activity_state == ACTIVITY_ENDED);
        bool speech_start = false;
        if (automatic_start) {
            const cJSON *reason = cJSON_GetObjectItem(root, "start_reason");
            const cJSON *frame = cJSON_GetObjectItem(root, "capture_id");
            const cJSON *utterance = cJSON_GetObjectItem(root, "utterance_id");
            const cJSON *new_id = cJSON_GetObjectItem(root, "activity_id");
            int64_t now = esp_timer_get_time();
            speech_start = cJSON_IsString(reason) && !strcmp(reason->valuestring, "speech") &&
                cJSON_IsString(utterance) && s_first_voice.packet && now < s_voice_until &&
                !strcmp(utterance->valuestring, s_voice_id);
            bool seen = cJSON_IsString(reason) && !strcmp(reason->valuestring, "presence") &&
                gateway_client_standby_camera() && cJSON_IsString(frame) && s_latest_scene[0] &&
                !strcmp(frame->valuestring, s_latest_scene) && now - s_latest_scene_at < 10000000;
            if (!gateway_client_standby() || s_accept_reply || s_awaiting_start ||
                !cJSON_IsString(new_id) || strlen(new_id->valuestring) != 32 ||
                strspn(new_id->valuestring,"0123456789abcdef") != 32 || (!speech_start && !seen)) {
                gateway_client_send_event("{\"event\":\"activity.end\"}");
                return;
            }
            s_join_or_resume = true;
            s_first_foreground = speech_start ? s_pending_foreground : 0;
            s_vision_requested = !s_camera_off;
            s_allow_opener = seen;
            s_speech_seq = 0;
            s_last_voice_ms = 0;
            s_latest_scene[0] = s_scene_request[0] = 0;
            s_standby_request = false;
            usb_diag_cancel_capture();
            ESP_LOGI(TAG, "automatic conversation started by %s, foreground RMS %u",
                     reason->valuestring, (unsigned)s_first_foreground);
        }
        const char *states[] = {"none", "active", "paused", "ended"};
        for (int i = 0; i < 4; ++i) {
            if (strcmp(state->valuestring, states[i]) == 0) {
                s_activity_state = i;
                break;
            }
        }
        const cJSON *theme = cJSON_GetObjectItemCaseSensitive(root, "theme");
        s_automatic_activity = s_hands_free && s_activity_state == ACTIVITY_ACTIVE &&
                               cJSON_IsTrue(cJSON_GetObjectItem(root, "hands_free"));
        if (cJSON_IsString(theme)) {
            for (int i = 0; i < 4; ++i) {
                if (strcmp(theme->valuestring, THEMES[i]) == 0) s_activity_theme = i;
            }
        }
        const cJSON *scene = cJSON_GetObjectItemCaseSensitive(root, "scene");
        if (cJSON_IsString(scene)) {
            for (int i = 0; i < 4; ++i) {
                if (strcmp(scene->valuestring, SCENES[i]) == 0) {
                    s_activity_scene = SCENES[i];
                    s_selected_scene = i;
                }
            }
        }
        const cJSON *history = cJSON_GetObjectItemCaseSensitive(root, "history_turns");
        s_history_turns = cJSON_IsNumber(history) && history->valueint >= 0 ? history->valueint : 0;
        const cJSON *hints = cJSON_GetObjectItemCaseSensitive(root, "hints_enabled");
        if (s_join_or_resume && s_activity_state == ACTIVITY_ACTIVE) {
            s_capture_blocked = false;
            s_join_or_resume = false;
        }
        s_vision_enabled = s_vision_requested && cJSON_IsTrue(cJSON_GetObjectItem(root, "camera_enabled")) && !s_capture_blocked;
        s_hints_enabled = cJSON_IsTrue(hints);
        const cJSON *activity_id = cJSON_GetObjectItemCaseSensitive(root, "activity_id");
        s_activity_id[0] = '\0';
        if (cJSON_IsString(activity_id) && strlen(activity_id->valuestring) == 32 &&
            strspn(activity_id->valuestring, "0123456789abcdef") == 32) {
            memcpy(s_activity_id, activity_id->valuestring, sizeof(s_activity_id));
        }
        s_activity_pending = false;
        if (speech_start) {
            memcpy(s_first_voice.packet + 8, s_activity_id, 32);
            free(s_next_upload.packet);
            s_next_upload = s_first_voice;
            s_first_voice.packet = NULL;
            xTaskNotifyGive(s_uploader);
        }
        clear_first_voice();
        hint_state_clear(&s_hint);
        s_reply_stage = "idle";
        const cJSON *topic = cJSON_GetObjectItem(root, "opener");
        display_text_decode(s_topic, s_activity_state == ACTIVITY_ACTIVE && cJSON_IsString(topic)
                            ? topic->valuestring : NULL);
        if (s_activity_state == ACTIVITY_PAUSED || s_activity_state == ACTIVITY_ENDED) {
            s_user_paused = s_activity_state == ACTIVITY_PAUSED;
            s_vision_requested = false;
            s_capture_blocked = true;
            usb_diag_cancel_capture();
            cancel_locked();
            notify(GATEWAY_INTERRUPTED);
        }
        notify(GATEWAY_ACTIVITY_CHANGED);
        return;
    }
    if (strcmp(name->valuestring, "hint.suggestion") == 0) {
        if (s_activity_state != ACTIVITY_ACTIVE || !s_hints_enabled || s_activity_pending) return;
        const cJSON *id = cJSON_GetObjectItemCaseSensitive(root, "request_id");
        const cJSON *suggestion = cJSON_GetObjectItemCaseSensitive(root, "text");
        if (!cJSON_IsNumber(id) || id->valuedouble != s_hint.request_id ||
            !cJSON_IsString(suggestion)) return;
        if (!hint_state_accept(&s_hint, s_hint.request_id, suggestion->valuestring)) return;
        s_reply_stage = "hint_ready";
        notify(GATEWAY_DISPLAY_CHANGED);
        return;
    }
    if (strcmp(name->valuestring, "hint.error") == 0) {
        const cJSON *id = cJSON_GetObjectItemCaseSensitive(root, "request_id");
        if (cJSON_IsNumber(id) && id->valuedouble == s_hint.request_id) s_hint.pending = false;
        return;
    }
    if (strcmp(name->valuestring, "ambient.speech") == 0) {
        hint_state_clear(&s_hint);
        notify(GATEWAY_DISPLAY_CHANGED);
        return;
    }
    if (strcmp(name->valuestring, "camera.capture") == 0) {
        const cJSON *id = cJSON_GetObjectItemCaseSensitive(root, "capture_id");
        const cJSON *consent = cJSON_GetObjectItemCaseSensitive(root, "consent");
        if (!cJSON_IsTrue(consent) || !cJSON_IsString(id)) return;
        const bool for_question = cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(root, "visual_question"));
        const cJSON *activity = cJSON_GetObjectItemCaseSensitive(root, "activity_id");
        const bool vision_granted = s_activity_state == ACTIVITY_ACTIVE ?
            (s_vision_enabled && cJSON_IsString(activity) && !strcmp(activity->valuestring, s_activity_id)) :
            (s_activity_state == ACTIVITY_NONE && s_hands_free && !s_camera_off);
        const bool question_allowed = s_accept_reply && !s_user_paused && !s_awaiting_start &&
                                      !strcmp(s_reply_stage, "llm") && vision_granted;
        if ((for_question ? question_allowed :
             !(gateway_client_uses_usb() && (s_upload_enabled || s_awaiting_start || s_accept_reply))) &&
            !(s_scene_status == 1 && s_scene_request[0] && esp_timer_get_time() - s_scene_requested_at < 20000000) &&
            s_activity_state != ACTIVITY_PAUSED && !(s_activity_state == ACTIVITY_ACTIVE && s_capture_blocked) && !s_activity_pending &&
            (cJSON_IsTrue(cJSON_GetObjectItem(root, "continuous")) ? usb_diag_request_preview(id->valuestring)
                : usb_diag_request_capture(id->valuestring)) == ESP_OK) {
            char response[128];
            snprintf(response, sizeof(response), "{\"event\":\"camera.capture.started\",\"capture_id\":\"%.32s\"}", id->valuestring);
            gateway_client_send_event(response);
        } else if (strlen(id->valuestring) == 32 && strspn(id->valuestring, "0123456789abcdef") == 32) {
            char response[128];
            snprintf(response, sizeof(response), "{\"event\":\"camera.capture.error\",\"code\":\"busy\",\"capture_id\":\"%.32s\"}", id->valuestring);
            gateway_client_send_event(response);
        }
        return;
    }
    if (strcmp(name->valuestring, "camera.cancel") == 0) {
        usb_diag_cancel_capture();
        return;
    }
    if (strcmp(name->valuestring, "activity.error") == 0) {
        s_join_or_resume = false;
        s_activity_pending = false;
        strlcpy(s_last_error, "activity_rejected", sizeof(s_last_error));
        fail_reply();
        return;
    }
    if (strcmp(name->valuestring, "session.state") == 0 && cJSON_IsString(state)) {
        if (strcmp(state->valuestring, "interrupted") == 0 || strcmp(state->valuestring, "ended") == 0)
            usb_diag_cancel_capture();
        const cJSON *id = cJSON_GetObjectItemCaseSensitive(root, "session_id");
        if (strcmp(state->valuestring, "listening") == 0 && s_awaiting_start &&
            cJSON_IsString(id) && strcmp(id->valuestring, s_session_id) == 0) {
            // Ordered acknowledgement: all events from the old turn preceded this.
            s_awaiting_start = false;
            s_accept_reply = true;
            const cJSON *cancel_ms = cJSON_GetObjectItemCaseSensitive(root, "cancel_ms");
            s_cancel_ms = cJSON_IsNumber(cancel_ms) ? cancel_ms->valueint : -1;
            s_reply_stage = "listening";
        } else if (s_accept_reply && strcmp(state->valuestring, "thinking") == 0) {
            notify(GATEWAY_THINKING);
        } else if (s_accept_reply && strcmp(state->valuestring, "idle") == 0) {
            if (!audio_player_busy()) s_host_turn = false;
            s_accept_reply = false;
            s_upload_enabled = false;
            tts_buffer_reset();
            // Server transmission is finished; local playback may still be running.
            notify(GATEWAY_IDLE);
        } else if (s_accept_reply && strcmp(state->valuestring, "interrupted") == 0) {
            cancel_locked();
            notify(GATEWAY_INTERRUPTED);
        } else if (!s_awaiting_start && !strcmp(state->valuestring, "idle") &&
                   !strcmp(s_reply_stage, "error") && s_activity_state == ACTIVITY_ACTIVE) {
            // End of a failed cloud turn. Keep its diagnostic but resume table listening.
            notify(GATEWAY_IDLE);
        }
        return;
    }
    if (strcmp(name->valuestring, "reply.metrics") == 0 && s_wait_metrics) {
        const cJSON *timings = cJSON_GetObjectItemCaseSensitive(root, "timings_ms");
        const char *keys[] = {"asr", "llm_first", "llm", "tts", "send", "total"};
        for (size_t i = 0; i < sizeof(keys) / sizeof(keys[0]); ++i) {
            const cJSON *value = cJSON_GetObjectItemCaseSensitive(timings, keys[i]);
            if (cJSON_IsNumber(value) && value->valuedouble >= 0 && value->valuedouble <= UINT32_MAX) {
                s_timings_ms[i] = (uint32_t)value->valuedouble;
            }
        }
        s_wait_metrics = false;
        return;
    }
    if (!s_accept_reply) {
        return;
    }
    if (strcmp(name->valuestring, "reply.stage") == 0) {
        const cJSON *stage = cJSON_GetObjectItemCaseSensitive(root, "stage");
        const char *stages[] = {"asr", "llm", "tts", "sending"};
        if (cJSON_IsString(stage)) {
            for (size_t i = 0; i < sizeof(stages) / sizeof(stages[0]); ++i) {
                if (strcmp(stage->valuestring, stages[i]) == 0) {
                    s_reply_stage = stages[i];
                    break;
                }
            }
        }
    } else if (strcmp(name->valuestring, "asr.final") == 0 && cJSON_IsString(text)) {
        ESP_LOGI(TAG, "ASR received: %u bytes", (unsigned)strlen(text->valuestring));
    } else if (strcmp(name->valuestring, "llm.delta") == 0 && cJSON_IsString(text)) {
        ESP_LOGD(TAG, "LLM delta: %u bytes", (unsigned)strlen(text->valuestring));
    } else if (strcmp(name->valuestring, "tts.start") == 0) {
        const cJSON *rate = cJSON_GetObjectItemCaseSensitive(root, "sample_rate");
        const cJSON *format = cJSON_GetObjectItemCaseSensitive(root, "format");
        tts_buffer_reset();
        s_reply_stage = "receiving";
        s_tts_adpcm = cJSON_IsString(format) && strcmp(format->valuestring, "ima_adpcm") == 0;
        if (!cJSON_IsNumber(rate) || rate->valueint != 24000 ||
            !cJSON_IsString(format) || (!s_tts_adpcm && strcmp(format->valuestring, "pcm_s16le") != 0)) {
            s_decode_failures++;
            fail_reply();
        } else {
            s_collecting_tts = true;
        }
    } else if (strcmp(name->valuestring, "tts.audio") == 0) {
        const cJSON *audio = cJSON_GetObjectItemCaseSensitive(root, "audio");
        size_t length = 0;
        uint8_t packet[3200];
        size_t sample_count = 0;
        const int16_t *samples;
        if (!s_collecting_tts || !cJSON_IsString(audio) ||
            mbedtls_base64_decode(packet, sizeof(packet), &length,
                                  (const unsigned char *)audio->valuestring,
                                  strlen(audio->valuestring)) != 0 ||
            !(samples = unpack_audio(root, packet, length, &sample_count))) {
            s_decode_failures++;
            fail_reply();
            return;
        }
        int peak = 0;
        for (size_t i = 0; i < sample_count; ++i) {
            const int value = samples[i] < 0 ? -samples[i] : samples[i];
            if (value > peak) {
                peak = value;
            }
        }
        s_last_peak = peak;
        s_frames_rx++;
    } else if (strcmp(name->valuestring, "tts.end") == 0) {
        if (!s_collecting_tts || (gateway_client_monitor_playback() ?
            audio_player_submit_host(s_tts_buf, s_tts_len) :
            audio_player_submit(s_tts_buf, s_tts_len)) != ESP_OK) {
            s_play_failures++;
            fail_reply();
        } else {
            // The player now owns this allocation. Never free or reuse it here.
            s_tts_buf = NULL;
            tts_buffer_reset();
            s_reply_stage = "ready";
        }
    } else if (strcmp(name->valuestring, "error") == 0) {
        s_activity_pending = false;
        const cJSON *code = cJSON_GetObjectItemCaseSensitive(root, "code");
        // Store only a restricted diagnostic token, never arbitrary server text.
        const char *value = cJSON_IsString(code) ? code->valuestring : "gateway_error";
        size_t i = 0;
        while (value[i] != '\0' && i + 1 < sizeof(s_last_error) &&
               ((value[i] >= 'a' && value[i] <= 'z') || value[i] == '_')) {
            s_last_error[i] = value[i];
            ++i;
        }
        s_last_error[i] = '\0';
        ESP_LOGW(TAG, "gateway returned error");
        fail_reply();
    }
}

static void receive_json(const char *payload)
{
    cJSON *root = cJSON_Parse(payload);
    if (!root) return;
    xSemaphoreTake(s_gate, portMAX_DELAY);
    handle_json(root);
    xSemaphoreGive(s_gate);
    cJSON_Delete(root);
}

static void gateway_event_handler(void *arg, esp_event_base_t event_base,
                                  int32_t event_id, void *event_data)
{
    (void)arg;
    if (event_base != WEBSOCKET_EVENTS) {
        return;
    }
    esp_websocket_event_data_t *event = event_data;
    if (event_id == WEBSOCKET_EVENT_CONNECTED) {
        s_connected = true;
        ESP_LOGI(TAG, "connected");
        return;
    }
    if (event_id == WEBSOCKET_EVENT_DISCONNECTED || event_id == WEBSOCKET_EVENT_CLOSED) {
        s_hands_free = false; // Negotiate local-only recognition on every connection.
        s_selected_scene = 0;
        s_connected = false;
        s_activity_state = ACTIVITY_NONE;
        s_activity_pending = false;
        s_history_turns = 0;
        hint_state_clear(&s_hint);
        usb_diag_cancel_capture();
        gateway_client_cancel();
        notify(GATEWAY_DISCONNECTED);
        ESP_LOGW(TAG, "disconnected; client will reconnect");
        return;
    }
    if (event_id == WEBSOCKET_EVENT_DATA && event->op_code != 0x0 && event->op_code != 0x1) {
        return;
    }
    if (event_id != WEBSOCKET_EVENT_DATA || event->data_len <= 0) {
        return;
    }
    if (event->payload_len >= 16 * 1024) {
        return;
    }

    if (event->payload_offset == 0) {
        s_rx_length = 0;
        const size_t required = (event->payload_len > 0 ? event->payload_len : event->data_len) + 1;
        if (required > 16 * 1024) {
            s_rx_length = 0;
            return;
        }
        if (required > s_rx_capacity) {
            char *next = realloc(s_rx_payload, required);
            if (next == NULL) {
                free(s_rx_payload);
                s_rx_payload = NULL;
                s_rx_capacity = 0;
                s_rx_length = 0;
                return;
            }
            s_rx_payload = next;
            s_rx_capacity = required;
        }
    }
    if (s_rx_payload == NULL || s_rx_length + event->data_len + 1 > s_rx_capacity) {
        return;
    }
    memcpy(s_rx_payload + s_rx_length, event->data_ptr, event->data_len);
    s_rx_length += event->data_len;
    if (!event->fin || event->payload_offset + event->data_len < event->payload_len) {
        return;
    }
    s_rx_payload[s_rx_length] = '\0';
    receive_json(s_rx_payload);
}

static void serial_link_changed(bool online)
{
    gateway_event_handler(NULL, WEBSOCKET_EVENTS,
        online ? WEBSOCKET_EVENT_CONNECTED : WEBSOCKET_EVENT_DISCONNECTED, NULL);
}

static void upload_task(void *arg)
{
    (void)arg;
    while (true) {
        ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
        xSemaphoreTake(s_gate, portMAX_DELAY);
        ambient_upload_t job = s_next_upload;
        s_next_upload = (ambient_upload_t){0};
        bool gap = s_report_gap;
        s_report_gap = false;
        bool valid = job.packet && s_connected && !s_upload_enabled && !s_capture_blocked && !s_activity_pending &&
                     s_activity_state == ACTIVITY_ACTIVE && !memcmp(job.packet + 8, s_activity_id, 32);
        xSemaphoreGive(s_gate);
        if (valid) {
            if (gap) gateway_client_send_event("{\"event\":\"ambient.gap\",\"code\":\"upload_backlog\"}");
            int sent = send_binary(job.packet, job.length, pdMS_TO_TICKS(1000));
            if (sent != (int)job.length) s_upload_failures++;
            else if (!job.partial) s_windows_sent++;
        }
        free(job.packet);
    }
}

unsigned gateway_client_ambient_sent(void) { return s_windows_sent; }
unsigned gateway_client_upload_failures(void) { return s_upload_failures; }

static bool discover_gateway(char uri[48])
{
    esp_netif_ip_info_t net;
    esp_netif_t *sta = esp_netif_get_handle_from_ifkey("WIFI_STA_DEF");
    if (!sta || esp_netif_get_ip_info(sta, &net) != ESP_OK || !net.ip.addr || !net.netmask.addr)
        return false;
    int fd = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (fd < 0) return false;
    const int enable = 1;
    const struct timeval timeout = { .tv_sec = 1 };
    struct sockaddr_in address = { .sin_family = AF_INET, .sin_port = htons(DISCOVERY_PORT),
                                   .sin_addr.s_addr = net.ip.addr | ~net.netmask.addr };
    struct sockaddr_in peer = {0};
    socklen_t length = sizeof(peer);
    char response[64];
    int n = -1;
    if (setsockopt(fd, SOL_SOCKET, SO_BROADCAST, &enable, sizeof(enable)) == 0 &&
        setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout)) == 0 &&
        sendto(fd, DISCOVERY_QUERY, sizeof(DISCOVERY_QUERY) - 1, 0,
               (struct sockaddr *)&address, sizeof(address)) >= 0)
        n = recvfrom(fd, response, sizeof(response), 0, (struct sockaddr *)&peer, &length);
    close(fd);
    if (n <= 0 || peer.sin_family != AF_INET || peer.sin_port != address.sin_port ||
        (peer.sin_addr.s_addr & net.netmask.addr) != (net.ip.addr & net.netmask.addr)) return false;
    unsigned port = discovery_reply_port(response, (size_t)n);
    char ip[INET_ADDRSTRLEN];
    if (!port || !inet_ntop(AF_INET, &peer.sin_addr, ip, sizeof(ip))) return false;
    snprintf(uri, 48, "ws://%s:%u", ip, port);
    return true;
}

static void discovery_task(void *arg)
{
    (void)arg;
    char previous[48] = "";
    while (true) {
        char uri[48];
        if (!s_connected && discover_gateway(uri) && strcmp(uri, previous)) {
            // Change the same client only while its transport task is stopped.
            if (previous[0]) esp_websocket_client_stop(s_client);
            previous[0] = '\0';
            if (esp_websocket_client_set_uri(s_client, uri) == ESP_OK &&
                esp_websocket_client_start(s_client) == ESP_OK) {
                strlcpy(previous, uri, sizeof(previous));
                ESP_LOGI(TAG, "Discovered Gateway at %s", uri);
            }
        }
        vTaskDelay(pdMS_TO_TICKS(3000));
    }
}

esp_err_t gateway_client_start(void (*callback)(gateway_event_t event))
{
    s_callback = callback;
    s_gate = xSemaphoreCreateMutex();
    if (s_gate == NULL) {
        return ESP_ERR_NO_MEM;
    }
    if (ICEBREAKER_GATEWAY_URI[0] == '\0') {
        ESP_LOGW(TAG, "Gateway URI is empty; WebSocket client disabled");
        return ESP_OK;
    }
    if (xTaskCreate(upload_task, "ambient_send", 4096, NULL, 6, &s_uploader) != pdPASS)
        return ESP_ERR_NO_MEM;
    if (gateway_client_uses_usb()) return serial_gateway_start(serial_link_changed, receive_json);
    bool discover = !strcmp(ICEBREAKER_GATEWAY_URI, "auto");
    esp_websocket_client_config_t config = {
        .uri = discover ? NULL : ICEBREAKER_GATEWAY_URI,
        .reconnect_timeout_ms = 5000,
        .network_timeout_ms = 10000,
        .buffer_size = 8192,
        .task_stack = 8192,
        .disable_auto_reconnect = false,
        .enable_close_reconnect = true,
    };
    s_client = esp_websocket_client_init(&config);
    if (s_client == NULL) {
        return ESP_ERR_NO_MEM;
    }
    ESP_RETURN_ON_ERROR(esp_websocket_register_events(s_client, WEBSOCKET_EVENT_ANY,
                                                       gateway_event_handler, NULL),
                        TAG, "register WebSocket handler failed");
    if (discover) return xTaskCreate(discovery_task, "gateway_find", 4096, NULL, 4, NULL) == pdPASS
                             ? ESP_OK : ESP_ERR_NO_MEM;
    return esp_websocket_client_start(s_client);
}

esp_err_t gateway_client_begin_turn(void)
{
    if (!s_connected || audio_player_busy() || s_activity_pending || s_capture_blocked ||
        s_activity_state == ACTIVITY_PAUSED || s_activity_state == ACTIVITY_ENDED) {
        return ESP_ERR_INVALID_STATE;
    }
    xSemaphoreTake(s_gate, portMAX_DELAY);
    usb_diag_cancel_capture();
    s_scene_request[0] = 0;
    s_scene_status = 0;
    s_allow_opener = false;
    s_host_turn = false;
    clear_first_voice();
    tts_buffer_reset();
    memset(s_timings_ms, 0, sizeof(s_timings_ms));
    s_last_error[0] = '\0';
    s_cancel_ms = -1;
    s_playback_wait_ms = 0;
    s_wait_metrics = false;
    s_reply_stage = "starting";
    s_accept_reply = false;
    s_awaiting_start = true;
    s_upload_enabled = true;
    snprintf(s_session_id, sizeof(s_session_id), "esp32-%u", ++s_turn);
    char request[128];
    snprintf(request, sizeof(request), "{\"event\":\"session.start\",\"session_id\":\"%s\"}",
             s_session_id);
    xSemaphoreGive(s_gate);
    const esp_err_t result = gateway_client_send_event(request);
    if (result != ESP_OK) {
        gateway_client_cancel();
    }
    return result;
}

activity_state_t gateway_client_activity_state(void) { return s_activity_state; }
bool gateway_client_activity_pending(void) { return s_activity_pending; }
const char *gateway_client_activity_theme(void) { return THEMES[s_activity_theme]; }
bool gateway_client_hint_ready(void)
{
    if (s_gate == NULL) return false;
    xSemaphoreTake(s_gate, portMAX_DELAY);
    const bool ready = hint_state_ready(&s_hint);
    xSemaphoreGive(s_gate);
    return ready;
}

bool gateway_client_copy_card(uint16_t text[81])
{
    text[0] = 0;
    if (s_gate == NULL) return false;
    xSemaphoreTake(s_gate, portMAX_DELAY);
    bool has_hint = hint_state_ready(&s_hint);
    memcpy(text, has_hint ? s_hint.text : s_topic, sizeof(s_topic));
    xSemaphoreGive(s_gate);
    return has_hint;
}

const char *gateway_client_selected_scene(void) { return SCENES[s_selected_scene]; }
const char *gateway_client_scene_note(void)
{
    static const char *const modes[] = {"同桌", "双人", "会议", "约会"};
    return modes[s_selected_scene];
}

void gateway_client_cycle_scene(void)
{
    if (!s_gate) return;
    xSemaphoreTake(s_gate, portMAX_DELAY);
    s_selected_scene = (s_selected_scene + 1) % 4;
    s_scene_request[0] = 0;
    s_scene_status = 0;
    usb_diag_cancel_capture();
    xSemaphoreGive(s_gate);
}

static void request_scene(bool periodic)
{
    if (!s_connected || !s_gate || !s_supports_hosting) { s_scene_status = 3; return; }
    xSemaphoreTake(s_gate, portMAX_DELAY);
    bool active = s_activity_state == ACTIVITY_ACTIVE;
    bool standby = periodic && !active;
    int64_t interval = active || standby ? (s_companion ? 4000000LL : 60000000LL) : 20000000LL;
    int64_t now = esp_timer_get_time();
    int64_t elapsed = now - s_scene_requested_at;
    if (s_scene_waiting) {
        bool current = s_scene_status == 1 && s_scene_request[0] && elapsed < 20000000 &&
            !s_activity_pending && (active ? s_vision_enabled && !s_capture_blocked : gateway_client_standby_camera());
        if (current) {
            s_scene_waiting = usb_diag_request_capture(s_scene_request) == ESP_ERR_INVALID_STATE;
            xSemaphoreGive(s_gate);
            return;
        }
        s_scene_waiting = false;
    }
    if (!(gateway_client_uses_usb() && (s_upload_enabled || s_awaiting_start || s_accept_reply)) &&
        !s_activity_pending && s_activity_state != ACTIVITY_PAUSED &&
        (!standby || (gateway_client_standby_camera() && !s_accept_reply && !s_awaiting_start &&
                      !audio_player_busy())) && (!periodic || now >= s_scene_retry_after) &&
        (s_scene_status != 1 || elapsed >= 20000000LL) &&
        (!active || (s_vision_enabled && !s_capture_blocked)) &&
        (!s_scene_requested_at || elapsed >= interval)) {
        for (int i = 0; i < 4; ++i)
            snprintf(s_scene_request + 8*i, 9, "%08x", (unsigned)esp_random());
        char request[192];
        snprintf(request, sizeof(request),
                 "{\"event\":\"scene.request\",\"capture_id\":\"%s\",\"activity_id\":\"%s\",\"consent\":true,\"speech_seq\":%u,\"standby\":%s}",
                 s_scene_request, active ? s_activity_id : "", s_speech_seq, standby ? "true" : "false");
        s_standby_request = standby;
        s_scene_status = gateway_client_send_event(request) == ESP_OK ? 1 : 3;
        s_camera_armed = s_scene_status == 1;
        s_scene_requested_at = esp_timer_get_time();
    }
    xSemaphoreGive(s_gate);
}
void gateway_client_request_scene(void) { request_scene(false); }
void gateway_client_poll_scene(void) { request_scene(true); }

const char *gateway_client_scene_feedback(void)
{
    static const char *const notes[] = {"长K1选模式", "识别中", "建议·可改", "请手动选"};
    return notes[s_scene_status];
}

bool gateway_client_cancel_scene(void)
{
    if (!s_gate) return false;
    xSemaphoreTake(s_gate, portMAX_DELAY);
    bool pending = s_scene_status == 1 && !s_standby_request && s_scene_request[0] &&
                   s_activity_state != ACTIVITY_ACTIVE;
    if (pending) {
        char request[100];
        snprintf(request, sizeof(request), "{\"event\":\"scene.cancel\",\"capture_id\":\"%s\"}", s_scene_request);
        s_scene_request[0] = 0;
        s_scene_status = 0;
        usb_diag_cancel_capture();
        gateway_client_send_event(request);
    }
    xSemaphoreGive(s_gate);
    return pending;
}

void gateway_client_hint_dismiss(void)
{
    if (s_gate == NULL) return;
    xSemaphoreTake(s_gate, portMAX_DELAY);
    hint_state_clear(&s_hint);
    xSemaphoreGive(s_gate);
    notify(GATEWAY_DISPLAY_CHANGED);
}
bool gateway_client_hints_enabled(void) { return s_hints_enabled; }
bool gateway_client_host_turn(void) { return s_host_turn; }
bool gateway_client_monitor_playback(void) { return s_companion && s_activity_state == ACTIVITY_ACTIVE; }
bool gateway_client_vision_enabled(void) { return s_vision_enabled; }

void gateway_client_load_camera_preference(void)
{
    nvs_handle_t prefs;
    if (nvs_open("companion", NVS_READONLY, &prefs) == ESP_OK) {
        uint8_t off = 0;
        if (nvs_get_u8(prefs, "camera_off", &off) == ESP_OK) s_camera_off = off != 0;
        nvs_close(prefs);
    }
}

static void remember_camera(bool enabled)
{
    bool off = !enabled;
    if (atomic_exchange(&s_camera_off, off) == off) return;
    nvs_handle_t prefs;
    if (nvs_open("companion", NVS_READWRITE, &prefs) != ESP_OK) return;
    if (nvs_set_u8(prefs, "camera_off", off) == ESP_OK) nvs_commit(prefs);
    nvs_close(prefs);
}

static void set_standby_camera_locked(bool enabled)
{
    if (enabled == s_camera_off) {
        remember_camera(enabled);
        s_scene_waiting = s_camera_armed = s_standby_request = false;
        s_scene_request[0] = s_latest_scene[0] = 0;
        s_scene_status = 0;
        s_scene_requested_at = s_scene_retry_after = 0;
        usb_diag_cancel_capture();
    }
    gateway_client_send_event(enabled ? "{\"event\":\"hands_free.vision\",\"enabled\":true}" :
                                       "{\"event\":\"hands_free.vision\",\"enabled\":false}");
}

void gateway_client_toggle_standby_camera(void)
{
    if (!gateway_client_standby()) return;
    xSemaphoreTake(s_gate, portMAX_DELAY);
    if (gateway_client_standby()) set_standby_camera_locked(s_camera_off);
    xSemaphoreGive(s_gate);
    notify(GATEWAY_DISPLAY_CHANGED);
}
void gateway_client_vision_note(char *buffer, size_t size)
{
    int seconds = s_companion ? 4 : 60;
    int faces = s_visible_faces;
    if (!s_vision_enabled)
        snprintf(buffer, size, "长按K1+K2授权每%d秒数脸", seconds);
    else if (faces >= 0)
        snprintf(buffer, size, "画面%d人·每%d秒·双键关闭", faces, seconds);
    else
        snprintf(buffer, size, "每%d秒数脸·长按双键关闭", seconds);
}
void gateway_client_block_capture(void)
{
    s_capture_blocked = true;
    s_join_or_resume = false;
    s_vision_enabled = false;
    s_vision_requested = false;
}

esp_err_t gateway_client_set_vision(bool enabled)
{
    char id[33];
    if (!s_gate) return ESP_ERR_INVALID_STATE;
    xSemaphoreTake(s_gate, portMAX_DELAY);
    bool active = s_supports_hosting && s_connected && !s_capture_blocked && !s_activity_pending &&
                  s_activity_state == ACTIVITY_ACTIVE && s_activity_id[0];
    if (s_hands_free && active) remember_camera(enabled);
    s_vision_requested = active && enabled;
    s_visible_faces = -1;
    s_camera_armed = false;
    s_scene_request[0] = '\0';
    s_scene_status = 0;
    if (!enabled) s_vision_enabled = false;
    if (active) {
        memcpy(id, s_activity_id, sizeof(id));
        s_activity_pending = true;
    }
    xSemaphoreGive(s_gate);
    if (!enabled) usb_diag_cancel_capture();
    if (!active) return ESP_ERR_INVALID_STATE;
    char request[160];
    snprintf(request, sizeof(request), "{\"event\":\"activity.vision.set\",\"enabled\":%s,\"consent\":%s,\"activity_id\":\"%s\"}",
             enabled ? "true" : "false", enabled ? "true" : "false", id);
    esp_err_t result = gateway_client_send_event(request);
    if (result != ESP_OK) s_activity_pending = false;
    return result;
}
bool gateway_client_periodic_asr(void)
{
    return s_supports_hosting && !(s_automatic_activity && gateway_client_uses_usb());
}

bool gateway_client_activity_capture_id(char id[33])
{
    if (s_gate == NULL) return false;
    xSemaphoreTake(s_gate, portMAX_DELAY);
    const bool active = s_connected && !s_capture_blocked && s_activity_state == ACTIVITY_ACTIVE &&
                        !s_activity_pending && s_activity_id[0] != '\0';
    if (active) memcpy(id, s_activity_id, sizeof(s_activity_id));
    xSemaphoreGive(s_gate);
    return active;
}

esp_err_t gateway_client_ambient_speech(const char *activity_id)
{
    gateway_client_hint_dismiss();
    xSemaphoreTake(s_gate, portMAX_DELAY);
    bool interrupted = s_host_turn;
    if (interrupted) cancel_locked();
    unsigned seq = ++s_speech_seq;
    s_allow_opener = false;
    xSemaphoreGive(s_gate);
    if (interrupted) {
        gateway_client_send_event("{\"event\":\"session.interrupt\"}");
        notify(GATEWAY_IDLE);
    }
    char request[128];
    snprintf(request, sizeof(request), "{\"event\":\"ambient.speech\",\"activity_id\":\"%.32s\",\"speech_seq\":%u}", activity_id, seq);
    return gateway_client_send_event(request);
}

esp_err_t gateway_client_report_voice(const void *pcm, size_t length, unsigned duration_ms,
                                      unsigned voiced_ms, unsigned peak, unsigned reference, bool continuing)
{
    if (!pcm || length > 256000 || length % 2 || length < duration_ms * 32 ||
        duration_ms < 600 || duration_ms > 8000 || voiced_ms < 400 || (voiced_ms < 800 && voiced_ms * 2 < duration_ms) ||
        voiced_ms > duration_ms || !peak) return ESP_ERR_INVALID_ARG;
    xSemaphoreTake(s_gate, portMAX_DELAY);
    int64_t now = esp_timer_get_time();
    esp_err_t result = ESP_ERR_INVALID_STATE;
    if (gateway_client_standby() && !s_awaiting_start && !s_accept_reply &&
        (!s_first_voice.packet || now >= s_voice_until)) {
        clear_first_voice();
        uint8_t *packet = heap_caps_malloc(45 + length, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        if (packet) {
            memcpy(packet, "IBAMBI2", 8);
            memset(packet + 8, 0, 37);
            packet[44] = continuing ? 2 : 0;
            memcpy(packet + 45, pcm, length);
            s_first_voice = (ambient_upload_t){packet, 45 + length, false};
            s_pending_foreground = reference;
            s_voice_until = now + 6000000;
            snprintf(s_voice_id, sizeof(s_voice_id), "%08x%08x", (unsigned)esp_random(), (unsigned)esp_random());
            char event[224];
            snprintf(event, sizeof(event), "{\"event\":\"hands_free.voice\",\"utterance_id\":\"%s\","
                "\"duration_ms\":%u,\"voiced_ms\":%u,\"peak_rms\":%u,\"continuing\":%s}",
                s_voice_id, duration_ms, voiced_ms, peak, continuing ? "true" : "false");
            result = gateway_client_send_event(event);
            if (result != ESP_OK) clear_first_voice();
        } else result = ESP_ERR_NO_MEM;
    }
    xSemaphoreGive(s_gate);
    return result;
}

void gateway_client_barge_in(const char *activity_id, unsigned window)
{
    xSemaphoreTake(s_gate, portMAX_DELAY);
    bool current = window && audio_player_listen_window() == window && gateway_client_monitor_playback() &&
                   !s_capture_blocked && !s_activity_pending && s_activity_state == ACTIVITY_ACTIVE &&
                   !strcmp(activity_id, s_activity_id);
    unsigned seq = 0;
    if (current) {
        gateway_client_note_voice();
        cancel_locked();
        seq = s_speech_seq;
    }
    xSemaphoreGive(s_gate);
    if (current) {
        // Keep playback-only microphone samples local. The next ambient
        // segment starts after the hardware has been muted and RX drained.
        notify(GATEWAY_IDLE);
        gateway_client_send_event("{\"event\":\"session.interrupt\",\"reason\":\"voice_barge_in\"}");
        char event[128];
        snprintf(event, sizeof(event), "{\"event\":\"ambient.speech\",\"activity_id\":\"%.32s\",\"speech_seq\":%u}",
                 activity_id, seq);
        gateway_client_send_event(event);
    }
}

esp_err_t gateway_client_send_ambient(const char *activity_id, const void *data, size_t length,
                                      bool partial, bool cut)
{
    if (!s_supports_hosting) {
        if (partial) return ESP_ERR_NOT_SUPPORTED;
        cut = false;
    }
    char current[33];
    if (data == NULL || length < 12800 || length > 16000 * 2 * 8 || length % 2 ||
        !gateway_client_activity_capture_id(current) || strcmp(current, activity_id) != 0) {
        return ESP_ERR_INVALID_STATE;
    }
    const size_t header = s_supports_hosting ? 45 : 40;
    uint8_t *packet = heap_caps_malloc(length + header, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (packet == NULL) return ESP_ERR_NO_MEM;
    memcpy(packet, header == 45 ? "IBAMBI2" : "IBAMBI1", 8);
    memcpy(packet + 8, activity_id, 32);
    memcpy(packet + header, data, length);
    xSemaphoreTake(s_gate, portMAX_DELAY);
    if (header == 45) {
        for (int i = 0; i < 4; ++i) packet[40+i] = (uint8_t)(s_speech_seq >> (24-8*i));
        packet[44] = partial ? 1 : cut ? 2 : 0;
    }
    if (partial && s_next_upload.packet && !s_next_upload.partial) {
        free(packet); // A final waiting for the network takes priority over a draft.
    } else {
        if (s_next_upload.packet && !s_next_upload.partial) {
            s_upload_failures++;
            s_report_gap = true;
        }
        free(s_next_upload.packet);
        s_next_upload = (ambient_upload_t){packet, length + header, partial};
        xTaskNotifyGive(s_uploader);
    }
    xSemaphoreGive(s_gate);
    return ESP_OK;
}

esp_err_t gateway_client_hint_request(uint32_t silence_ms)
{
    xSemaphoreTake(s_gate, portMAX_DELAY);
    if (!s_connected || s_activity_state != ACTIVITY_ACTIVE || !s_hints_enabled || s_activity_pending ||
        s_hint.pending || hint_state_ready(&s_hint) || audio_player_busy()) {
        xSemaphoreGive(s_gate);
        return ESP_ERR_INVALID_STATE;
    }
    char request[96];
    snprintf(request, sizeof(request),
        "{\"event\":\"hint.request\",\"silence_ms\":%u,\"request_id\":%u}",
        (unsigned)silence_ms, (unsigned)hint_state_request(&s_hint));
    xSemaphoreGive(s_gate);
    const esp_err_t result = gateway_client_send_event(request);
    if (result != ESP_OK) gateway_client_hint_dismiss();
    return result;
}

int gateway_client_activity_stats(char *buffer, size_t size)
{
    const char *states[] = {"none", "active", "paused", "ended"};
    xSemaphoreTake(s_gate, portMAX_DELAY);
    const int length = snprintf(buffer, size,
        "{\"state\":\"%s\",\"pending\":%s,\"scene\":\"%s\",\"theme\":\"%s\","
        "\"history_turns\":%u,\"camera_enabled\":%s,\"standby\":%s,\"standby_camera\":%s,\"hints_enabled\":%s,\"hint_ready\":%s}\n",
        states[s_activity_state], s_activity_pending ? "true" : "false", s_activity_scene,
        THEMES[s_activity_theme], s_history_turns, s_vision_enabled ? "true" : "false",
        gateway_client_standby() ? "true" : "false", gateway_client_standby_camera() ? "true" : "false",
        (s_activity_state == ACTIVITY_ACTIVE || s_activity_state == ACTIVITY_PAUSED) && s_hints_enabled ? "true" : "false",
        hint_state_ready(&s_hint) ? "true" : "false");
    xSemaphoreGive(s_gate);
    return length;
}

esp_err_t gateway_client_activity(const char *action, const char *scene, const char *theme,
                                  bool hints_enabled)
{
    if (!s_connected || action == NULL) return ESP_ERR_INVALID_STATE;
    if (s_activity_pending && strcmp(action, "pause") && strcmp(action, "end")) return ESP_ERR_INVALID_STATE;
    char request[224];
    if (strcmp(action, "start") == 0) {
        if (scene == NULL || theme == NULL) return ESP_ERR_INVALID_ARG;
        if (strcmp(scene, "social") && strcmp(scene, "pair") && strcmp(scene, "date") && strcmp(scene, "meeting"))
            return ESP_ERR_INVALID_ARG;
        bool valid = false;
        for (int i = 0; i < 4; ++i) valid |= strcmp(theme, THEMES[i]) == 0;
        if (!valid) return ESP_ERR_INVALID_ARG;
        xSemaphoreTake(s_gate, portMAX_DELAY);
        snprintf(request, sizeof(request),
            "{\"event\":\"activity.start\",\"consent\":true,\"scene\":\"%s\",\"theme\":\"%s\",\"hints_enabled\":%s,\"scene_confirmation\":\"%s\"}",
            scene, theme, hints_enabled ? "true" : "false", s_scene_status == 2 ? s_scene_request : "");
        s_scene_request[0] = 0;
        s_scene_status = 0;
        s_allow_opener = true;
        s_speech_seq = 0;
        s_last_voice_ms = 0;
        usb_diag_cancel_capture();
        xSemaphoreGive(s_gate);
    } else if (strcmp(action, "next") == 0) {
        if (!s_supports_hosting) return ESP_ERR_NOT_SUPPORTED;
        char id[33];
        if (!gateway_client_activity_capture_id(id)) return ESP_ERR_INVALID_STATE;
        snprintf(request, sizeof(request), "{\"event\":\"activity.next\",\"activity_id\":\"%s\"}", id);
        xSemaphoreTake(s_gate, portMAX_DELAY);
        s_allow_opener = true;
        xSemaphoreGive(s_gate);
    } else if (strcmp(action, "pause") == 0 || strcmp(action, "resume") == 0 || strcmp(action, "end") == 0) {
        snprintf(request, sizeof(request), "{\"event\":\"activity.%s\"}", action);
    } else if (strcmp(action, "hints_on") == 0 || strcmp(action, "hints_off") == 0) {
        snprintf(request, sizeof(request), "{\"event\":\"activity.hints.set\",\"enabled\":%s}",
                 strcmp(action, "hints_on") == 0 ? "true" : "false");
    } else {
        return ESP_ERR_INVALID_ARG;
    }
    if (!strcmp(action, "pause")) s_user_paused = true;
    if (!strcmp(action, "resume") || !strcmp(action, "start") || !strcmp(action, "end")) s_user_paused = false;
    s_activity_pending = true;
    s_join_or_resume = !strcmp(action, "start") || !strcmp(action, "resume");
    gateway_client_hint_dismiss();
    const esp_err_t result = gateway_client_send_event(request);
    if (result != ESP_OK) s_activity_pending = false;
    return result;
}

esp_err_t gateway_client_end_audio(void)
{
    if (!atomic_exchange(&s_upload_enabled, false)) {
        return ESP_ERR_INVALID_STATE;
    }
    xSemaphoreTake(s_gate, portMAX_DELAY);
    s_wait_metrics = true;
    s_reply_started_ms = (unsigned)(esp_timer_get_time() / 1000);
    s_reply_stage = "asr";
    xSemaphoreGive(s_gate);
    return gateway_client_send_event("{\"event\":\"audio.end\"}");
}

esp_err_t gateway_client_send_event(const char *event_json)
{
    if (!s_connected || event_json == NULL) {
        return ESP_ERR_INVALID_STATE;
    }
    size_t length = strlen(event_json);
    const int sent = gateway_client_uses_usb() ?
        serial_gateway_send('T', event_json, length, pdMS_TO_TICKS(500)) :
        esp_websocket_client_send_text(s_client, event_json, length, pdMS_TO_TICKS(100));
    return sent == strlen(event_json) ? ESP_OK : ESP_FAIL;
}

esp_err_t gateway_client_send_camera_snapshot(const char *capture_id, const uint8_t *data, size_t length,
                                              unsigned width, unsigned height)
{
    if (!s_connected || data == NULL || length == 0 || length > 128 * 1024 ||
        capture_id == NULL || strlen(capture_id) != 32) {
        return ESP_ERR_INVALID_STATE;
    }
    char metadata[192];
    const int metadata_length = snprintf(metadata, sizeof(metadata),
        "{\"event\":\"camera.snapshot\",\"size\":%u,\"width\":%u,\"height\":%u,\"capture_id\":\"%.32s\"}",
        (unsigned)length, width, height, capture_id);
    if (metadata_length <= 0 || metadata_length >= (int)sizeof(metadata) ||
        gateway_client_send_event(metadata) != ESP_OK) {
        return ESP_FAIL;
    }
    uint8_t *packet = heap_caps_malloc(length + 40, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (packet == NULL) return ESP_ERR_NO_MEM;
    memcpy(packet, "IBJPEG1\0", 8);
    memcpy(packet + 8, capture_id, 32);
    memcpy(packet + 40, data, length);
    const int sent = send_binary(packet, length + 40, pdMS_TO_TICKS(1000));
    free(packet);
    return sent == (int)(length + 40) ? ESP_OK : ESP_FAIL;
}

esp_err_t gateway_client_send_audio(const void *data, size_t length)
{
    if (!s_connected || !s_upload_enabled || data == NULL || length == 0) {
        return ESP_ERR_INVALID_STATE;
    }
    // A camera frame already on the half-duplex application channel must finish intact.
    const int sent = send_binary(data, length, pdMS_TO_TICKS(gateway_client_uses_usb() ? 3000 : 100));
    return sent == length ? ESP_OK : ESP_FAIL;
}
