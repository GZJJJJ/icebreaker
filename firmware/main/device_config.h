#pragma once

#include <stdbool.h>
#include <stddef.h>

#include "esp_err.h"

typedef struct {
    char wifi_ssid[33];
    char wifi_pass[65];
    char gateway_uri[128];
    char api_key[128];
    char asr_model[96];
    char llm_model[96];
    char tts_model[96];
    char tts_voice[96];
} device_config_t;

esp_err_t device_config_init(void);
const device_config_t *device_config_get(void);
void device_config_copy(device_config_t *out);
bool device_config_is_standalone(void);
esp_err_t device_config_update_json(const char *json_body, bool *out_reboot);
int device_config_format_json(char *buf, size_t size);
