#include "audio_player.h"

#include <stdatomic.h>
#include <stdlib.h>

#include "board.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "freertos/task.h"

typedef struct {
    uint8_t *pcm;
    size_t length;
    bool listen_for_replies;
} playback_t;

static QueueHandle_t s_queue;
static SemaphoreHandle_t s_gate;
static void (*s_callback)(audio_player_event_t event);
static atomic_bool s_busy;
static atomic_bool s_cancelled;
static atomic_uint s_bytes_written;
static atomic_uint s_failures;
static atomic_uint s_interrupt_us;
static atomic_uint s_listen_window;
static unsigned s_window_seq; // Owned by the single playback task.
static const int16_t s_silence[4800];

static bool quiet_pcm(const int16_t *samples, size_t count)
{
    uint64_t sum = 0;
    for (size_t i = 0; i < count; ++i) sum += (int32_t)samples[i] * samples[i];
    return sum <= count * 180u * 180u;
}

static void player_task(void *arg)
{
    playback_t playback;
    while (xQueueReceive(s_queue, &playback, portMAX_DELAY) == pdTRUE) {
        xSemaphoreTake(s_gate, portMAX_DELAY);
        esp_err_t result = ESP_OK;
        bool started = false;
        if (!s_cancelled) {
            result = board_start_audio();
            started = result == ESP_OK;
            if (result == ESP_OK && s_callback != NULL) {
                s_callback(AUDIO_PLAYER_STARTED);
            }
        }
        xSemaphoreGive(s_gate);

        const int16_t *samples = (const int16_t *)playback.pcm;
        const size_t count = playback.length / sizeof(int16_t);
        const size_t stride = playback.listen_for_replies ? 480 : 2048;
        size_t quiet_samples = 0;
        for (size_t offset = 0; offset < count && result == ESP_OK && !s_cancelled; offset += stride) {
            const size_t chunk = count - offset > stride ? stride : count - offset;
            if (playback.listen_for_replies) {
                if (!quiet_pcm(samples + offset, chunk)) {
                    quiet_samples = 0;
                    s_listen_window = 0;
                } else {
                    // After 200 ms of naturally quiet PCM, the speaker echo has decayed.
                    if (quiet_samples >= 4800 && !s_listen_window && !s_cancelled) {
                        if (++s_window_seq == 0) ++s_window_seq;
                        s_listen_window = s_window_seq;
                    }
                    quiet_samples += chunk;
                }
            }
            // Never re-enable the codec or amplifier here; stop must stay effective.
            result = board_play_pcm_mono(samples + offset, chunk);
            if (result == ESP_OK) {
                s_bytes_written += chunk * sizeof(int16_t);
            }
        }
        s_listen_window = 0;
        // Drain DMA, also after cancellation (while muted), before accepting new PCM.
        if (started && result == ESP_OK) {
            result = board_play_pcm_mono(s_silence, 4800);
        }

        xSemaphoreTake(s_gate, portMAX_DELAY);
        board_stop_audio();
        free(playback.pcm);
        if (result != ESP_OK) {
            s_failures++;
        }
        if (s_callback != NULL) {
            s_callback(s_cancelled ? AUDIO_PLAYER_INTERRUPTED :
                       result == ESP_OK ? AUDIO_PLAYER_FINISHED : AUDIO_PLAYER_FAILED);
        }
        s_busy = false;
        xSemaphoreGive(s_gate);
    }
}

esp_err_t audio_player_init(void (*callback)(audio_player_event_t event))
{
    s_callback = callback;
    s_gate = xSemaphoreCreateMutex();
    s_queue = xQueueCreate(1, sizeof(playback_t));
    if (s_gate == NULL || s_queue == NULL) {
        if (s_gate != NULL) {
            vSemaphoreDelete(s_gate);
        }
        if (s_queue != NULL) {
            vQueueDelete(s_queue);
        }
        return ESP_ERR_NO_MEM;
    }
    if (xTaskCreate(player_task, "audio_player", 8192, NULL, 6, NULL) != pdPASS) {
        vSemaphoreDelete(s_gate);
        vQueueDelete(s_queue);
        return ESP_ERR_NO_MEM;
    }
    return ESP_OK;
}

static esp_err_t queue_playback(uint8_t *pcm, size_t length, bool listen_for_replies)
{
    if (pcm == NULL || length == 0 || length % sizeof(int16_t) != 0) {
        return ESP_ERR_INVALID_ARG;
    }
    xSemaphoreTake(s_gate, portMAX_DELAY);
    esp_err_t result = ESP_ERR_INVALID_STATE;
    if (!s_busy) {
        const playback_t playback = {.pcm = pcm, .length = length, .listen_for_replies = listen_for_replies};
        s_cancelled = false;
        s_busy = true;
        if (xQueueSend(s_queue, &playback, 0) == pdTRUE) {
            result = ESP_OK;
        } else {
            s_busy = false;
        }
    }
    xSemaphoreGive(s_gate);
    return result;
}

esp_err_t audio_player_submit(uint8_t *pcm, size_t length) { return queue_playback(pcm, length, false); }
esp_err_t audio_player_submit_host(uint8_t *pcm, size_t length) { return queue_playback(pcm, length, true); }
unsigned audio_player_listen_window(void) { return s_listen_window; }

void audio_player_stop(void)
{
    const int64_t started = esp_timer_get_time();
    xSemaphoreTake(s_gate, portMAX_DELAY);
    s_cancelled = true;
    s_listen_window = 0;
    board_stop_audio();
    xSemaphoreGive(s_gate);
    s_interrupt_us = (unsigned)(esp_timer_get_time() - started);
}

bool audio_player_busy(void) { return s_busy; }
uint32_t audio_player_bytes_written(void) { return s_bytes_written; }
uint32_t audio_player_failures(void) { return s_failures; }
uint32_t audio_player_interrupt_us(void) { return s_interrupt_us; }
