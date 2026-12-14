#include "cloud_client.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "esp_crt_bundle.h"
#include "esp_heap_caps.h"
#include "esp_http_client.h"
#include "esp_log.h"
#include "esp_spiffs.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "local_host.h"

static const char *TAG = "cloud";
static bool s_spiffs_ready;
static SemaphoreHandle_t s_sf_mutex;
static portMUX_TYPE s_sf_init_mux = portMUX_INITIALIZER_UNLOCKED;
static esp_http_client_handle_t s_sf_client;

static void lock_sf(void)
{
    if (s_sf_mutex == NULL) {
        SemaphoreHandle_t created = xSemaphoreCreateMutex();
        portENTER_CRITICAL(&s_sf_init_mux);
        if (s_sf_mutex == NULL) {
            s_sf_mutex = created;
            created = NULL;
        }
        portEXIT_CRITICAL(&s_sf_init_mux);
        if (created != NULL) {
            vSemaphoreDelete(created);
        }
    }
    xSemaphoreTake(s_sf_mutex, portMAX_DELAY);
}

static void unlock_sf(void)
{
    if (s_sf_mutex != NULL) {
        xSemaphoreGive(s_sf_mutex);
    }
}

static bool is_cancelled(const cloud_cancel_t *cancel)
{
    return cancel != NULL && cancel->gen != NULL &&
           atomic_load(cancel->gen) != cancel->expected;
}

static int64_t now_ms(void)
{
    return esp_timer_get_time() / 1000;
}

static uint8_t *alloc_psram_or_heap(size_t size)
{
    uint8_t *p = heap_caps_malloc(size, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (p == NULL) {
        p = malloc(size);
    }
    return p;
}

static uint8_t *realloc_psram_or_heap(uint8_t *ptr, size_t size)
{
    uint8_t *p = heap_caps_realloc(ptr, size, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (p == NULL) {
        p = realloc(ptr, size);
    }
    return p;
}

esp_err_t cloud_storage_init(void)
{
    if (s_spiffs_ready) {
        return ESP_OK;
    }
    esp_vfs_spiffs_conf_t conf = {
        .base_path = "/spiffs",
        .partition_label = "storage",
        .max_files = 4,
        .format_if_mount_failed = true,
    };
    esp_err_t err = esp_vfs_spiffs_register(&conf);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "SPIFFS mount failed (%s); opener cache disabled", esp_err_to_name(err));
        return err;
    }
    size_t total = 0, used = 0;
    if (esp_spiffs_info("storage", &total, &used) == ESP_OK) {
        ESP_LOGI(TAG, "SPIFFS mounted: total=%u used=%u", (unsigned)total, (unsigned)used);
    }
    s_spiffs_ready = true;
    return ESP_OK;
}

static void format_opener_path(char *buf, size_t size, const char *scene, const char *theme)
{
    // Social openers have new wording. Keep the other scenes' cached audio usable.
    const char *prefix = strcmp(scene, "social") == 0 ? "op2" : "op";
    snprintf(buf, size, "/spiffs/%s_%s_%s.pcm", prefix, scene, theme);
}

uint8_t *cloud_opener_cache_load(const char *scene, const char *theme, size_t *out_len)
{
    if (out_len != NULL) {
        *out_len = 0;
    }
    if (!s_spiffs_ready || scene == NULL || theme == NULL || out_len == NULL) {
        return NULL;
    }
    char path[64];
    format_opener_path(path, sizeof(path), scene, theme);
    struct stat st;
    if (stat(path, &st) != 0 || st.st_size <= 0 || st.st_size > (off_t)CLOUD_MAX_TTS_BYTES ||
        (st.st_size % 2) != 0) {
        return NULL;
    }
    FILE *f = fopen(path, "rb");
    if (f == NULL) {
        return NULL;
    }
    const size_t len = (size_t)st.st_size;
    uint8_t *buf = alloc_psram_or_heap(len);
    if (buf == NULL) {
        fclose(f);
        return NULL;
    }
    const size_t n = fread(buf, 1, len, f);
    fclose(f);
    if (n != len) {
        free(buf);
        return NULL;
    }
    *out_len = len;
    return buf;
}

void cloud_opener_cache_save(const char *scene, const char *theme, const uint8_t *pcm, size_t len)
{
    if (!s_spiffs_ready || scene == NULL || theme == NULL || pcm == NULL ||
        len == 0 || len > CLOUD_MAX_TTS_BYTES || (len % 2) != 0) {
        return;
    }
    const char *tmp_path = "/spiffs/op_tmp.pcm";
    char final_path[64];
    format_opener_path(final_path, sizeof(final_path), scene, theme);

    FILE *f = fopen(tmp_path, "wb");
    if (f == NULL) {
        return;
    }
    size_t written = 0;
    bool ok = true;
    while (written < len) {
        const size_t chunk = (len - written) > 4096 ? 4096 : (len - written);
        if (fwrite(pcm + written, 1, chunk, f) != chunk) {
            ok = false;
            break;
        }
        written += chunk;
    }
    fclose(f);
    if (!ok) {
        unlink(tmp_path);
        return;
    }
    unlink(final_path);
    if (rename(tmp_path, final_path) != 0) {
        unlink(tmp_path);
        return;
    }
    ESP_LOGI(TAG, "cached opener %s (%u bytes)", final_path, (unsigned)len);
}

static esp_err_t write_all_cancellable(esp_http_client_handle_t client, const uint8_t *data, size_t len,
                                       int64_t deadline_ms, const cloud_cancel_t *cancel)
{
    size_t offset = 0;
    while (offset < len) {
        if (is_cancelled(cancel)) {
            return ESP_ERR_INVALID_STATE;
        }
        if (now_ms() >= deadline_ms) {
            return ESP_ERR_TIMEOUT;
        }
        const size_t chunk = (len - offset) > 8192 ? 8192 : (len - offset);
        const int w = esp_http_client_write(client, (const char *)(data + offset), (int)chunk);
        if (w < 0) {
            return ESP_FAIL;
        }
        offset += (size_t)w;
    }
    return ESP_OK;
}

static esp_err_t fetch_headers_cancellable(esp_http_client_handle_t client, int64_t deadline_ms,
                                           const cloud_cancel_t *cancel)
{
    while (true) {
        if (is_cancelled(cancel)) {
            return ESP_ERR_INVALID_STATE;
        }
        if (now_ms() >= deadline_ms) {
            return ESP_ERR_TIMEOUT;
        }
        const int64_t hdr = esp_http_client_fetch_headers(client);
        if (hdr == -ESP_ERR_HTTP_EAGAIN) {
            continue;
        }
        if (hdr < 0) {
            return ESP_FAIL;
        }
        return ESP_OK;
    }
}

static esp_err_t read_body_cancellable(esp_http_client_handle_t client, size_t max_bytes,
                                       uint8_t **out_buf, size_t *out_len,
                                       int64_t deadline_ms, const cloud_cancel_t *cancel)
{
    size_t cap = 4096;
    size_t len = 0;
    uint8_t *buf = alloc_psram_or_heap(cap);
    if (buf == NULL) {
        return ESP_ERR_NO_MEM;
    }

    char *scratch = (char *)alloc_psram_or_heap(4096);
    if (scratch == NULL) {
        free(buf);
        return ESP_ERR_NO_MEM;
    }
    while (true) {
        if (is_cancelled(cancel)) {
            free(scratch);
            free(buf);
            return ESP_ERR_INVALID_STATE;
        }
        if (now_ms() >= deadline_ms) {
            free(scratch);
            free(buf);
            return ESP_ERR_TIMEOUT;
        }
        const int r = esp_http_client_read(client, scratch, 4096);
        if (r == -ESP_ERR_HTTP_EAGAIN) {
            continue;
        }
        if (r < 0) {
            free(scratch);
            free(buf);
            return ESP_FAIL;
        }
        if (r == 0) {
            if (esp_http_client_is_complete_data_received(client)) {
                break;
            }
            // Connection closed cleanly after sending body (non-chunked without length or EOF).
            break;
        }
        if (len + (size_t)r > max_bytes) {
            free(scratch);
            free(buf);
            return ESP_ERR_INVALID_SIZE;
        }
        if (len + (size_t)r + 1 > cap) {
            size_t next_cap = cap * 2;
            while (next_cap < len + (size_t)r + 1) {
                next_cap *= 2;
            }
            if (next_cap > max_bytes + 1) {
                next_cap = max_bytes + 1;
            }
            uint8_t *next = realloc_psram_or_heap(buf, next_cap);
            if (next == NULL) {
                free(scratch);
                free(buf);
                return ESP_ERR_NO_MEM;
            }
            buf = next;
            cap = next_cap;
        }
        memcpy(buf + len, scratch, (size_t)r);
        len += (size_t)r;
    }
    free(scratch);
    buf[len] = '\0';
    *out_buf = buf;
    *out_len = len;
    return ESP_OK;
}

static esp_http_client_handle_t init_sf_post(const char *url, const char *api_key,
                                             const char *content_type, int timeout_ms)
{
    esp_http_client_config_t cfg = {
        .url = url,
        .method = HTTP_METHOD_POST,
        .timeout_ms = timeout_ms,
        .crt_bundle_attach = esp_crt_bundle_attach,
        .buffer_size = 4096,
        .buffer_size_tx = 4096,
        .keep_alive_enable = true,
    };
    esp_http_client_handle_t client = esp_http_client_init(&cfg);
    if (client == NULL) {
        return NULL;
    }
    char auth[160];
    snprintf(auth, sizeof(auth), "Bearer %s", api_key);
    esp_http_client_set_header(client, "Authorization", auth);
    esp_http_client_set_header(client, "Content-Type", content_type);
    return client;
}

static esp_err_t open_sf_post(const char *url, const char *api_key, const char *content_type,
                              int write_len, esp_http_client_handle_t *out_client)
{
    *out_client = NULL;
    if (s_sf_client != NULL) {
        char auth[160];
        snprintf(auth, sizeof(auth), "Bearer %s", api_key);
        esp_http_client_clear_response_buffer(s_sf_client);
        esp_http_client_set_url(s_sf_client, url);
        esp_http_client_set_method(s_sf_client, HTTP_METHOD_POST);
        esp_http_client_set_header(s_sf_client, "Authorization", auth);
        esp_http_client_set_header(s_sf_client, "Content-Type", content_type);
        esp_http_client_set_timeout_ms(s_sf_client, 8000);
        if (esp_http_client_open(s_sf_client, write_len) == ESP_OK) {
            esp_http_client_set_timeout_ms(s_sf_client, 1500);
            *out_client = s_sf_client;
            return ESP_OK;
        }
        esp_http_client_close(s_sf_client);
        esp_http_client_cleanup(s_sf_client);
        s_sf_client = NULL;
    }

    s_sf_client = init_sf_post(url, api_key, content_type, 8000);
    if (s_sf_client == NULL) {
        return ESP_ERR_NO_MEM;
    }
    esp_err_t err = esp_http_client_open(s_sf_client, write_len);
    if (err != ESP_OK) {
        esp_http_client_close(s_sf_client);
        esp_http_client_cleanup(s_sf_client);
        s_sf_client = NULL;
        return err;
    }
    esp_http_client_set_timeout_ms(s_sf_client, 1500);
    *out_client = s_sf_client;
    return ESP_OK;
}

static void finish_sf_post(bool keep_alive_ok)
{
    if (!keep_alive_ok && s_sf_client != NULL) {
        esp_http_client_close(s_sf_client);
        esp_http_client_cleanup(s_sf_client);
        s_sf_client = NULL;
    }
}

static void build_wav_header(uint8_t hdr[44], uint32_t pcm_bytes, uint32_t sample_rate)
{
    const uint32_t riff_size = 36u + pcm_bytes;
    const uint32_t byte_rate = sample_rate * 2u;
    memcpy(hdr + 0, "RIFF", 4);
    hdr[4] = (uint8_t)(riff_size & 0xffu);
    hdr[5] = (uint8_t)((riff_size >> 8) & 0xffu);
    hdr[6] = (uint8_t)((riff_size >> 16) & 0xffu);
    hdr[7] = (uint8_t)((riff_size >> 24) & 0xffu);
    memcpy(hdr + 8, "WAVEfmt ", 8);
    hdr[16] = 16; hdr[17] = 0; hdr[18] = 0; hdr[19] = 0; // Subchunk1Size = 16
    hdr[20] = 1;  hdr[21] = 0;                           // AudioFormat = 1 (PCM)
    hdr[22] = 1;  hdr[23] = 0;                           // NumChannels = 1
    hdr[24] = (uint8_t)(sample_rate & 0xffu);
    hdr[25] = (uint8_t)((sample_rate >> 8) & 0xffu);
    hdr[26] = (uint8_t)((sample_rate >> 16) & 0xffu);
    hdr[27] = (uint8_t)((sample_rate >> 24) & 0xffu);
    hdr[28] = (uint8_t)(byte_rate & 0xffu);
    hdr[29] = (uint8_t)((byte_rate >> 8) & 0xffu);
    hdr[30] = (uint8_t)((byte_rate >> 16) & 0xffu);
    hdr[31] = (uint8_t)((byte_rate >> 24) & 0xffu);
    hdr[32] = 2;  hdr[33] = 0;                           // BlockAlign = 2
    hdr[34] = 16; hdr[35] = 0;                           // BitsPerSample = 16
    memcpy(hdr + 36, "data", 4);
    hdr[40] = (uint8_t)(pcm_bytes & 0xffu);
    hdr[41] = (uint8_t)((pcm_bytes >> 8) & 0xffu);
    hdr[42] = (uint8_t)((pcm_bytes >> 16) & 0xffu);
    hdr[43] = (uint8_t)((pcm_bytes >> 24) & 0xffu);
}

esp_err_t cloud_client_asr(const device_config_t *cfg, const uint8_t *pcm16_16k, size_t pcm_len,
                           char *out_text, size_t out_size, uint32_t *elapsed_ms,
                           const cloud_cancel_t *cancel)
{
    if (elapsed_ms != NULL) *elapsed_ms = 0;
    if (out_text != NULL && out_size > 0) out_text[0] = '\0';
    if (cfg == NULL || cfg->api_key[0] == '\0' || pcm16_16k == NULL || pcm_len == 0 ||
        out_text == NULL || out_size == 0) {
        return ESP_ERR_INVALID_ARG;
    }

    static const char *BOUNDARY = "----IcebreakerForm7MA4YWxkTrZu0gW";
    char *prefix = (char *)alloc_psram_or_heap(384);
    if (prefix == NULL) {
        return ESP_ERR_NO_MEM;
    }
    char suffix[96];
    const int prefix_len = snprintf(
        prefix, 384,
        "--%s\r\n"
        "Content-Disposition: form-data; name=\"model\"\r\n\r\n"
        "%s\r\n"
        "--%s\r\n"
        "Content-Disposition: form-data; name=\"file\"; filename=\"audio.wav\"\r\n"
        "Content-Type: audio/wav\r\n\r\n",
        BOUNDARY, cfg->asr_model, BOUNDARY);
    const int suffix_len = snprintf(suffix, sizeof(suffix), "\r\n--%s--\r\n", BOUNDARY);
    if (prefix_len <= 0 || prefix_len >= 384 ||
        suffix_len <= 0 || suffix_len >= (int)sizeof(suffix)) {
        free(prefix);
        return ESP_ERR_INVALID_SIZE;
    }

    char content_type[96];
    snprintf(content_type, sizeof(content_type), "multipart/form-data; boundary=%s", BOUNDARY);

    const int64_t started = now_ms();
    const int64_t deadline = started + 20000;
    const int total_write = prefix_len + 44 + (int)pcm_len + suffix_len;

    lock_sf();
    esp_http_client_handle_t client = NULL;
    esp_err_t err = open_sf_post(
        "https://api.siliconflow.cn/v1/audio/transcriptions",
        cfg->api_key, content_type, total_write, &client);
    if (err == ESP_OK) {
        err = write_all_cancellable(client, (const uint8_t *)prefix, (size_t)prefix_len, deadline, cancel);
    }
    free(prefix);
    bool keep_ok = false;
    if (err == ESP_OK) {
        uint8_t wav_hdr[44];
        build_wav_header(wav_hdr, (uint32_t)pcm_len, 16000);
        err = write_all_cancellable(client, wav_hdr, sizeof(wav_hdr), deadline, cancel);
        if (err == ESP_OK) err = write_all_cancellable(client, pcm16_16k, pcm_len, deadline, cancel);
        if (err == ESP_OK) err = write_all_cancellable(client, (const uint8_t *)suffix, (size_t)suffix_len, deadline, cancel);
        if (err == ESP_OK) err = fetch_headers_cancellable(client, deadline, cancel);

        const int status = err == ESP_OK ? esp_http_client_get_status_code(client) : 0;
        uint8_t *body = NULL;
        size_t body_len = 0;
        if (err == ESP_OK) {
            err = read_body_cancellable(client, 16 * 1024, &body, &body_len, deadline, cancel);
        }
        keep_ok = (err == ESP_OK && status == 200 && esp_http_client_is_complete_data_received(client));
        if (err == ESP_OK && status != 200) {
            ESP_LOGW(TAG, "ASR HTTP %d", status);
            err = ESP_FAIL;
        }
        if (err == ESP_OK && !local_host_parse_asr_response((const char *)body, out_text, out_size)) {
            err = ESP_FAIL;
        }
        free(body);
    }

    finish_sf_post(keep_ok);
    unlock_sf();
    if (elapsed_ms != NULL) {
        *elapsed_ms = (uint32_t)(now_ms() - started);
    }
    return err;
}

esp_err_t cloud_client_llm(const device_config_t *cfg, const char *request_json,
                           char *out_text, size_t out_size, uint32_t *elapsed_ms,
                           const cloud_cancel_t *cancel)
{
    if (elapsed_ms != NULL) *elapsed_ms = 0;
    if (out_text != NULL && out_size > 0) out_text[0] = '\0';
    if (cfg == NULL || cfg->api_key[0] == '\0' || request_json == NULL ||
        out_text == NULL || out_size == 0) {
        return ESP_ERR_INVALID_ARG;
    }

    const int64_t started = now_ms();
    const int64_t deadline = started + 30000;
    const size_t req_len = strlen(request_json);

    lock_sf();
    esp_http_client_handle_t client = NULL;
    esp_err_t err = open_sf_post(
        "https://api.siliconflow.cn/v1/chat/completions",
        cfg->api_key, "application/json", (int)req_len, &client);
    bool keep_ok = false;
    if (err == ESP_OK) {
        err = write_all_cancellable(client, (const uint8_t *)request_json, req_len, deadline, cancel);
        if (err == ESP_OK) err = fetch_headers_cancellable(client, deadline, cancel);
        const int status = err == ESP_OK ? esp_http_client_get_status_code(client) : 0;
        uint8_t *body = NULL;
        size_t body_len = 0;
        if (err == ESP_OK) {
            err = read_body_cancellable(client, 32 * 1024, &body, &body_len, deadline, cancel);
        }
        keep_ok = (err == ESP_OK && status == 200 && esp_http_client_is_complete_data_received(client));
        if (err == ESP_OK && status != 200) {
            ESP_LOGW(TAG, "LLM HTTP %d", status);
            err = ESP_FAIL;
        }
        if (err == ESP_OK && !local_host_parse_llm_response((const char *)body, out_text, out_size)) {
            err = ESP_FAIL;
        }
        free(body);
    }

    finish_sf_post(keep_ok);
    unlock_sf();
    if (elapsed_ms != NULL) {
        *elapsed_ms = (uint32_t)(now_ms() - started);
    }
    return err;
}

esp_err_t cloud_client_tts(const device_config_t *cfg, const char *text,
                           uint8_t **out_pcm, size_t *out_len, uint32_t *elapsed_ms,
                           const cloud_cancel_t *cancel)
{
    if (elapsed_ms != NULL) *elapsed_ms = 0;
    if (out_pcm != NULL) *out_pcm = NULL;
    if (out_len != NULL) *out_len = 0;
    if (cfg == NULL || cfg->api_key[0] == '\0' || text == NULL || text[0] == '\0' ||
        out_pcm == NULL || out_len == NULL) {
        return ESP_ERR_INVALID_ARG;
    }

    char *req_json = local_host_build_tts_request(cfg->tts_model, cfg->tts_voice, text);
    if (req_json == NULL) {
        return ESP_ERR_NO_MEM;
    }

    const int64_t started = now_ms();
    const int64_t deadline = started + 20000;
    const size_t req_len = strlen(req_json);

    lock_sf();
    esp_http_client_handle_t client = NULL;
    esp_err_t err = open_sf_post(
        "https://api.siliconflow.cn/v1/audio/speech",
        cfg->api_key, "application/json", (int)req_len, &client);
    bool keep_ok = false;
    if (err == ESP_OK) {
        err = write_all_cancellable(client, (const uint8_t *)req_json, req_len, deadline, cancel);
        if (err == ESP_OK) err = fetch_headers_cancellable(client, deadline, cancel);
        const int status = err == ESP_OK ? esp_http_client_get_status_code(client) : 0;
        if (err == ESP_OK && status != 200) {
            ESP_LOGW(TAG, "TTS HTTP %d", status);
            err = ESP_FAIL;
        } else if (err == ESP_OK) {
            size_t cap = 64 * 1024;
            size_t len = 0;
            uint8_t *pcm = alloc_psram_or_heap(cap);
            char *scratch = (char *)alloc_psram_or_heap(4096);
            if (pcm == NULL || scratch == NULL) {
                free(pcm);
                free(scratch);
                err = ESP_ERR_NO_MEM;
            } else {
                while (true) {
                    if (is_cancelled(cancel)) {
                        err = ESP_ERR_INVALID_STATE;
                        break;
                    }
                    if (now_ms() >= deadline) {
                        err = ESP_ERR_TIMEOUT;
                        break;
                    }
                    const int r = esp_http_client_read(client, scratch, 4096);
                    if (r == -ESP_ERR_HTTP_EAGAIN) {
                        continue;
                    }
                    if (r < 0) {
                        err = ESP_FAIL;
                        break;
                    }
                    if (r == 0) {
                        break;
                    }
                    if (len + (size_t)r > CLOUD_MAX_TTS_BYTES) {
                        err = ESP_ERR_INVALID_SIZE;
                        break;
                    }
                    if (len + (size_t)r > cap) {
                        size_t next_cap = cap * 2;
                        while (next_cap < len + (size_t)r) {
                            next_cap *= 2;
                        }
                        if (next_cap > CLOUD_MAX_TTS_BYTES) {
                            next_cap = CLOUD_MAX_TTS_BYTES;
                        }
                        uint8_t *next = realloc_psram_or_heap(pcm, next_cap);
                        if (next == NULL) {
                            err = ESP_ERR_NO_MEM;
                            break;
                        }
                        pcm = next;
                        cap = next_cap;
                    }
                    memcpy(pcm + len, scratch, (size_t)r);
                    len += (size_t)r;
                }
                free(scratch);
                keep_ok = (err == ESP_OK && esp_http_client_is_complete_data_received(client));
                len &= ~(size_t)1u;
                if (err == ESP_OK && len == 0) {
                    err = ESP_FAIL;
                }
                if (err == ESP_OK) {
                    *out_pcm = pcm;
                    *out_len = len;
                } else {
                    free(pcm);
                }
            }
        }
    }

    free(req_json);
    finish_sf_post(keep_ok);
    unlock_sf();
    if (elapsed_ms != NULL) {
        *elapsed_ms = (uint32_t)(now_ms() - started);
    }
    return err;
}
