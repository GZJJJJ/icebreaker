#include "device_config.h"

#include <stdio.h>
#include <string.h>

#include "cJSON.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "nvs.h"
#include "nvs_flash.h"
#include "sdkconfig.h"

static const char *TAG = "dev_cfg";
static const char *NVS_NAMESPACE = "icebreaker";

static device_config_t s_cfg;
static SemaphoreHandle_t s_cfg_gate;

typedef struct {
    const char *nvs_key;
    const char *json_key;
    size_t offset;
    size_t cap;
    bool secret;
} cfg_field_t;

static const cfg_field_t CFG_FIELDS[] = {
    {"wifi_ssid", "wifi_ssid", offsetof(device_config_t, wifi_ssid), sizeof(s_cfg.wifi_ssid), false},
    {"wifi_pass", "wifi_pass", offsetof(device_config_t, wifi_pass), sizeof(s_cfg.wifi_pass), true},
    {"gateway_uri", "gateway_uri", offsetof(device_config_t, gateway_uri), sizeof(s_cfg.gateway_uri), false},
    {"api_key", "api_key", offsetof(device_config_t, api_key), sizeof(s_cfg.api_key), true},
    {"asr_model", "asr_model", offsetof(device_config_t, asr_model), sizeof(s_cfg.asr_model), false},
    {"llm_model", "llm_model", offsetof(device_config_t, llm_model), sizeof(s_cfg.llm_model), false},
    {"tts_model", "tts_model", offsetof(device_config_t, tts_model), sizeof(s_cfg.tts_model), false},
    {"tts_voice", "tts_voice", offsetof(device_config_t, tts_voice), sizeof(s_cfg.tts_voice), false},
};

static char *field_ptr(device_config_t *cfg, const cfg_field_t *f)
{
    return (char *)cfg + f->offset;
}

static void load_kconfig_defaults(device_config_t *cfg)
{
    memset(cfg, 0, sizeof(*cfg));
    strlcpy(cfg->wifi_ssid, CONFIG_ICEBREAKER_WIFI_SSID, sizeof(cfg->wifi_ssid));
    strlcpy(cfg->wifi_pass, CONFIG_ICEBREAKER_WIFI_PASSWORD, sizeof(cfg->wifi_pass));
    strlcpy(cfg->gateway_uri, CONFIG_ICEBREAKER_GATEWAY_URI, sizeof(cfg->gateway_uri));
    strlcpy(cfg->api_key, CONFIG_ICEBREAKER_SILICONFLOW_API_KEY, sizeof(cfg->api_key));
    strlcpy(cfg->asr_model, CONFIG_ICEBREAKER_ASR_MODEL, sizeof(cfg->asr_model));
    strlcpy(cfg->llm_model, CONFIG_ICEBREAKER_LLM_MODEL, sizeof(cfg->llm_model));
    strlcpy(cfg->tts_model, CONFIG_ICEBREAKER_TTS_MODEL, sizeof(cfg->tts_model));
    strlcpy(cfg->tts_voice, CONFIG_ICEBREAKER_TTS_VOICE, sizeof(cfg->tts_voice));
}

esp_err_t device_config_init(void)
{
    if (s_cfg_gate == NULL) {
        s_cfg_gate = xSemaphoreCreateMutex();
        if (s_cfg_gate == NULL) {
            return ESP_ERR_NO_MEM;
        }
    }

    xSemaphoreTake(s_cfg_gate, portMAX_DELAY);
    load_kconfig_defaults(&s_cfg);

    nvs_handle_t handle;
    esp_err_t err = nvs_open(NVS_NAMESPACE, NVS_READONLY, &handle);
    if (err == ESP_OK) {
        for (size_t i = 0; i < sizeof(CFG_FIELDS) / sizeof(CFG_FIELDS[0]); ++i) {
            const cfg_field_t *f = &CFG_FIELDS[i];
            size_t len = f->cap;
            char buf[128];
            if (len > sizeof(buf)) {
                len = sizeof(buf);
            }
            if (nvs_get_str(handle, f->nvs_key, buf, &len) == ESP_OK) {
                strlcpy(field_ptr(&s_cfg, f), buf, f->cap);
            }
        }
        nvs_close(handle);
    } else if (err != ESP_ERR_NVS_NOT_FOUND) {
        ESP_LOGW(TAG, "nvs_open readonly failed: %s", esp_err_to_name(err));
    }

    const bool standalone = s_cfg.gateway_uri[0] == '\0';
    ESP_LOGI(TAG, "config loaded: mode=%s wifi_ssid_set=%s api_key_set=%s",
             standalone ? "standalone" : "gateway",
             s_cfg.wifi_ssid[0] ? "true" : "false",
             s_cfg.api_key[0] ? "true" : "false");
    xSemaphoreGive(s_cfg_gate);
    return ESP_OK;
}

const device_config_t *device_config_get(void)
{
    return &s_cfg;
}

void device_config_copy(device_config_t *out)
{
    if (out == NULL) {
        return;
    }
    if (s_cfg_gate != NULL) {
        xSemaphoreTake(s_cfg_gate, portMAX_DELAY);
        *out = s_cfg;
        xSemaphoreGive(s_cfg_gate);
    } else {
        *out = s_cfg;
    }
}

bool device_config_is_standalone(void)
{
    if (s_cfg_gate != NULL) {
        xSemaphoreTake(s_cfg_gate, portMAX_DELAY);
        const bool standalone = s_cfg.gateway_uri[0] == '\0';
        xSemaphoreGive(s_cfg_gate);
        return standalone;
    }
    return s_cfg.gateway_uri[0] == '\0';
}

esp_err_t device_config_update_json(const char *json_body, bool *out_reboot)
{
    if (out_reboot != NULL) {
        *out_reboot = false;
    }
    if (json_body == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    cJSON *root = cJSON_Parse(json_body);
    if (!cJSON_IsObject(root)) {
        cJSON_Delete(root);
        return ESP_ERR_INVALID_ARG;
    }

    const cJSON *reboot = cJSON_GetObjectItemCaseSensitive(root, "reboot");
    if (out_reboot != NULL && cJSON_IsTrue(reboot)) {
        *out_reboot = true;
    }

    if (s_cfg_gate != NULL) {
        xSemaphoreTake(s_cfg_gate, portMAX_DELAY);
    }

    nvs_handle_t handle;
    esp_err_t err = nvs_open(NVS_NAMESPACE, NVS_READWRITE, &handle);
    if (err != ESP_OK) {
        if (s_cfg_gate != NULL) {
            xSemaphoreGive(s_cfg_gate);
        }
        cJSON_Delete(root);
        return err;
    }

    bool any_updated = false;
    for (size_t i = 0; i < sizeof(CFG_FIELDS) / sizeof(CFG_FIELDS[0]); ++i) {
        const cfg_field_t *f = &CFG_FIELDS[i];
        const cJSON *item = cJSON_GetObjectItemCaseSensitive(root, f->json_key);
        if (item == NULL) {
            continue;
        }
        if (!cJSON_IsString(item)) {
            err = ESP_ERR_INVALID_ARG;
            break;
        }
        const char *val = item->valuestring;
        if (strlen(val) >= f->cap) {
            err = ESP_ERR_INVALID_SIZE;
            break;
        }
        // Keep existing secret if user leaves secret field empty only when explicitly omitted;
        // if an empty string is sent for non-secret (like gateway_uri=""), store it so mode switches cleanly.
        if (f->secret && val[0] == '\0') {
            continue;
        }
        err = nvs_set_str(handle, f->nvs_key, val);
        if (err != ESP_OK) {
            break;
        }
        strlcpy(field_ptr(&s_cfg, f), val, f->cap);
        any_updated = true;
        ESP_LOGI(TAG, "updated config field %s", f->nvs_key);
    }

    if (err == ESP_OK && any_updated) {
        err = nvs_commit(handle);
    }
    nvs_close(handle);

    if (s_cfg_gate != NULL) {
        xSemaphoreGive(s_cfg_gate);
    }
    cJSON_Delete(root);
    return err;
}

int device_config_format_json(char *buf, size_t size)
{
    if (buf == NULL || size == 0) {
        return 0;
    }
    device_config_t *snap = malloc(sizeof(*snap));
    if (snap == NULL) {
        buf[0] = '\0';
        return 0;
    }
    device_config_copy(snap);

    cJSON *root = cJSON_CreateObject();
    if (root == NULL) {
        free(snap);
        buf[0] = '\0';
        return 0;
    }
    cJSON_AddStringToObject(root, "mode", snap->gateway_uri[0] == '\0' ? "standalone" : "gateway");
    cJSON_AddStringToObject(root, "wifi_ssid", snap->wifi_ssid);
    cJSON_AddBoolToObject(root, "has_wifi_pass", snap->wifi_pass[0] != '\0');
    cJSON_AddStringToObject(root, "gateway_uri", snap->gateway_uri);
    cJSON_AddBoolToObject(root, "has_api_key", snap->api_key[0] != '\0');
    cJSON_AddStringToObject(root, "asr_model", snap->asr_model);
    cJSON_AddStringToObject(root, "llm_model", snap->llm_model);
    cJSON_AddStringToObject(root, "tts_model", snap->tts_model);
    cJSON_AddStringToObject(root, "tts_voice", snap->tts_voice);
    free(snap);

    if (!cJSON_PrintPreallocated(root, buf, (int)size, 0)) {
        cJSON_Delete(root);
        buf[0] = '\0';
        return 0;
    }
    cJSON_Delete(root);
    return (int)strlen(buf);
}
