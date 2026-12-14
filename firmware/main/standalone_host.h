#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "esp_err.h"
#include "gateway_client.h"

esp_err_t standalone_host_start(void (*callback)(gateway_event_t event));
void standalone_host_cancel(void);
void standalone_host_playback_started(void);

esp_err_t standalone_host_begin_turn(void);
esp_err_t standalone_host_send_audio(const void *data, size_t length);
esp_err_t standalone_host_end_audio(void);

activity_state_t standalone_host_activity_state(void);
bool standalone_host_activity_pending(void);
const char *standalone_host_activity_theme(void);
esp_err_t standalone_host_activity(const char *action, const char *scene, const char *theme,
                                   bool hints_enabled);
int standalone_host_activity_stats(char *buffer, size_t size);

esp_err_t standalone_host_hint_request(uint32_t silence_ms);
bool standalone_host_hint_ready(void);
void standalone_host_hint_dismiss(void);
bool standalone_host_copy_card(uint16_t text[81]);

const char *standalone_host_selected_scene(void);
void standalone_host_cycle_scene(void);
const char *standalone_host_scene_note(void);
const char *standalone_host_scene_feedback(void);
void standalone_host_request_scene(void);
bool standalone_host_cancel_scene(void);

bool standalone_host_hints_enabled(void);
bool standalone_host_host_turn(void);
bool standalone_host_vision_enabled(void);
esp_err_t standalone_host_set_vision(bool enabled);
esp_err_t standalone_host_on_camera_snapshot(const char *capture_id, const uint8_t *data, size_t length,
                                             unsigned width, unsigned height);
esp_err_t standalone_host_vision_test(char *json_out, size_t json_size);
bool standalone_host_vision_copy_preview(uint8_t **out_buf, size_t *out_len);
void standalone_host_vision_clear_preview(void);
void standalone_host_block_capture(void);
bool standalone_host_periodic_asr(void);
unsigned standalone_host_ambient_sent(void);
unsigned standalone_host_upload_failures(void);
bool standalone_host_activity_capture_id(char id[33]);
esp_err_t standalone_host_ambient_speech(const char *activity_id);
esp_err_t standalone_host_send_ambient(const char *activity_id, const void *data, size_t length,
                                       bool partial, bool cut);
int standalone_host_stats(char *buffer, size_t size);
