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
#include "esp_system.h"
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
#include "device_config.h"
#include "gateway_client.h"
#include "standalone_host.h"
#include "ice_emotion_link.h"
#include "cJSON.h"
#include "usb_diag.h"
#include "app_state.h"
#include "ambient_capture.h"

static const char *TAG = "icebreaker";

static atomic_int s_state = APP_STATE_BOOT;
static EventGroupHandle_t s_wifi_events;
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
static atomic_bool s_display_dirty = true;
static const char *state_name(app_state_t state);

static void refresh_display(void) { s_display_dirty = true; }

static void display_task(void *arg)
{
    (void)arg;
    while (true) {
        if (atomic_exchange(&s_display_dirty, false)) {
            uint16_t hint[81];
            const bool suggestion = gateway_client_copy_card(hint);
            const bool active = gateway_client_activity_state() == ACTIVITY_ACTIVE;
            board_display_hint(state_name(s_state), THEMES[s_selected_theme],
                               gateway_client_hints_enabled() || s_hint_consent, active,
                               active && s_state == APP_STATE_HOSTING ? hint : NULL,
                               suggestion, gateway_client_scene_note(), gateway_client_scene_feedback(),
                               gateway_client_vision_enabled(), s_ambient_listening);
        }
        vTaskDelay(pdMS_TO_TICKS(50));
    }
}

static void camera_capture_callback(const char *capture_id, const uint8_t *data, size_t length,
                                    unsigned width, unsigned height)
{
    if (device_config_is_standalone()) {
        gateway_client_send_camera_snapshot(capture_id, data, length, width, height);
        return;
    }
    if (data == NULL || gateway_client_send_camera_snapshot(capture_id, data, length, width, height) != ESP_OK) {
        char response[160];
        snprintf(response, sizeof(response),
                 "{\"event\":\"camera.capture.error\",\"code\":\"%s\",\"capture_id\":\"%.32s\"}",
                 data == NULL ? "capture_failed" : "upload_failed", capture_id);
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
    case APP_STATE_PAUSED: return "paused";
    case APP_STATE_HOSTING: return "hosting";
    default: return "unknown";
    }
}

static void set_state(app_state_t state)
{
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
        gateway_client_playback_started();
        s_audio_stopped = false;
        set_state(APP_STATE_SPEAKING);
    } else if (s_state == APP_STATE_SPEAKING) {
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
        set_state(event == GATEWAY_INTERRUPTED ? APP_STATE_INTERRUPTED : APP_STATE_ERROR);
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
    while (true) {
        if (!s_capture_active) {
            char current_id[33];
            if (ambient != NULL && !audio_player_busy() &&
                (s_state == APP_STATE_HOSTING || s_state == APP_STATE_INTERRUPTED ||
                 (s_state == APP_STATE_THINKING && gateway_client_host_turn())) &&
                gateway_client_activity_capture_id(current_id)) {
                if (!was_ambient || strcmp(current_id, ambient_id) != 0) {
                    ambient_capture_reset(ambient);
                    warmup_chunks = 3; // Drain stale RX chunks after playback; no echo cancellation yet.
                    s_silence_ms = 0;
                    if (strcmp(current_id, ambient_id) != 0) s_last_hint_at = 0;
                    memcpy(ambient_id, current_id, sizeof(ambient_id));
                    was_ambient = true;
                    if (!gateway_client_host_turn()) set_state(APP_STATE_HOSTING);
                }
                if (board_read_audio(pcm, frames) != ESP_OK) {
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
                const bool voice = audio_chunk_has_voice(pcm, frames);
                for (size_t i = 0; i < out_frames; ++i) {
                    downsampled[i] = pcm[(i * SAMPLE_RATE) / TARGET_RATE];
                }
                bool cut = ambient->chunks + 1 == AMBIENT_MAX_CHUNKS &&
                    (voice || ambient->quiet_chunks + 1 < AMBIENT_QUIET_CHUNKS);
                const unsigned result = ambient_capture_push(ambient, downsampled, voice);
                if (result & AMBIENT_STARTED) {
                    gateway_client_ambient_speech(ambient_id);
                    refresh_display();
                }
                if (voice) s_silence_ms = 0;
                else if (s_silence_ms < 25000) s_silence_ms += CHUNK_MS;
                // A partial contains the whole prefix of the current utterance; a final replaces it.
                bool partial = gateway_client_periodic_asr() && !(result & AMBIENT_READY) && ambient->active &&
                    ambient->voice_chunks >= AMBIENT_MIN_VOICE_CHUNKS && ambient->chunks % 20 == 0;
                if ((result & AMBIENT_READY) || partial) {
                    if (gateway_client_send_ambient(ambient_id, ambient->pcm,
                        ambient->chunks * AMBIENT_CHUNK_SAMPLES * sizeof(int16_t), partial, cut) != ESP_OK) {
                        s_ambient_upload_failures++;
                        ESP_LOGW(TAG, "ambient segment upload failed");
                    }
                    if (!partial) ambient_capture_reset(ambient);
                }
                const int64_t now = esp_timer_get_time();
                if (gateway_client_vision_enabled() && !gateway_client_host_turn())
                    gateway_client_request_scene();
                // 情绪/社交状态闸门：用户连续沉默或情绪低时，不主动插话（方向三）
                const bool mood_allows_hint = ice_emotion_link_accept_proactive();
                if (!gateway_client_host_turn() && gateway_client_hints_enabled() && s_silence_ms >= 25000 &&
                    mood_allows_hint &&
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
        if (was_ambient) ambient_capture_reset(ambient);
        was_ambient = false;
        if (!s_capture_requested) {
            // Only this task sends audio.end, after the final read/send has returned.
            if (!s_capture_cancelled) {
                set_state(APP_STATE_THINKING);
                if (gateway_client_end_audio() != ESP_OK) {
                    gateway_client_cancel();
                    set_state(APP_STATE_ERROR);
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
            set_state(APP_STATE_ERROR);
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
            set_state(APP_STATE_ERROR);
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
            gateway_client_set_vision(!gateway_client_vision_enabled());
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
    bool key2_long_sent = false;
    while (true) {
        uint8_t buttons = 0;
        if (board_read_activity_buttons(&buttons) == ESP_OK) {
            const TickType_t now = xTaskGetTickCount();
            const bool key1_down = (buttons & (1u << 1)) != 0;
            const bool key2_down = (buttons & (1u << 2)) != 0;
            const bool key1_was_down = (previous & (1u << 1)) != 0;
            const bool key2_was_down = (previous & (1u << 2)) != 0;
            if (!chord && key1_down && key2_down && !key1_long_sent && !key2_long_sent &&
                gateway_client_activity_state() == ACTIVITY_ACTIVE) {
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
                if (!key1_down && !key2_down) {
                    chord = false;
                    key1_long_sent = false;
                    key2_long_sent = false;
                }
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
                key2_long_sent = false;
            } else if (key2_down && !key2_long_sent &&
                       now - key2_started >= pdMS_TO_TICKS(800)) {
                const uint32_t event = 5;
                xQueueSend(s_button_events, &event, 0);
                key2_long_sent = true;
            } else if (!key2_down && key2_was_down) {
                if (!key2_long_sent) {
                    const uint32_t event = 3;
                    xQueueSend(s_button_events, &event, 0);
                }
                key2_started = 0;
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

    xTaskCreate(button_task, "button_task", 6144, NULL, 10, NULL);
#ifndef ICEBREAKER_TEXT_UI_TEST
    xTaskCreate(capture_task, "capture_task", 6144, NULL, 8, NULL);
#else
    (void)capture_task;
    ESP_LOGW(TAG, "TEXT UI TEST: capture task disabled, no microphone reads/uploads");
#endif
    xTaskCreate(activity_buttons_task, "activity_keys", 3072, NULL, 5, NULL);
    xTaskCreate(display_task, "display", 5120, NULL, 4, NULL);
    return ESP_OK;
}

static esp_err_t health_handler(httpd_req_t *request)
{
#ifdef ICEBREAKER_TEXT_UI_TEST
    const char *mode = "text_ui_test";
#else
    const char *mode = "normal";
#endif
    const char *run_mode = device_config_is_standalone() ? "standalone" : "gateway";
    char response[640];
    snprintf(response, sizeof(response),
             "{\"ok\":true,\"firmware_mode\":\"%s\",\"run_mode\":\"%s\",\"elf_sha256_prefix\":\"%.32s\","
             "\"mic_reads\":%u,\"selected_theme\":\"%s\",\"state\":\"%s\",\"audio_stopped\":%s,"
             "\"capture_active\":%s,\"capture_requested\":%s,"
             "\"ambient_listening\":%s,\"ambient_segments_sent\":%u,"
             "\"ambient_upload_failures\":%u,\"button_presses\":%u,\"uptime_ms\":%lld}\n",
             mode, run_mode, esp_app_get_elf_sha256_str(), board_mic_reads(), THEMES[s_selected_theme],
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

static void delayed_restart_cb(void *arg)
{
    (void)arg;
    esp_restart();
}

static esp_err_t vision_test_handler(httpd_req_t *request)
{
    if (!device_config_is_standalone()) {
        httpd_resp_set_type(request, "application/json");
        httpd_resp_set_status(request, "400 Bad Request");
        return httpd_resp_sendstr(request, "{\"ok\":false,\"last_error\":\"standalone_only\"}\n");
    }
    if (request->content_len <= 0 || request->content_len >= 256) {
        return httpd_resp_send_err(request, HTTPD_400_BAD_REQUEST, "Invalid request");
    }
    char body[256];
    size_t received = 0;
    while (received < (size_t)request->content_len) {
        const int count = httpd_req_recv(request, body + received, request->content_len - received);
        if (count <= 0) {
            return ESP_FAIL;
        }
        received += (size_t)count;
    }
    body[received] = '\0';
    cJSON *root = cJSON_Parse(body);
    const bool consent = root != NULL && cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(root, "consent"));
    cJSON_Delete(root);
    if (!consent) {
        httpd_resp_set_type(request, "application/json");
        httpd_resp_set_status(request, "403 Forbidden");
        return httpd_resp_sendstr(request, "{\"ok\":false,\"last_error\":\"consent_required\"}\n");
    }

    char *out = malloc(1024);
    if (out == NULL) {
        return httpd_resp_send_err(request, HTTPD_500_INTERNAL_SERVER_ERROR, "OOM");
    }
    out[0] = '\0';
    const esp_err_t err = standalone_host_vision_test(out, 1024);
    httpd_resp_set_type(request, "application/json");
    httpd_resp_set_hdr(request, "Cache-Control", "no-store");
    if (err == ESP_ERR_INVALID_STATE && out[0] == '\0') {
        free(out);
        httpd_resp_set_status(request, "409 Conflict");
        return httpd_resp_sendstr(request, "{\"ok\":false,\"last_error\":\"busy_or_active\"}\n");
    }
    if (out[0] == '\0') {
        snprintf(out, 1024, "{\"ok\":false,\"last_error\":\"capture_failed\"}\n");
    }
    esp_err_t res = httpd_resp_sendstr(request, out);
    free(out);
    return res;
}

static esp_err_t vision_preview_handler(httpd_req_t *request)
{
    uint8_t *buf = NULL;
    size_t len = 0;
    if (!standalone_host_vision_copy_preview(&buf, &len)) {
        return httpd_resp_send_err(request, HTTPD_404_NOT_FOUND, "No preview");
    }
    httpd_resp_set_type(request, "image/jpeg");
    httpd_resp_set_hdr(request, "Cache-Control", "no-store");
    const esp_err_t res = httpd_resp_send(request, (const char *)buf, (ssize_t)len);
    free(buf);
    return res;
}

static esp_err_t vision_clear_handler(httpd_req_t *request)
{
    standalone_host_vision_clear_preview();
    httpd_resp_set_type(request, "application/json");
    return httpd_resp_sendstr(request, "{\"ok\":true}\n");
}

static esp_err_t index_handler(httpd_req_t *request)
{
    static const char HTML[] =
        "<!doctype html><html lang='zh-CN'><head><meta charset='utf-8'>"
        "<meta name='viewport' content='width=device-width,initial-scale=1'>"
        "<title>破冰小子设备配置</title>"
        "<style>body{font-family:system-ui,sans-serif;max-width:680px;margin:20px auto;padding:0 12px;color:#222}"
        "pre{background:#f4f4f6;padding:10px;border-radius:6px;overflow:auto;font-size:12px}"
        ".card{border:1px solid #ddd;border-radius:8px;padding:12px;margin:14px 0}"
        "label{display:block;margin-top:10px;font-size:14px}input{width:100%;padding:8px;box-sizing:border-box;margin-top:4px}"
        "button{margin-top:10px;margin-right:8px;padding:8px 14px;cursor:pointer}"
        "canvas{display:block;margin-top:10px;background:#111a24;border-radius:6px;max-width:100%}</style></head><body>"
        "<h2>破冰小子 · 设备状态与配网</h2>"
        "<div class='card'><h3>端侧摄像头与人脸识别调试</h3>"
        "<div id='vs' style='font-size:13px;color:#444'>加载中...</div>"
        "<button type='button' id='vt'>在场同意后拍一张查看</button>"
        "<button type='button' id='vcl'>清除预览</button>"
        "<span id='vmsg' style='font-size:13px'></span>"
        "<canvas id='vc' width='320' height='240'></canvas></div>"
        "<pre id='st'>加载中...</pre>"
        "<form id='f'>"
        "<label>Wi-Fi SSID<input name='wifi_ssid' id='wifi_ssid'></label>"
        "<label>Wi-Fi 密码（留空保持不变）<input name='wifi_pass' type='password'></label>"
        "<label>云端 API Key（阿里云百炼 / 硅基流动，留空保持不变）<input name='api_key' type='password'></label>"
        "<label>Gateway URI（留空=独立直连模式）<input name='gateway_uri' id='gateway_uri' placeholder='ws://192.168.137.1:8765'></label>"
        "<button type='submit'>保存并重启</button> <span id='msg'></span>"
        "</form><script>"
        "const cv=document.getElementById('vc'),cx=cv.getContext('2d');"
        "function drawEmpty(t){cx.fillStyle='#111a24';cx.fillRect(0,0,320,240);cx.fillStyle='#a4bfd0';cx.font='14px sans-serif';cx.fillText(t||'待机中（仅同意后拍摄，不落盘）',18,125);}"
        "drawEmpty();"
        "let busy=false;"
        "async function load(){if(busy)return;busy=true;try{"
        "const h=await fetch('/health').then(r=>r.json());"
        "const s=await fetch('/api/stats').then(r=>r.json());"
        "const a=await fetch('/api/activity').then(r=>r.json());"
        "const c=await fetch('/api/config').then(r=>r.json());"
        "document.getElementById('st').textContent=JSON.stringify({health:h,stats:s,activity:a,config:c},null,2);"
        "const v=s.vision||{};"
        "document.getElementById('vs').textContent=`成功 ${v.runs||0} 次 · 失败 ${v.errors||0} 次 · 最近人脸 ${v.last_faces==null?-1:v.last_faces} · 解码 ${v.decode_ms||0}ms + 推理 ${v.detect_ms||0}ms`+(v.last_error?` · 错误: ${v.last_error}`:'');"
        "if(!document.getElementById('wifi_ssid').value)document.getElementById('wifi_ssid').value=c.wifi_ssid||'';"
        "if(!document.getElementById('gateway_uri').dataset.init){document.getElementById('gateway_uri').value=c.gateway_uri||'';document.getElementById('gateway_uri').dataset.init='1';}"
        "}catch(e){}finally{busy=false;}}"
        "document.getElementById('vt').onclick=async()=>{const m=document.getElementById('vmsg');m.textContent='采集中...';"
        "try{const r=await fetch('/api/vision_test',{method:'POST',headers:{'Content-Type':'application/json'},body:JSON.stringify({consent:true})}).then(x=>x.json());"
        "if(!r.ok){m.textContent='失败: '+(r.last_error||'error');drawEmpty('失败: '+(r.last_error||'error'));load();return;}"
        "m.textContent=`见到 ${r.faces} 张人脸 (${r.decode_ms}+${r.detect_ms}ms, ${r.jpeg_bytes}B)`;"
        "const im=new Image();im.onload=()=>{cx.clearRect(0,0,320,240);cx.drawImage(im,0,0,320,240);cx.strokeStyle='#39e58c';cx.lineWidth=2;cx.fillStyle='#39e58c';cx.font='12px monospace';"
        "for(const b of (r.boxes||[])){const[x1,y1,x2,y2,sc]=b;cx.strokeRect(x1,y1,x2-x1,y2-y1);cx.fillText((sc||0).toFixed(2),x1,Math.max(12,y1-4));}};"
        "im.src='/api/vision_preview.jpg?t='+Date.now();load();}catch(e){m.textContent='请求失败';}};"
        "document.getElementById('vcl').onclick=async()=>{await fetch('/api/vision_clear',{method:'POST'});drawEmpty('已清除预览');document.getElementById('vmsg').textContent='已清除';};"
        "document.getElementById('f').onsubmit=async e=>{e.preventDefault();const fd=new FormData(e.target);"
        "const body={wifi_ssid:fd.get('wifi_ssid'),gateway_uri:fd.get('gateway_uri'),reboot:true};"
        "if(fd.get('wifi_pass'))body.wifi_pass=fd.get('wifi_pass');"
        "if(fd.get('api_key'))body.api_key=fd.get('api_key');"
        "const r=await fetch('/api/config',{method:'POST',headers:{'Content-Type':'application/json'},body:JSON.stringify(body)});"
        "document.getElementById('msg').textContent=r.ok?'已保存，设备重启中...':'保存失败';};"
        "load();setInterval(load,3000);</script></body></html>";
    httpd_resp_set_type(request, "text/html; charset=utf-8");
    return httpd_resp_send(request, HTML, sizeof(HTML) - 1);
}

static esp_err_t config_handler(httpd_req_t *request)
{
    httpd_resp_set_type(request, "application/json");
    if (request->method == HTTP_GET) {
        char *buf = malloc(1024);
        if (buf == NULL) {
            return httpd_resp_send_err(request, HTTPD_500_INTERNAL_SERVER_ERROR, "OOM");
        }
        const int len = device_config_format_json(buf, 1024);
        if (len <= 0) {
            free(buf);
            return httpd_resp_send_err(request, HTTPD_500_INTERNAL_SERVER_ERROR, "Format error");
        }
        esp_err_t res = httpd_resp_send(request, buf, len);
        free(buf);
        return res;
    }
    if (request->content_len <= 0 || request->content_len >= 1024) {
        return httpd_resp_send_err(request, HTTPD_400_BAD_REQUEST, "Invalid config request");
    }
    char *body = malloc(1024);
    if (body == NULL) {
        return httpd_resp_send_err(request, HTTPD_500_INTERNAL_SERVER_ERROR, "OOM");
    }
    size_t received = 0;
    while (received < (size_t)request->content_len) {
        const int count = httpd_req_recv(request, body + received, request->content_len - received);
        if (count <= 0) {
            free(body);
            return ESP_FAIL;
        }
        received += (size_t)count;
    }
    body[received] = '\0';

    bool reboot = false;
    esp_err_t upd = device_config_update_json(body, &reboot);
    free(body);
    if (upd != ESP_OK) {
        return httpd_resp_send_err(request, HTTPD_400_BAD_REQUEST, "Invalid config fields");
    }
    esp_err_t send_err = httpd_resp_sendstr(
        request, reboot ? "{\"ok\":true,\"rebooting\":true}\n" : "{\"ok\":true,\"rebooting\":false}\n");
    if (reboot) {
        esp_timer_handle_t t = NULL;
        const esp_timer_create_args_t args = {.callback = delayed_restart_cb, .name = "cfg_reboot"};
        if (esp_timer_create(&args, &t) == ESP_OK) {
            esp_timer_start_once(t, 300000);
        } else {
            esp_restart();
        }
    }
    return send_err;
}

static esp_err_t http_server_start(void)
{
    if (s_http_server != NULL) {
        return ESP_OK;
    }

    httpd_config_t config = HTTPD_DEFAULT_CONFIG();
    config.server_port = CONFIG_ICEBREAKER_HTTP_PORT;
    config.max_uri_handlers = 16;
    config.stack_size = 8192;
    config.lru_purge_enable = true;

    ESP_RETURN_ON_ERROR(httpd_start(&s_http_server, &config), TAG, "start HTTP server failed");

    const httpd_uri_t index_uri = {
        .uri = "/",
        .method = HTTP_GET,
        .handler = index_handler,
    };
    const httpd_uri_t config_get_uri = {
        .uri = "/api/config",
        .method = HTTP_GET,
        .handler = config_handler,
    };
    const httpd_uri_t config_post_uri = {
        .uri = "/api/config",
        .method = HTTP_POST,
        .handler = config_handler,
    };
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
    ESP_ERROR_CHECK(httpd_register_uri_handler(s_http_server, &index_uri));
    ESP_ERROR_CHECK(httpd_register_uri_handler(s_http_server, &config_get_uri));
    ESP_ERROR_CHECK(httpd_register_uri_handler(s_http_server, &config_post_uri));
    ESP_ERROR_CHECK(httpd_register_uri_handler(s_http_server, &health_uri));
    ESP_ERROR_CHECK(httpd_register_uri_handler(s_http_server, &interrupt_uri));
    ESP_ERROR_CHECK(httpd_register_uri_handler(s_http_server, &button_uri));
    ESP_ERROR_CHECK(httpd_register_uri_handler(s_http_server, &tone_uri));
    ESP_ERROR_CHECK(httpd_register_uri_handler(s_http_server, &stats_uri));
    ESP_ERROR_CHECK(httpd_register_uri_handler(s_http_server, &play_uri));
    const httpd_uri_t activity_get_uri = {.uri = "/api/activity", .method = HTTP_GET, .handler = activity_handler};
    const httpd_uri_t activity_post_uri = {.uri = "/api/activity", .method = HTTP_POST, .handler = activity_handler};
    const httpd_uri_t vision_test_uri = {.uri = "/api/vision_test", .method = HTTP_POST, .handler = vision_test_handler};
    const httpd_uri_t vision_preview_uri = {.uri = "/api/vision_preview.jpg", .method = HTTP_GET, .handler = vision_preview_handler};
    const httpd_uri_t vision_clear_uri = {.uri = "/api/vision_clear", .method = HTTP_POST, .handler = vision_clear_handler};
    ESP_ERROR_CHECK(httpd_register_uri_handler(s_http_server, &activity_get_uri));
    ESP_ERROR_CHECK(httpd_register_uri_handler(s_http_server, &activity_post_uri));
    ESP_ERROR_CHECK(httpd_register_uri_handler(s_http_server, &vision_test_uri));
    ESP_ERROR_CHECK(httpd_register_uri_handler(s_http_server, &vision_preview_uri));
    ESP_ERROR_CHECK(httpd_register_uri_handler(s_http_server, &vision_clear_uri));
    ESP_LOGI(TAG, "HTTP server listening on port %d", CONFIG_ICEBREAKER_HTTP_PORT);
    return ESP_OK;
}

static void wifi_event_handler(void *arg, esp_event_base_t event_base, int32_t event_id, void *event_data)
{
    (void)arg;

    if (event_base == WIFI_EVENT && event_id == WIFI_EVENT_STA_START) {
        esp_wifi_connect();
        return;
    }

    if (event_base == WIFI_EVENT && event_id == WIFI_EVENT_STA_DISCONNECTED) {
        usb_diag_cancel_capture();
        s_capture_cancelled = true;
        s_capture_requested = false;
        gateway_client_cancel();
        xEventGroupClearBits(s_wifi_events, BIT0);
        set_state(APP_STATE_WIFI_CONNECTING);
        esp_wifi_connect();
        ESP_LOGW(TAG, "Wi-Fi disconnected; retrying");
        return;
    }

    if (event_base == IP_EVENT && event_id == IP_EVENT_STA_GOT_IP) {
        xEventGroupSetBits(s_wifi_events, BIT0);
        set_state(APP_STATE_IDLE);
        http_server_start();
        const ip_event_got_ip_t *event = event_data;
        ESP_LOGI(TAG, "Device HTTP: http://" IPSTR ":%d", IP2STR(&event->ip_info.ip), CONFIG_ICEBREAKER_HTTP_PORT);
    }
}

static esp_err_t wifi_init(void)
{
    const device_config_t *cfg = device_config_get();
    if (cfg->wifi_ssid[0] == '\0') {
        ESP_LOGW(TAG, "Wi-Fi is not configured; set ICEBREAKER_WIFI_SSID or NVS config");
        return ESP_OK;
    }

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
    strlcpy((char *)wifi_config.sta.ssid, cfg->wifi_ssid,
            sizeof(wifi_config.sta.ssid));
    strlcpy((char *)wifi_config.sta.password, cfg->wifi_pass,
            sizeof(wifi_config.sta.password));
    wifi_config.sta.threshold.authmode = WIFI_AUTH_OPEN;

#if CONFIG_ICEBREAKER_WIFI_AUTH_ENTERPRISE
    ESP_ERROR_CHECK(esp_eap_client_set_username(
        (const unsigned char *)CONFIG_ICEBREAKER_WIFI_USERNAME,
        strlen(CONFIG_ICEBREAKER_WIFI_USERNAME)));
    ESP_ERROR_CHECK(esp_eap_client_set_password(
        (const unsigned char *)cfg->wifi_pass,
        strlen(cfg->wifi_pass)));
    if (CONFIG_ICEBREAKER_WIFI_IDENTITY[0] != '\0') {
        ESP_ERROR_CHECK(esp_eap_client_set_identity(
            (const unsigned char *)CONFIG_ICEBREAKER_WIFI_IDENTITY,
            strlen(CONFIG_ICEBREAKER_WIFI_IDENTITY)));
    }
    ESP_ERROR_CHECK(esp_wifi_sta_enterprise_enable());
#endif

    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_STA));
    ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_STA, &wifi_config));
    ESP_ERROR_CHECK(esp_wifi_start());
    ESP_ERROR_CHECK(esp_wifi_set_ps(WIFI_PS_NONE));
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
    ESP_ERROR_CHECK(device_config_init());

    // Let a plugged-in USB UVC camera finish enumeration before LCD backlight and Wi-Fi RF start.
    ESP_ERROR_CHECK(usb_diag_start(camera_capture_callback));
    vTaskDelay(pdMS_TO_TICKS(1800));

    ESP_ERROR_CHECK(board_init());
    ice_emotion_link_init();
    board_display_status("boot", THEMES[s_selected_theme], s_hint_consent);
    ESP_ERROR_CHECK(audio_player_init(player_event));
    ESP_ERROR_CHECK(button_init());

    const device_config_t *cfg = device_config_get();
    set_state(APP_STATE_BOOT);
    ESP_ERROR_CHECK(wifi_init());
    if (cfg->wifi_ssid[0] == '\0') {
        set_state(APP_STATE_IDLE);
    }
    if (cfg->wifi_ssid[0] != '\0' || device_config_is_standalone()) {
        ESP_ERROR_CHECK(gateway_client_start(gateway_event));
    }

    ESP_LOGI(TAG, "standalone ESP-IDF firmware ready");
    ESP_LOGI(TAG, "no OpenVela dependency is present in this build");
}
