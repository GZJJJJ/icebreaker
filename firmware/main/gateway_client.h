#pragma once

#include <stddef.h>
#include <stdbool.h>
#include <stdint.h>

#include "esp_err.h"

typedef enum {
    GATEWAY_READY,
    GATEWAY_THINKING,
    GATEWAY_IDLE,
    GATEWAY_INTERRUPTED,
    GATEWAY_FAILED,
    GATEWAY_DISCONNECTED,
    GATEWAY_ACTIVITY_CHANGED,
    GATEWAY_DISPLAY_CHANGED,
} gateway_event_t;

typedef enum {
    ACTIVITY_NONE,
    ACTIVITY_ACTIVE,
    ACTIVITY_PAUSED,
    ACTIVITY_ENDED,
} activity_state_t;

activity_state_t gateway_client_activity_state(void);
bool gateway_client_activity_pending(void);
const char *gateway_client_activity_theme(void);
esp_err_t gateway_client_activity(const char *action, const char *scene, const char *theme,
                                  bool hints_enabled);
int gateway_client_activity_stats(char *buffer, size_t size);

esp_err_t gateway_client_start(void (*callback)(gateway_event_t event));
bool gateway_client_uses_usb(void);
bool gateway_client_online(void);
esp_err_t gateway_client_begin_turn(void);
esp_err_t gateway_client_end_audio(void);
// Drop pending TTS and stop locally, without waiting for a network request.
void gateway_client_cancel(void);
void gateway_client_playback_started(void);
void gateway_client_playback_finished(void);
void gateway_client_note_voice(void);
void gateway_client_barge_in(const char *activity_id, unsigned window);
esp_err_t gateway_client_hint_request(uint32_t silence_ms);
bool gateway_client_hint_ready(void);
void gateway_client_hint_dismiss(void);
bool gateway_client_copy_card(uint16_t text[81]);
const char *gateway_client_selected_scene(void);
void gateway_client_cycle_scene(void);
const char *gateway_client_scene_note(void);
const char *gateway_client_scene_feedback(void);
void gateway_client_request_scene(void);
void gateway_client_poll_scene(void);
bool gateway_client_standby(void);
bool gateway_client_standby_listening(void);
bool gateway_client_standby_camera(void);
bool gateway_client_automatic_activity(void);
unsigned gateway_client_foreground_reference(void);
void gateway_client_load_camera_preference(void);
esp_err_t gateway_client_report_voice(const void *pcm, size_t length, unsigned duration_ms,
                                      unsigned voiced_ms, unsigned peak, unsigned reference, bool continuing);
void gateway_client_toggle_standby_camera(void);
bool gateway_client_cancel_scene(void);
bool gateway_client_hints_enabled(void);
bool gateway_client_host_turn(void);
bool gateway_client_monitor_playback(void);
bool gateway_client_vision_enabled(void);
void gateway_client_vision_note(char *buffer, size_t size);
esp_err_t gateway_client_set_vision(bool enabled);
void gateway_client_block_capture(void);
bool gateway_client_periodic_asr(void);
unsigned gateway_client_ambient_sent(void);
unsigned gateway_client_upload_failures(void);
bool gateway_client_activity_capture_id(char id[33]);
esp_err_t gateway_client_ambient_speech(const char *activity_id);
esp_err_t gateway_client_send_ambient(const char *activity_id, const void *data, size_t length,
                                      bool partial, bool cut);
esp_err_t gateway_client_send_event(const char *event_json);
esp_err_t gateway_client_send_audio(const void *data, size_t length);
esp_err_t gateway_client_send_camera_snapshot(const char *capture_id, const uint8_t *data, size_t length,
                                              unsigned width, unsigned height);
int gateway_client_stats(char *buffer, size_t size);
