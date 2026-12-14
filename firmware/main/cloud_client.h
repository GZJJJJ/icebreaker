#pragma once

#include <stdatomic.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "device_config.h"
#include "esp_err.h"

#define CLOUD_MAX_TTS_BYTES (900u * 1024u)

typedef struct {
    const atomic_uint *gen;
    uint32_t expected;
} cloud_cancel_t;

esp_err_t cloud_storage_init(void);
uint8_t *cloud_opener_cache_load(const char *scene, const char *theme, size_t *out_len);
void cloud_opener_cache_save(const char *scene, const char *theme, const uint8_t *pcm, size_t len);

esp_err_t cloud_client_asr(const device_config_t *cfg, const uint8_t *pcm16_16k, size_t pcm_len,
                           char *out_text, size_t out_size, uint32_t *elapsed_ms,
                           const cloud_cancel_t *cancel);
esp_err_t cloud_client_llm(const device_config_t *cfg, const char *request_json,
                           char *out_text, size_t out_size, uint32_t *elapsed_ms,
                           const cloud_cancel_t *cancel);
esp_err_t cloud_client_tts(const device_config_t *cfg, const char *text,
                           uint8_t **out_pcm, size_t *out_len, uint32_t *elapsed_ms,
                           const cloud_cancel_t *cancel);
