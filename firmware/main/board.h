#pragma once

#include <stddef.h>
#include <stdbool.h>
#include <stdint.h>

#include "esp_err.h"

esp_err_t board_init(void);
esp_err_t board_display_status(const char *status, const char *theme, bool hints_enabled);
esp_err_t board_display_hint(const char *status, const char *theme, bool hints_enabled,
                             bool activity_active, const uint16_t *hint, bool suggestion,
                             const char *scene, const char *scene_feedback, bool vision, bool listening,
                             const char *vision_note);
esp_err_t board_read_activity_buttons(uint8_t *buttons);
void board_stop_audio(void);
esp_err_t board_start_audio(void);
unsigned board_mic_reads(void);
void board_wake_stats(unsigned *reads, unsigned *voice_chunks, unsigned *sent, unsigned *peak_rms);
const char *board_app_status(void);
const char *board_last_fault(void);
esp_err_t board_read_audio(int16_t *samples, size_t sample_count);
esp_err_t board_play_pcm_mono(const int16_t *samples, size_t sample_count);
esp_err_t board_get_audio_outputs(uint16_t *outputs);
