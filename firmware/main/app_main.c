#include <stdbool.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "driver/gpio.h"
#include "esp_app_desc.h"
#include "esp_check.h"
#include "esp_event.h"
#include "esp_http_server.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_netif.h"
#include "esp_timer.h"
#include "esp_wifi.h"
#include "esp_eap_client.h"
#include "freertos/FreeRTOS.h"
#include "freertos/event_groups.h"
#include "freertos/queue.h"
#include "freertos/task.h"
#include "nvs_flash.h"

#include "board.h"
#include "audio_player.h"
#include "gateway_client.h"
#include "cJSON.h"
#include "usb_diag.h"
#include "app_state.h"
#include "ambient_capture.h"
#include "wake_vad.h"
#include "foreground_speech.h"
#include "network_config.h"
#include "wifi_scan_status.h"
#include "serial_gateway.h"

static const char *TAG = "icebreaker";

static atomic_int s_state = APP_STATE_BOOT;
static atomic_int s_last_fault = APP_STATE_BOOT;
static EventGroupHandle_t s_wifi_events;
static portMUX_TYPE s_scan_lock = portMUX_INITIALIZER_UNLOCKED;
static char s_nearby_ssid[33];
static unsigned s_scans, s_nearby_channel;
static int s_nearby_rssi;
// The Wi-Fi event loop owns all scan scheduling.
static unsigned s_missing_ap;
static bool s_scan_pending;
static int64_t s_scan_started;
static QueueHandle_t s_button_events;
static httpd_handle_t s_http_server;
static atomic_bool s_audio_stopped;
static atomic_bool s_capture_requested;
static atomic_bool s_capture_active;
static atomic_bool s_capture_cancelled;
static atomic_uint s_button_presses;
static atomic_uint s_selected_theme;
static atomic_bool s_hint_consent;
static const char *THEMES[] = {"travel", "film", "reading", "general"};
static atomic_uint s_silence_ms;
static int64_t s_last_hint_at;
static atomic_bool s_ambient_listening;
static atomic_uint s_ambient_upload_failures;
static atomic_uint s_wake_reads, s_wake_voice_chunks, s_wake_sent;
static atomic_uint s_playback_generation;
static portMUX_TYPE s_wake_level_lock = portMUX_INITIALIZER_UNLOCKED;
static struct { unsigned second, peak; } s_wake_levels[6];
static atomic_bool s_display_dirty = true;
static const char *state_name(app_state_t state);
const char *board_app_status(void) { return state_name(s_state); }
const char *board_last_fault(void) { return s_last_fault == APP_STATE_BOOT ? "" : state_name(s_last_fault); }

static void note_wake_level(unsigned level)
{
    unsigned now = (unsigned)(esp_timer_get_time() / 1000000);
    unsigned slot = now % 6;
    portENTER_CRITICAL(&s_wake_level_lock);
    if (s_wake_levels[slot].second != now || level > s_wake_levels[slot].peak)
        s_wake_levels[slot].peak = level;
    s_wake_levels[slot].second = now;
    portEXIT_CRITICAL(&s_wake_level_lock);
}

void board_wake_stats(unsigned *reads, unsigned *voice_chunks, unsigned *sent, unsigned *peak_rms)
{
    *reads = s_wake_reads;
    *voice_chunks = s_wake_voice_chunks;
    *sent = s_wake_sent;
    *peak_rms = 0;
    unsigned now = (unsigned)(esp_timer_get_time() / 1000000);
    portENTER_CRITICAL(&s_wake_level_lock);
    for (unsigned i = 0; i < 6; ++i)
        if (now - s_wake_levels[i].second < 6 && s_wake_levels[i].peak > *peak_rms)
            *peak_rms = s_wake_levels[i].peak;
    portEXIT_CRITICAL(&s_wake_level_lock);
}

static void refresh_display(void) { s_display_dirty = true; }

static void display_task(void *arg)
{
    (void)arg;
    unsigned failed_ticks = 0;
    while (true) {
        int observed = atomic_load(&s_state);
        if (app_turn_failed(observed) && gateway_client_online() && !s_capture_active && !audio_player_busy()) {
            if (++failed_ticks >= 40 && atomic_compare_exchange_strong(&s_state, &observed,
                    app_resting_state(gateway_client_activity_state()))) {
                failed_ticks = 0;
                refresh_display();
            }
        } else {
            failed_ticks = 0;
        }
        if (atomic_exchange(&s_display_dirty, false)) {
            uint16_t hint[81];
            const bool suggestion = gateway_client_copy_card(hint);
            const activity_state_t activity = gateway_client_activity_state();
            const bool active = activity == ACTIVITY_ACTIVE;
            bool standby = gateway_client_standby() && !s_capture_active &&
                           (s_state == APP_STATE_IDLE || s_state == APP_STATE_INTERRUPTED);
            const char *status = standby ? "standby" :
                                 activity == ACTIVITY_ENDED ? "ended" : state_name(s_state);
            char vision_note[96];
            gateway_client_vision_note(vision_note, sizeof(vision_note));
            board_display_hint(status, THEMES[s_selected_theme],
                               gateway_client_hints_enabled() || s_hint_consent, active,
                               active && s_state == APP_STATE_HOSTING ? hint : NULL,
                               suggestion, gateway_client_scene_note(), gateway_client_scene_feedback(),
                               standby ? gateway_client_standby_camera() : gateway_client_vision_enabled(),
                               s_ambient_listening, vision_note);
        }
        vTaskDelay(pdMS_TO_TICKS(50));
    }
}

static void camera_capture_callback(const char *capture_id, const uint8_t *data, size_t length,
                                    unsigned width, unsigned height)
{
    if (data == NULL || gateway_client_send_camera_snapshot(capture_id, data, length, width, height) != ESP_OK) {
        char response[160];
        snprintf(response, sizeof(response),
                 "{\"event\":\"camera.capture.error\",\"code\":\"%s\",\"capture_id\":\"%.32s\"}",
                 data == NULL ? usb_diag_capture_error() : "upload_failed", capture_id);
        gateway_client_send_event(response);
    }
}

static bool audio_chunk_has_voice(const int16_t *samples, size_t count)
{
    int64_t sum = 0;
    for (size_t i = 0; i < count; ++i) sum += samples[i];
    const int32_t mean = (int32_t)(sum / (int64_t)count);
    uint64_t energy = 0;
    for (size_t i = 0; i < count; ++i) {
        const int32_t centered = (int32_t)samples[i] - mean;
        energy += (uint64_t)((int64_t)centered * centered);
    }
    return energy / count > 450000;
}

static const char *state_name(app_state_t state)
{
    switch (state) {
    case APP_STATE_BOOT: return "boot";
    case APP_STATE_WIFI_CONNECTING: return "wifi_connecting";
    case APP_STATE_IDLE: return "idle";
    case APP_STATE_LISTENING: return "listening";
    case APP_STATE_THINKING: return "thinking";
    case APP_STATE_SPEAKING: return "speaking";
    case APP_STATE_INTERRUPTED: return "interrupted";
    case APP_STATE_ERROR: return "error";
    case APP_STATE_MIC_ERROR: return "mic_error";
    case APP_STATE_UPLOAD_ERROR: return "upload_error";
    case APP_STATE_DISCONNECTED: return "disconnected";
    case APP_STATE_PAUSED: return "paused";
    case APP_STATE_HOSTING: return "hosting";
    default: return "unknown";
    }
}

static void set_state(app_state_t state)
{
    if (app_turn_failed(state)) {
        s_last_fault = state;
        if (!gateway_client_online()) state = APP_STATE_DISCONNECTED;
    }
    const app_state_t previous = atomic_exchange(&s_state, state);
    if (previous == state) {
        return;
    }

    ESP_LOGI(TAG, "state: %s -> %s", state_name(previous), state_name(state));
    refresh_display();
}

static void player_event(audio_player_event_t event)
{
    if (event == AUDIO_PLAYER_STARTED) {
        ++s_playback_generation;
        gateway_client_playback_started();
        s_audio_stopped = false;
        set_state(APP_STATE_SPEAKING);
    } else {
        gateway_client_playback_finished();
        if (s_state == APP_STATE_SPEAKING)
            set_state(event == AUDIO_PLAYER_FINISHED ? app_resting_state(gateway_client_activity_state()) :
                      event == AUDIO_PLAYER_INTERRUPTED ? APP_STATE_INTERRUPTED : APP_STATE_ERROR);
    }
}

static void gateway_event(gateway_event_t event)
{
    if (event == GATEWAY_DISPLAY_CHANGED) {
        refresh_display();
    } else if (event == GATEWAY_ACTIVITY_CHANGED) {
        const activity_state_t activity = gateway_client_activity_state();
        const char *theme = gateway_client_activity_theme();
        s_hint_consent = gateway_client_hints_enabled();
        for (unsigned i = 0; i < 4; ++i) {
            if (strcmp(theme, THEMES[i]) == 0) s_selected_theme = i;
        }
        if (activity == ACTIVITY_PAUSED || activity == ACTIVITY_ENDED ||
            (!s_capture_active && !audio_player_busy())) {
            set_state(app_resting_state(activity));
            refresh_display();
        }
    } else if (event == GATEWAY_READY) {
        if (!s_capture_active && !audio_player_busy()) {
            set_state(APP_STATE_IDLE);
        }
        refresh_display();
    } else if (event == GATEWAY_THINKING) {
        if (!s_capture_requested) {
            set_state(APP_STATE_THINKING);
        }
    } else if (event == GATEWAY_IDLE) {
        if (!audio_player_busy() && !s_capture_requested) {
            set_state(app_resting_state(gateway_client_activity_state()));
        }
    } else {
        s_capture_cancelled = true;
        s_capture_requested = false;
        set_state(event == GATEWAY_INTERRUPTED ? APP_STATE_INTERRUPTED :
                  event == GATEWAY_DISCONNECTED ? APP_STATE_DISCONNECTED : APP_STATE_ERROR);
    }
}

static void stop_audio(void)
{
    const int64_t requested_at = esp_timer_get_time();

    s_capture_cancelled = true;
    s_capture_requested = false;
    usb_diag_cancel_capture();
    gateway_client_cancel();
    s_audio_stopped = true;
    set_state(APP_STATE_INTERRUPTED);
    gateway_client_send_event("{\"event\":\"session.interrupt\"}");

    ESP_LOGI(TAG, "audio stopped locally at %lld us", requested_at);
}

static esp_err_t activity_command(const char *action, const char *scene, const char *theme,
                                  bool hints_enabled)
{
    const bool stopping = strcmp(action, "pause") == 0 || strcmp(action, "end") == 0;
    if (!stopping && gateway_client_activity_pending()) return ESP_ERR_INVALID_STATE;
    if (strcmp(action, "start") == 0 && (s_capture_active || audio_player_busy()))
        return ESP_ERR_INVALID_STATE;
    if (stopping) {
        gateway_client_block_capture();
        stop_audio();
    }
    if (strcmp(action, "hints_on") == 0 || strcmp(action, "hints_off") == 0)
        return gateway_client_activity(action, scene, theme, false);
    return gateway_client_activity(action, scene, theme,
                                   strcmp(action, "start") == 0 ? hints_enabled : false);
}

static void capture_task(void *arg)
{
    enum { SAMPLE_RATE = 24000, CHUNK_MS = 100, TARGET_RATE = 16000 };
    const size_t frames = SAMPLE_RATE * CHUNK_MS / 1000;
    const size_t out_frames = frames * TARGET_RATE / SAMPLE_RATE;
    int16_t *pcm = calloc(frames, sizeof(int16_t));
    int16_t *downsampled = calloc(out_frames, sizeof(int16_t));
    ambient_capture_t *ambient = heap_caps_calloc(1, sizeof(*ambient),
                                                 MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (pcm == NULL || downsampled == NULL) {
        free(pcm);
        free(downsampled);
        free(ambient);
        vTaskDelete(NULL);
        return;
    }
    if (ambient == NULL) ESP_LOGE(TAG, "ambient capture buffer unavailable");

    size_t captured_frames = 0;
    bool first_manual_chunk = true;
    char ambient_id[33] = "";
    bool was_ambient = false;
    unsigned warmup_chunks = 0;
    unsigned interruption_chunks = 0;
    bool monitoring = false;
    unsigned wake_warmup = 0;
    unsigned preroll = 0, phrase_peak = 0;
    wake_vad_t wake_detector = {0};
    foreground_turn_t turn = {0};
    foreground_levels_t levels = {0};
    unsigned reference = 0;
    bool segment_confirmed = false;
    int64_t last_standby_read = 0;
    unsigned standby_playback_generation = 0;
    while (true) {
        if (!s_capture_active) {
            char current_id[33];
            bool reuse_read = false;
            if (gateway_client_standby_camera() || (gateway_client_vision_enabled() &&
                (s_state == APP_STATE_HOSTING || s_state == APP_STATE_INTERRUPTED || gateway_client_host_turn())))
                gateway_client_poll_scene();
            if (ambient && gateway_client_standby_listening()) {
                s_ambient_listening = false;
                was_ambient = false;
                if (!monitoring) {
                    monitoring = true;
                    wake_warmup = 8; // Drain speaker tail and calibrate room noise.
                    ambient_capture_reset(ambient);
                }
                if (board_read_audio(pcm, frames) != ESP_OK) {
                    monitoring = false;
                    vTaskDelay(pdMS_TO_TICKS(100));
                    continue;
                }
                last_standby_read = esp_timer_get_time();
                standby_playback_generation = s_playback_generation;
                if (s_capture_active) { monitoring = false; continue; }
                if (gateway_client_standby_listening()) {
                    ++s_wake_reads;
                    unsigned level;
                    bool voice = room_vad_detect(&wake_detector, pcm, frames, wake_warmup > 0,
                        ambient->active && ambient->voice_chunks >= AMBIENT_MIN_VOICE_CHUNKS, &level);
                    note_wake_level(level);
                    if (wake_warmup) { --wake_warmup; continue; }
                    if (voice) ++s_wake_voice_chunks;
                    for (size_t i = 0; i < out_frames; ++i) downsampled[i] = pcm[i * SAMPLE_RATE / TARGET_RATE];
                    bool continuing = ambient->chunks + 1 == AMBIENT_MAX_CHUNKS &&
                                      (voice || ambient->quiet_chunks + 1 < AMBIENT_QUIET_CHUNKS);
                    unsigned result = ambient_capture_push(ambient, downsampled, voice);
                    if (result & AMBIENT_STARTED) {
                        phrase_peak = 0;
                        levels.count = 0;
                        preroll = (unsigned)ambient->chunks - 1;
                    }
                    if (voice) {
                        foreground_add(&levels, level);
                        if (level > phrase_peak) phrase_peak = level;
                    }
                    if (result & AMBIENT_READY) {
                        size_t captured = ambient->chunks;
                        if (!continuing && ambient->quiet_chunks >= AMBIENT_QUIET_CHUNKS) captured += 5;
                        if (gateway_client_report_voice(ambient->pcm,
                                captured * AMBIENT_CHUNK_SAMPLES * sizeof(int16_t),
                                (ambient->chunks - preroll) * CHUNK_MS, ambient->voice_chunks * CHUNK_MS,
                                phrase_peak, foreground_reference(&levels), continuing) == ESP_OK)
                            ++s_wake_sent;
                        ambient_capture_reset(ambient);
                    }
                    continue;
                }
                // The desk opened while this 100 ms DMA read was in flight.
                // Consume it below as the first active block when still current.
                reuse_read = gateway_client_automatic_activity() && !audio_player_busy();
                if (!reuse_read) { monitoring = false; continue; }
            }
            monitoring = false;
            if (audio_player_busy() && gateway_client_monitor_playback() &&
                gateway_client_activity_capture_id(current_id)) {
                // Drain RX continuously. Only evaluate whole blocks acquired inside
                // a natural, echo-drained pause in this particular host turn.
                was_ambient = false;
                s_ambient_listening = false;
                const unsigned window = audio_player_listen_window();
                bool in_window = board_read_audio(pcm, frames) == ESP_OK && window &&
                                 window == audio_player_listen_window();
                unsigned level;
                bool detected = in_window && (gateway_client_automatic_activity() ?
                    room_vad_detect(&wake_detector, pcm, frames, false, interruption_chunks > 0, &level) &&
                    level * 100 >= reference * 45 : audio_chunk_has_voice(pcm, frames));
                if (detected) {
                    if (++interruption_chunks >= 2) {
                        gateway_client_barge_in(current_id, window);
                        interruption_chunks = 0;
                    }
                } else {
                    interruption_chunks = 0;
                }
                continue;
            }
            interruption_chunks = 0;
            if (ambient != NULL && !audio_player_busy() &&
                (s_state == APP_STATE_HOSTING || s_state == APP_STATE_INTERRUPTED ||
                 (s_state == APP_STATE_THINKING && gateway_client_host_turn())) &&
                gateway_client_activity_capture_id(current_id)) {
                if (!was_ambient || strcmp(current_id, ambient_id) != 0) {
                    ambient_capture_reset(ambient);
                    bool fresh_standby = strcmp(current_id, ambient_id) && gateway_client_automatic_activity() &&
                        last_standby_read && esp_timer_get_time() - last_standby_read <= 350000 &&
                        standby_playback_generation == s_playback_generation;
                    warmup_chunks = fresh_standby ? 0 : 3;
                    last_standby_read = 0;
                    if (strcmp(current_id, ambient_id)) reference = gateway_client_foreground_reference();
                    turn = (foreground_turn_t){0};
                    segment_confirmed = false;
                    s_silence_ms = 0;
                    if (strcmp(current_id, ambient_id) != 0) s_last_hint_at = 0;
                    memcpy(ambient_id, current_id, sizeof(ambient_id));
                    was_ambient = true;
                    if (!gateway_client_host_turn()) set_state(APP_STATE_HOSTING);
                }
                if (!reuse_read && board_read_audio(pcm, frames) != ESP_OK) {
                    s_ambient_listening = false;
                    ambient_capture_reset(ambient);
                    was_ambient = false;
                    vTaskDelay(pdMS_TO_TICKS(100));
                    continue;
                }
                if (s_capture_active || audio_player_busy() ||
                    (s_state != APP_STATE_HOSTING && !gateway_client_host_turn()) ||
                    !gateway_client_activity_capture_id(current_id) ||
                    strcmp(current_id, ambient_id) != 0) {
                    s_ambient_listening = false;
                    continue;
                }
                if (warmup_chunks > 0) { warmup_chunks--; continue; }
                if (!atomic_exchange(&s_ambient_listening, true)) refresh_display();
                bool automatic = gateway_client_automatic_activity();
                unsigned level;
                bool voice = audio_chunk_has_voice(pcm, frames);
                bool new_speaker_turn = false;
                if (automatic) {
                    bool room_voice = room_vad_detect(&wake_detector, pcm, frames, false, turn.onset.speaking, &level);
                    new_speaker_turn = foreground_update(&turn, room_voice, level, reference, &voice);
                }
                if (voice && (!automatic || turn.onset.speaking)) gateway_client_note_voice();
                for (size_t i = 0; i < out_frames; ++i) {
                    downsampled[i] = pcm[(i * SAMPLE_RATE) / TARGET_RATE];
                }
                bool cut = ambient->chunks + 1 == AMBIENT_MAX_CHUNKS &&
                    (voice || ambient->quiet_chunks + 1 < AMBIENT_QUIET_CHUNKS);
                const unsigned result = ambient_capture_push(ambient, downsampled, voice);
                if (automatic) {
                    if (result & AMBIENT_STARTED) {
                        segment_confirmed = turn.onset.speaking;
                        levels.count = 0;
                    }
                    if (voice) foreground_add(&levels, level);
                    if (new_speaker_turn) segment_confirmed = true;
                }
                if (new_speaker_turn || (!automatic && (result & AMBIENT_STARTED))) {
                    gateway_client_ambient_speech(ambient_id);
                    refresh_display();
                }
                if (voice) s_silence_ms = 0;
                else if (s_silence_ms < 25000) s_silence_ms += CHUNK_MS;
                // A partial contains the whole prefix of the current utterance; a final replaces it.
                bool eligible = !automatic || segment_confirmed;
                bool partial = eligible && gateway_client_periodic_asr() && !(result & AMBIENT_READY) && ambient->active &&
                    ambient->voice_chunks >= AMBIENT_MIN_VOICE_CHUNKS && ambient->chunks % 20 == 0;
                if ((result & AMBIENT_READY) || partial) {
                    size_t chunks = ambient->chunks;
                    // Include the first 500 ms below threshold at a natural
                    // boundary to preserve quietly pronounced word endings.
                    if (automatic && !partial && !cut && ambient->quiet_chunks >= AMBIENT_QUIET_CHUNKS)
                        chunks += 5;
                    if (eligible && gateway_client_send_ambient(ambient_id, ambient->pcm,
                        chunks * AMBIENT_CHUNK_SAMPLES * sizeof(int16_t), partial, cut) != ESP_OK) {
                        s_ambient_upload_failures++;
                        ESP_LOGW(TAG, "ambient segment upload failed");
                    }
                    if (!partial) {
                        if (automatic && eligible && !reference) reference = foreground_reference(&levels);
                        ambient_capture_reset(ambient);
                    }
                }
                const int64_t now = esp_timer_get_time();
                if (!gateway_client_host_turn() && gateway_client_hints_enabled() && s_silence_ms >= 25000 &&
                    (s_last_hint_at == 0 || now - s_last_hint_at >= 60000000LL) &&
                    gateway_client_hint_request((uint32_t)s_silence_ms) == ESP_OK) {
                    s_last_hint_at = now;
                    s_silence_ms = 0;
                }
            } else {
                s_ambient_listening = false;
                if (was_ambient) ambient_capture_reset(ambient);
                was_ambient = false;
                s_silence_ms = 0;
                vTaskDelay(pdMS_TO_TICKS(30));
            }
            continue;
        }
        s_ambient_listening = false;
        monitoring = false;
        if (was_ambient) ambient_capture_reset(ambient);
        was_ambient = false;
        if (!s_capture_requested) {
            // Only this task sends audio.end, after the final read/send has returned.
            if (!s_capture_cancelled) {
                set_state(APP_STATE_THINKING);
                if (gateway_client_end_audio() != ESP_OK) {
                    gateway_client_cancel();
                    set_state(APP_STATE_UPLOAD_ERROR);
                }
            }
            captured_frames = 0;
            first_manual_chunk = true;
            s_capture_active = false;
            continue;
        }
        if (board_read_audio(pcm, frames) != ESP_OK) {
            if (s_capture_cancelled) {
                continue;
            }
            ESP_LOGW(TAG, "audio capture failed");
            stop_audio();
            set_state(APP_STATE_MIC_ERROR);
            continue;
        }
        if (s_capture_cancelled) {
            continue;
        }
        // RX shares the duplex codec with playback. Discard the first 100 ms
        // read of each K0 turn so pre-press DMA samples cannot enter the upload.
        if (first_manual_chunk) {
            first_manual_chunk = false;
            continue;
        }
        // Gateway and SenseVoice run at 16 kHz; the board codec runs at 24 kHz.
        for (size_t i = 0; i < out_frames; ++i) {
            const size_t src = (i * SAMPLE_RATE) / TARGET_RATE;
            downsampled[i] = pcm[src < frames ? src : frames - 1];
        }
        if (gateway_client_send_audio(downsampled, out_frames * sizeof(int16_t)) != ESP_OK) {
            if (s_capture_cancelled) {
                continue;
            }
            ESP_LOGW(TAG, "audio send failed");
            stop_audio();
            set_state(APP_STATE_UPLOAD_ERROR);
            continue;
        }
        captured_frames += frames;
        if (captured_frames >= SAMPLE_RATE * 30) {
            s_capture_requested = false;
        }
        // I2S read already waits for one frame; do not add another 100 ms delay.
    }
}

static void IRAM_ATTR button_isr(void *arg)
{
    const uint32_t event = 1;
    BaseType_t higher_priority_task_woken = pdFALSE;
    xQueueSendFromISR(s_button_events, &event, &higher_priority_task_woken);
    if (higher_priority_task_woken == pdTRUE) {
        portYIELD_FROM_ISR();
    }
}

static void button_task(void *arg)
{
    uint32_t event;
    TickType_t last_trigger[7] = {0};
    while (xQueueReceive(s_button_events, &event, portMAX_DELAY) == pdTRUE) {
        if (event < 1 || event >= sizeof(last_trigger) / sizeof(last_trigger[0])) continue;
        vTaskDelay(pdMS_TO_TICKS(40));
        const TickType_t now = xTaskGetTickCount();
        if (last_trigger[event] != 0 && (now - last_trigger[event]) < pdMS_TO_TICKS(500)) {
            continue;
        }
        last_trigger[event] = now;
        if (event == 6) {
            if (gateway_client_standby()) gateway_client_toggle_standby_camera();
            else gateway_client_set_vision(!gateway_client_vision_enabled());
            refresh_display();
            continue;
        }
        if (event == 5) {
            const activity_state_t activity = gateway_client_activity_state();
            if (activity == ACTIVITY_ACTIVE || activity == ACTIVITY_PAUSED) {
                activity_command(activity == ACTIVITY_PAUSED ? "resume" : "pause", NULL, NULL, false);
            } else if (!s_capture_active && !audio_player_busy()) {
#ifndef ICEBREAKER_TEXT_UI_TEST
                gateway_client_request_scene();
#endif
            }
            refresh_display();
            continue;
        }
        if (event == 4) {
            const bool enabled = gateway_client_activity_state() == ACTIVITY_ACTIVE ||
                                 gateway_client_activity_state() == ACTIVITY_PAUSED
                                     ? !gateway_client_hints_enabled() : !s_hint_consent;
            const activity_state_t activity = gateway_client_activity_state();
            if (activity == ACTIVITY_ACTIVE || activity == ACTIVITY_PAUSED) {
                if (gateway_client_activity(enabled ? "hints_on" : "hints_off", NULL, NULL, enabled) != ESP_OK)
                    ESP_LOGW(TAG, "hint permission update failed");
            } else {
#ifdef ICEBREAKER_TEXT_UI_TEST
                s_hint_consent = enabled;
#else
                gateway_client_cycle_scene();
#endif
                refresh_display();
            }
            continue;
        }
        if (event == 2) {
            const activity_state_t activity = gateway_client_activity_state();
            if (gateway_client_hint_ready()) {
                gateway_client_hint_dismiss();
                gateway_client_send_event("{\"event\":\"hint.dismiss\"}");
                refresh_display();
                continue;
            }
#ifdef ICEBREAKER_TEXT_UI_TEST
            if (activity == ACTIVITY_ACTIVE) {
                gateway_client_hint_request(25000);
                continue;
            }
#endif
            if (activity == ACTIVITY_ACTIVE && !s_capture_active && !audio_player_busy() &&
                s_state == APP_STATE_HOSTING) {
                gateway_client_activity("next", NULL, NULL, false);
                continue;
            }
            if (!gateway_client_activity_pending() && activity != ACTIVITY_ACTIVE &&
                activity != ACTIVITY_PAUSED && !s_capture_active && !audio_player_busy()) {
                s_selected_theme = (s_selected_theme + 1) % 4;
                refresh_display();
            }
            continue;
        }
        if (event == 3) {
            const activity_state_t activity = gateway_client_activity_state();
            const char *action = activity == ACTIVITY_ACTIVE || activity == ACTIVITY_PAUSED ? "end" : "start";
            if (activity_command(action, gateway_client_selected_scene(), THEMES[s_selected_theme], s_hint_consent) != ESP_OK)
                ESP_LOGW(TAG, "activity command unavailable");
            continue;
        }
        s_button_presses++;
        if (gateway_client_cancel_scene()) {
            refresh_display();
            continue;
        }
        ESP_LOGI(TAG, "button pressed: state=%s capture=%s",
                 state_name(s_state), s_capture_requested ? "on" : "off");

        if (audio_player_busy() || s_state == APP_STATE_SPEAKING || s_state == APP_STATE_THINKING) {
            stop_audio();
            continue;
        }
        if (s_capture_requested) {
            s_capture_requested = false;
            ESP_LOGI(TAG, "capture ended");
            set_state(APP_STATE_THINKING);
        } else if (!s_capture_active) {
            s_capture_cancelled = false;
            s_silence_ms = 0;
            gateway_client_hint_dismiss();
            if (gateway_client_begin_turn() != ESP_OK) {
                ESP_LOGW(TAG, "Gateway is not connected; cannot start capture");
                continue;
            }
            s_capture_requested = true;
            s_capture_active = true;
            ESP_LOGI(TAG, "capture started");
            set_state(APP_STATE_LISTENING);
        }
    }
}

static void activity_buttons_task(void *arg)
{
    uint8_t previous = 0;
    TickType_t key1_started = 0;
    TickType_t key2_started = 0;
    TickType_t chord_started = 0;
    bool chord = false, chord_sent = false;
    bool key1_long_sent = false;
    while (true) {
        uint8_t buttons = 0;
        if (board_read_activity_buttons(&buttons) == ESP_OK) {
            const TickType_t now = xTaskGetTickCount();
            const bool key1_down = (buttons & (1u << 1)) != 0;
            const bool key2_down = (buttons & (1u << 2)) != 0;
            const bool key1_was_down = (previous & (1u << 1)) != 0;
            const bool key2_was_down = (previous & (1u << 2)) != 0;
            if (!chord && key1_down && key2_down && !key1_long_sent &&
                (gateway_client_activity_state() == ACTIVITY_ACTIVE || gateway_client_standby())) {
                chord = true;
                chord_sent = false;
                chord_started = now;
            }
            if (chord) {
                if (!key1_down || !key2_down) chord_sent = true;
                if (!chord_sent && now - chord_started >= pdMS_TO_TICKS(1200)) {
                    const uint32_t event = 6;
                    xQueueSend(s_button_events, &event, 0);
                    chord_sent = true;
                }
                if (!key1_down && !key2_down) { chord = false; key1_long_sent = false; }
                previous = buttons;
                vTaskDelay(pdMS_TO_TICKS(30));
                continue;
            }
            if (key1_down && !key1_was_down) {
                key1_started = now;
                key1_long_sent = false;
            } else if (key1_down && !key1_long_sent &&
                       now - key1_started >= pdMS_TO_TICKS(800)) {
                const uint32_t event = 4;
                xQueueSend(s_button_events, &event, 0);
                key1_long_sent = true;
            } else if (!key1_down && key1_was_down) {
                if (!key1_long_sent) {
                    const uint32_t event = 2;
                    xQueueSend(s_button_events, &event, 0);
                }
                key1_started = 0;
            }
            if (key2_down && !key2_was_down) {
                key2_started = now;
            } else if (!key2_down && key2_was_down) {
                const uint32_t event = now - key2_started >= pdMS_TO_TICKS(800) ? 5 : 3;
                xQueueSend(s_button_events, &event, 0);
            }
            previous = buttons;
        }
        vTaskDelay(pdMS_TO_TICKS(30));
    }
}

static esp_err_t button_init(void)
{
    s_button_events = xQueueCreate(4, sizeof(uint32_t));
    if (s_button_events == NULL) {
        return ESP_ERR_NO_MEM;
    }

#if CONFIG_ICEBREAKER_BUTTON_GPIO >= 0
    gpio_config_t config = {
        .pin_bit_mask = 1ULL << CONFIG_ICEBREAKER_BUTTON_GPIO,
        .mode = GPIO_MODE_INPUT,
        .pull_up_en = GPIO_PULLUP_ENABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_NEGEDGE,
    };
    ESP_ERROR_CHECK(gpio_config(&config));
    ESP_ERROR_CHECK(gpio_install_isr_service(0));
    ESP_ERROR_CHECK(gpio_isr_handler_add(CONFIG_ICEBREAKER_BUTTON_GPIO, button_isr, NULL));
    ESP_LOGI(TAG, "interrupt button enabled on GPIO %d", CONFIG_ICEBREAKER_BUTTON_GPIO);
#else
    ESP_LOGW(TAG, "interrupt button disabled; set ICEBREAKER_BUTTON_GPIO after pin confirmation");
#endif

    xTaskCreate(button_task, "button_task", 3072, NULL, 10, NULL);
#ifndef ICEBREAKER_TEXT_UI_TEST
    xTaskCreate(capture_task, "capture_task", 4096, NULL, 8, NULL);
#else
    (void)capture_task;
    ESP_LOGW(TAG, "TEXT UI TEST: capture task disabled, no microphone reads/uploads");
#endif
    xTaskCreate(activity_buttons_task, "activity_keys", 3072, NULL, 5, NULL);
    xTaskCreate(display_task, "display", 4096, NULL, 4, NULL);
    return ESP_OK;
}

static esp_err_t health_handler(httpd_req_t *request)
{
#ifdef ICEBREAKER_TEXT_UI_TEST
    const char *mode = "text_ui_test";
#else
    const char *mode = "normal";
#endif
    char response[512];
    snprintf(response, sizeof(response),
             "{\"ok\":true,\"firmware_mode\":\"%s\",\"elf_sha256_prefix\":\"%.32s\","
             "\"mic_reads\":%u,\"selected_theme\":\"%s\",\"state\":\"%s\",\"audio_stopped\":%s,"
             "\"capture_active\":%s,\"capture_requested\":%s,"
             "\"ambient_listening\":%s,\"ambient_segments_sent\":%u,"
             "\"ambient_upload_failures\":%u,\"button_presses\":%u,\"uptime_ms\":%lld}\n",
             mode, esp_app_get_elf_sha256_str(), board_mic_reads(), THEMES[s_selected_theme],
             state_name(s_state), s_audio_stopped ? "true" : "false",
             s_capture_active ? "true" : "false", s_capture_requested ? "true" : "false",
             s_ambient_listening ? "true" : "false", gateway_client_ambient_sent(),
             (unsigned)s_ambient_upload_failures + gateway_client_upload_failures(),
             (unsigned)s_button_presses, esp_timer_get_time() / 1000);
    httpd_resp_set_type(request, "application/json");
    return httpd_resp_sendstr(request, response);
}

static esp_err_t button_handler(httpd_req_t *request)
{
    // Trusted-LAN diagnostic: exercise exactly the same queue/task as GPIO K0.
    uint32_t event = 1;
    char query[32], key[4];
    if (httpd_req_get_url_query_str(request, query, sizeof(query)) == ESP_OK &&
        httpd_query_key_value(query, "key", key, sizeof(key)) == ESP_OK) {
        if (strcmp(key, "0") == 0) event = 1;
        else if (strcmp(key, "1") == 0) event = 2;
        else if (strcmp(key, "2") == 0) event = 3;
        else return httpd_resp_send_err(request, HTTPD_400_BAD_REQUEST, "Invalid key");
    }
    if (xQueueSend(s_button_events, &event, 0) != pdTRUE) {
        return httpd_resp_send_err(request, HTTPD_500_INTERNAL_SERVER_ERROR, "Button queue full");
    }
    httpd_resp_set_type(request, "application/json");
    return httpd_resp_sendstr(request, "{\"ok\":true,\"queued\":true}\n");
}

static esp_err_t activity_handler(httpd_req_t *request)
{
    httpd_resp_set_type(request, "application/json");
    if (request->method == HTTP_GET) {
        char response[320];
        const int length = gateway_client_activity_stats(response, sizeof(response));
        return httpd_resp_send(request, response, length);
    }
    if (request->content_len <= 0 || request->content_len >= 256)
        return httpd_resp_send_err(request, HTTPD_400_BAD_REQUEST, "Invalid activity request");
    char body[256];
    size_t received = 0;
    while (received < request->content_len) {
        const int count = httpd_req_recv(request, body + received, request->content_len - received);
        if (count <= 0) return ESP_FAIL;
        received += count;
    }
    body[received] = '\0';
    cJSON *root = cJSON_Parse(body);
    const cJSON *action = cJSON_GetObjectItemCaseSensitive(root, "action");
    const cJSON *scene = cJSON_GetObjectItemCaseSensitive(root, "scene");
    const cJSON *theme = cJSON_GetObjectItemCaseSensitive(root, "theme");
    const cJSON *consent = cJSON_GetObjectItemCaseSensitive(root, "consent");
    esp_err_t result = ESP_ERR_INVALID_ARG;
    if (cJSON_IsString(action) && (strcmp(action->valuestring, "start") != 0 || cJSON_IsTrue(consent))) {
        const cJSON *hints = cJSON_GetObjectItemCaseSensitive(root, "hints_enabled");
        result = activity_command(action->valuestring,
            cJSON_IsString(scene) ? scene->valuestring : "social",
            cJSON_IsString(theme) ? theme->valuestring : THEMES[s_selected_theme],
            cJSON_IsTrue(hints));
    }
    cJSON_Delete(root);
    if (result != ESP_OK)
        return httpd_resp_send_err(request, HTTPD_400_BAD_REQUEST, "Invalid consent, selection, or device busy");
    return httpd_resp_sendstr(request, "{\"ok\":true,\"pending\":true}\n");
}

static esp_err_t interrupt_handler(httpd_req_t *request)
{
    stop_audio();
    httpd_resp_set_type(request, "application/json");
    return httpd_resp_sendstr(request, "{\"ok\":true,\"state\":\"interrupted\"}\n");
}

static esp_err_t tone_handler(httpd_req_t *request)
{
    if (s_capture_active || s_state == APP_STATE_THINKING || audio_player_busy()) {
        return httpd_resp_send_err(request, HTTPD_400_BAD_REQUEST, "Device is busy");
    }
    enum { FRAMES = 24000 * 3 };
    int16_t *pcm = malloc(FRAMES * sizeof(int16_t));
    if (pcm == NULL) {
        return httpd_resp_send_err(request, HTTPD_500_INTERNAL_SERVER_ERROR, "No PCM buffer");
    }
    for (size_t i = 0; i < FRAMES; ++i) {
        pcm[i] = i % 24 < 12 ? 8000 : -8000;
    }
    if (audio_player_submit((uint8_t *)pcm, FRAMES * sizeof(int16_t)) != ESP_OK) {
        free(pcm);
        return httpd_resp_send_err(request, HTTPD_500_INTERNAL_SERVER_ERROR, "Player busy");
    }
    httpd_resp_set_type(request, "application/json");
    return httpd_resp_sendstr(request, "{\"ok\":true,\"queued\":true,\"tone\":\"1000Hz 3000ms\"}\n");
}

static esp_err_t stats_handler(httpd_req_t *request)
{
    char response[1024];
    const int length = gateway_client_stats(response, sizeof(response));
    httpd_resp_set_type(request, "application/json");
    return httpd_resp_send(request, response, length);
}

static esp_err_t play_handler(httpd_req_t *request)
{
    // Development-only input: raw PCM16LE, 24 kHz, mono, at most five seconds.
    if (request->content_len <= 0 || request->content_len > 24000 * 2 * 5 ||
        request->content_len % sizeof(int16_t) != 0) {
        return httpd_resp_send_err(request, HTTPD_400_BAD_REQUEST, "Invalid PCM length");
    }
    if (s_capture_active || s_state == APP_STATE_THINKING || audio_player_busy()) {
        return httpd_resp_send_err(request, HTTPD_400_BAD_REQUEST, "Device is busy");
    }
    int16_t *pcm = malloc(request->content_len);
    if (pcm == NULL) {
        return httpd_resp_send_err(request, HTTPD_500_INTERNAL_SERVER_ERROR, "No PCM buffer");
    }
    size_t received = 0;
    while (received < request->content_len) {
        const int count = httpd_req_recv(request, (char *)pcm + received,
                                        request->content_len - received);
        if (count <= 0) {
            free(pcm);
            return ESP_FAIL;
        }
        received += count;
    }
    const esp_err_t result = audio_player_submit((uint8_t *)pcm, received);
    if (result != ESP_OK) {
        free(pcm);
        return httpd_resp_send_err(request, HTTPD_500_INTERNAL_SERVER_ERROR, "Player busy");
    }
    httpd_resp_set_type(request, "application/json");
    return httpd_resp_sendstr(request, "{\"ok\":true,\"queued\":true,\"sample_rate\":24000,\"channels\":1}\n");
}

static esp_err_t http_server_start(void)
{
    if (s_http_server != NULL) {
        return ESP_OK;
    }

    httpd_config_t config = HTTPD_DEFAULT_CONFIG();
    config.server_port = CONFIG_ICEBREAKER_HTTP_PORT;

    ESP_RETURN_ON_ERROR(httpd_start(&s_http_server, &config), TAG, "start HTTP server failed");

    const httpd_uri_t health_uri = {
        .uri = "/health",
        .method = HTTP_GET,
        .handler = health_handler,
    };
    const httpd_uri_t interrupt_uri = {
        .uri = "/api/interrupt",
        .method = HTTP_POST,
        .handler = interrupt_handler,
    };
    const httpd_uri_t button_uri = {
        .uri = "/api/button",
        .method = HTTP_POST,
        .handler = button_handler,
    };
    const httpd_uri_t tone_uri = {
        .uri = "/api/tone",
        .method = HTTP_POST,
        .handler = tone_handler,
    };
    const httpd_uri_t stats_uri = {
        .uri = "/api/stats",
        .method = HTTP_GET,
        .handler = stats_handler,
    };
    const httpd_uri_t play_uri = {
        .uri = "/api/play",
        .method = HTTP_POST,
        .handler = play_handler,
    };
    ESP_ERROR_CHECK(httpd_register_uri_handler(s_http_server, &health_uri));
    ESP_ERROR_CHECK(httpd_register_uri_handler(s_http_server, &interrupt_uri));
    ESP_ERROR_CHECK(httpd_register_uri_handler(s_http_server, &button_uri));
    ESP_ERROR_CHECK(httpd_register_uri_handler(s_http_server, &tone_uri));
    ESP_ERROR_CHECK(httpd_register_uri_handler(s_http_server, &stats_uri));
    ESP_ERROR_CHECK(httpd_register_uri_handler(s_http_server, &play_uri));
    const httpd_uri_t activity_get_uri = {.uri = "/api/activity", .method = HTTP_GET, .handler = activity_handler};
    const httpd_uri_t activity_post_uri = {.uri = "/api/activity", .method = HTTP_POST, .handler = activity_handler};
    ESP_ERROR_CHECK(httpd_register_uri_handler(s_http_server, &activity_get_uri));
    ESP_ERROR_CHECK(httpd_register_uri_handler(s_http_server, &activity_post_uri));
    ESP_LOGI(TAG, "HTTP server listening on port %d", CONFIG_ICEBREAKER_HTTP_PORT);
    return ESP_OK;
}

unsigned wifi_scan_status(char nearby[33], int *rssi, unsigned *channel)
{
    portENTER_CRITICAL(&s_scan_lock);
    memcpy(nearby, s_nearby_ssid, sizeof(s_nearby_ssid));
    *rssi = s_nearby_rssi;
    *channel = s_nearby_channel;
    unsigned count = s_scans;
    portEXIT_CRITICAL(&s_scan_lock);
    return count;
}

static void finish_hotspot_scan(void)
{
    char match[33] = "";
    int best = 0, signal = -128;
    unsigned channel = 0;
    wifi_ap_record_t ap;
    uint16_t count = 0;
    esp_wifi_scan_get_ap_num(&count);
    for (uint16_t i = 0; i < count && esp_wifi_scan_get_ap_record(&ap) == ESP_OK; ++i) {
        ap.ssid[sizeof(ap.ssid) - 1] = 0;
        int score = wifi_candidate_score((const char *)ap.ssid, ICEBREAKER_WIFI_SSID);
        if (score > 0 && (score > best || (score == best && ap.rssi > signal))) {
            best = score;
            signal = ap.rssi;
            channel = ap.primary;
            strlcpy(match, (const char *)ap.ssid, sizeof(match));
        }
    }
    esp_wifi_clear_ap_list();
    portENTER_CRITICAL(&s_scan_lock);
    memcpy(s_nearby_ssid, match, sizeof(match));
    s_nearby_rssi = best ? signal : 0;
    s_nearby_channel = channel;
    ++s_scans;
    portEXIT_CRITICAL(&s_scan_lock);
}

static void wifi_event_handler(void *arg, esp_event_base_t event_base, int32_t event_id, void *event_data)
{
    (void)arg;

    if (event_base == WIFI_EVENT && event_id == WIFI_EVENT_STA_START) {
        esp_wifi_connect();
        return;
    }

    if (event_base == WIFI_EVENT && event_id == WIFI_EVENT_STA_DISCONNECTED) {
        unsigned reason = ((wifi_event_sta_disconnected_t *)event_data)->reason;
        serial_gateway_wifi_reason(reason);
        if (!gateway_client_uses_usb()) {
            usb_diag_cancel_capture();
            s_capture_cancelled = true;
            s_capture_requested = false;
            gateway_client_cancel();
            set_state(APP_STATE_WIFI_CONNECTING);
        }
        xEventGroupClearBits(s_wifi_events, BIT0);
        s_missing_ap = reason == WIFI_REASON_NO_AP_FOUND ? s_missing_ap + 1 : 0;
        if (s_scan_pending) return;
        int64_t now = esp_timer_get_time();
        if (s_missing_ap >= 3 && (!s_scan_started || now - s_scan_started >= 30000000)) {
            s_scan_started = now;
            s_scan_pending = esp_wifi_scan_start(NULL, false) == ESP_OK;
            if (s_scan_pending) return;
        }
        esp_wifi_connect();
        ESP_LOGW(TAG, "Wi-Fi disconnected (reason %u); retrying", reason);
        return;
    }

    if (event_base == WIFI_EVENT && event_id == WIFI_EVENT_SCAN_DONE && s_scan_pending) {
        s_scan_pending = false;
        finish_hotspot_scan();
        esp_wifi_connect();
        return;
    }

    if (event_base == IP_EVENT && event_id == IP_EVENT_STA_GOT_IP) {
        s_missing_ap = 0;
        xEventGroupSetBits(s_wifi_events, BIT0);
        serial_gateway_wifi_reason(0);
        if (!gateway_client_uses_usb()) set_state(APP_STATE_IDLE);
        http_server_start();
        const ip_event_got_ip_t *event = event_data;
        ESP_LOGI(TAG, "Device HTTP: http://" IPSTR ":%d", IP2STR(&event->ip_info.ip), CONFIG_ICEBREAKER_HTTP_PORT);
    }
}

static esp_err_t wifi_init(void)
{
    s_wifi_events = xEventGroupCreate();
    if (s_wifi_events == NULL) {
        return ESP_ERR_NO_MEM;
    }

    ESP_ERROR_CHECK(esp_netif_init());
    ESP_ERROR_CHECK(esp_event_loop_create_default());
    esp_netif_create_default_wifi_sta();

    wifi_init_config_t config = WIFI_INIT_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_wifi_init(&config));
    ESP_ERROR_CHECK(esp_event_handler_register(WIFI_EVENT, ESP_EVENT_ANY_ID, &wifi_event_handler, NULL));
    ESP_ERROR_CHECK(esp_event_handler_register(IP_EVENT, IP_EVENT_STA_GOT_IP, &wifi_event_handler, NULL));

    wifi_config_t wifi_config = { 0 };
    _Static_assert(sizeof(ICEBREAKER_WIFI_SSID) - 1 <= sizeof(wifi_config.sta.ssid), "SSID too long");
    _Static_assert(sizeof(ICEBREAKER_WIFI_PASSWORD) - 1 <= sizeof(wifi_config.sta.password), "password too long");
    memcpy(wifi_config.sta.ssid, ICEBREAKER_WIFI_SSID, sizeof(ICEBREAKER_WIFI_SSID) - 1);
    memcpy(wifi_config.sta.password, ICEBREAKER_WIFI_PASSWORD, sizeof(ICEBREAKER_WIFI_PASSWORD) - 1);
    wifi_config.sta.threshold.authmode = WIFI_AUTH_OPEN;

#ifdef ICEBREAKER_USE_ENTERPRISE
    ESP_ERROR_CHECK(esp_eap_client_set_username(
        (const unsigned char *)CONFIG_ICEBREAKER_WIFI_USERNAME,
        strlen(CONFIG_ICEBREAKER_WIFI_USERNAME)));
    ESP_ERROR_CHECK(esp_eap_client_set_password(
        (const unsigned char *)CONFIG_ICEBREAKER_WIFI_PASSWORD,
        strlen(CONFIG_ICEBREAKER_WIFI_PASSWORD)));
    if (CONFIG_ICEBREAKER_WIFI_IDENTITY[0] != '\0') {
        ESP_ERROR_CHECK(esp_eap_client_set_identity(
            (const unsigned char *)CONFIG_ICEBREAKER_WIFI_IDENTITY,
            strlen(CONFIG_ICEBREAKER_WIFI_IDENTITY)));
    }
    ESP_ERROR_CHECK(esp_wifi_sta_enterprise_enable());
#else
    if (ICEBREAKER_WIFI_PASSWORD[0] != '\0') wifi_config.sta.threshold.authmode = WIFI_AUTH_WPA_PSK;
#endif

    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_STA));
    ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_STA, &wifi_config));
    ESP_ERROR_CHECK(esp_wifi_start());
    set_state(APP_STATE_WIFI_CONNECTING);
    return ESP_OK;
}

void app_main(void)
{
    esp_err_t nvs_result = nvs_flash_init();
    if (nvs_result == ESP_ERR_NVS_NO_FREE_PAGES || nvs_result == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_ERROR_CHECK(nvs_flash_erase());
        nvs_result = nvs_flash_init();
    }
    ESP_ERROR_CHECK(nvs_result);
    gateway_client_load_camera_preference();

    ESP_ERROR_CHECK(board_init());
    ESP_ERROR_CHECK(usb_diag_start(camera_capture_callback));
    board_display_status("boot", THEMES[s_selected_theme], s_hint_consent);
    ESP_ERROR_CHECK(audio_player_init(player_event));
    ESP_ERROR_CHECK(button_init());

    set_state(APP_STATE_BOOT);
    const bool wifi_enabled = ICEBREAKER_WIFI_SSID[0] != '\0';
    if (wifi_enabled) {
        ESP_ERROR_CHECK(wifi_init());
    } else {
        set_state(APP_STATE_IDLE);
    }
    if (gateway_client_uses_usb() || wifi_enabled) {
        ESP_ERROR_CHECK(gateway_client_start(gateway_event));
    }

    ESP_LOGI(TAG, "standalone ESP-IDF firmware ready");
    ESP_LOGI(TAG, "no OpenVela dependency is present in this build");
}
