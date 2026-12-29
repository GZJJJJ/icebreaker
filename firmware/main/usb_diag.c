#include <stdbool.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>

#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "usb/usb_host.h"
#include "usb/uvc_host.h"

#include "usb_diag.h"

static const char *TAG = "usb_diag";

#define CAMERA_WIDTH 320
#define CAMERA_HEIGHT 240
#define CAMERA_FPS 25.0f
#define CAMERA_FRAME_SIZE (128 * 1024)
#define CAPTURE_WAIT_US (8LL * 1000000LL)
#define COLD_WARMUP_FRAMES 6u
#define MAX_CONSECUTIVE_XFER_ERRORS 3u
#define MAX_TRAILING_ZERO_BYTES 64u

static atomic_bool s_frame_ready;
static atomic_bool s_stream_fatal;
static atomic_bool s_capture_requested;
static atomic_bool s_capture_busy;
static atomic_bool s_capture_cancelled;
static atomic_bool s_capture_armed;
static atomic_uint s_skip_frames;
static atomic_uint s_transfer_errors;
static atomic_uint_least32_t s_keepalive_ms;

static char s_capture_id[33];
static uint8_t *s_snapshot_buffer;
static size_t s_snapshot_length;
static unsigned s_snapshot_width;
static unsigned s_snapshot_height;
static usb_diag_capture_callback_t s_capture_callback;
static TaskHandle_t s_snapshot_task;
static uvc_host_stream_hdl_t s_stream;
static uint32_t s_warm_keepalive_ms;
static _Atomic(const char *) s_last_error = "";

static void notify_snapshot_task(void)
{
    TaskHandle_t task = s_snapshot_task;
    if (task == NULL) {
        return;
    }
    if (xPortInIsrContext()) {
        BaseType_t higher_priority_woken = pdFALSE;
        vTaskNotifyGiveFromISR(task, &higher_priority_woken);
        if (higher_priority_woken == pdTRUE) {
            portYIELD_FROM_ISR();
        }
    } else {
        xTaskNotifyGive(task);
    }
}

static bool frame_callback(const uvc_host_frame_t *frame, void *user_ctx)
{
    (void)user_ctx;
    if (!atomic_load(&s_capture_armed) || atomic_load(&s_frame_ready) ||
        atomic_load(&s_capture_cancelled)) {
        return true;
    }
    size_t effective_len = frame->data_len;
    unsigned trimmed = 0;
    while (effective_len >= 4 && trimmed < MAX_TRAILING_ZERO_BYTES &&
           frame->data[effective_len - 1] == 0x00) {
        --effective_len;
        ++trimmed;
    }
    if (effective_len >= 4 && frame->data[0] == 0xff && frame->data[1] == 0xd8 &&
        frame->data[effective_len - 2] == 0xff && frame->data[effective_len - 1] == 0xd9) {
        atomic_store(&s_transfer_errors, 0);
        if (s_snapshot_buffer == NULL || effective_len > CAMERA_FRAME_SIZE) {
            ESP_LOGE(TAG, "UVC snapshot is too large: %u bytes", (unsigned)effective_len);
            return true;
        }
        unsigned remaining_skip = atomic_load(&s_skip_frames);
        while (remaining_skip > 0) {
            if (atomic_compare_exchange_weak(&s_skip_frames, &remaining_skip, remaining_skip - 1)) {
                return true;
            }
        }
        memcpy(s_snapshot_buffer, frame->data, effective_len);
        s_snapshot_length = effective_len;
        s_snapshot_width = frame->vs_format.h_res;
        s_snapshot_height = frame->vs_format.v_res;
        ESP_LOGI(TAG, "UVC snapshot JPEG ready: %u bytes (%ux%u, trimmed=%u)",
                 (unsigned)effective_len, frame->vs_format.h_res, frame->vs_format.v_res, trimmed);
        atomic_store(&s_last_error, "ok");
        atomic_store(&s_capture_armed, false);
        atomic_store(&s_frame_ready, true);
        notify_snapshot_task();
    } else {
        ESP_LOGW(TAG, "Ignoring incomplete UVC frame: %u bytes", (unsigned)frame->data_len);
    }
    return true;
}

static void stream_callback(const uvc_host_stream_event_data_t *event, void *user_ctx)
{
    (void)user_ctx;
    if (event->type == UVC_HOST_DEVICE_DISCONNECTED) {
        ESP_LOGW(TAG, "UVC camera disconnected");
        atomic_store(&s_last_error, "uvc_disconnected");
        atomic_store(&s_stream_fatal, true);
        notify_snapshot_task();
    } else if (event->type == UVC_HOST_TRANSFER_ERROR) {
        const unsigned errs = atomic_fetch_add(&s_transfer_errors, 1) + 1u;
        ESP_LOGW(TAG, "UVC transfer error (%u/%u): %s", errs,
                 (unsigned)MAX_CONSECUTIVE_XFER_ERRORS,
                 esp_err_to_name(event->transfer_error.error));
        if (errs >= MAX_CONSECUTIVE_XFER_ERRORS) {
            atomic_store(&s_last_error, "uvc_xfer_err");
            atomic_store(&s_stream_fatal, true);
            notify_snapshot_task();
        }
    } else if (event->type == UVC_HOST_FRAME_BUFFER_OVERFLOW) {
        ESP_LOGW(TAG, "UVC frame buffer overflow; waiting for next frame");
    } else if (event->type == UVC_HOST_FRAME_BUFFER_UNDERFLOW) {
        ESP_LOGW(TAG, "UVC frame buffer underflow; waiting for next frame");
    }
}

static void usb_lib_task(void *arg)
{
    (void)arg;
    while (true) {
        uint32_t event_flags;
        ESP_ERROR_CHECK(usb_host_lib_handle_events(portMAX_DELAY, &event_flags));
        if (event_flags & USB_HOST_LIB_EVENT_FLAGS_NO_CLIENTS) {
            usb_host_device_free_all();
        }
    }
}

static void release_idle_buffer_if_closed(uvc_host_stream_hdl_t stream)
{
    if (stream == NULL && s_snapshot_buffer != NULL) {
        free(s_snapshot_buffer);
        s_snapshot_buffer = NULL;
    }
}

static void close_uvc_stream(uvc_host_stream_hdl_t *stream)
{
    if (stream == NULL || *stream == NULL) {
        return;
    }
    atomic_store(&s_capture_armed, false);
    uvc_host_stream_stop(*stream);
    esp_err_t close_res = uvc_host_stream_close(*stream);
    for (int attempt = 0; attempt < 3 && close_res != ESP_OK; ++attempt) {
        vTaskDelay(pdMS_TO_TICKS(50));
        close_res = uvc_host_stream_close(*stream);
        if (close_res != ESP_OK && attempt == 0) {
            // Drain any frame buffer left in-flight when streaming flipped false across callbacks.
            uvc_host_stream_start(*stream);
            vTaskDelay(pdMS_TO_TICKS(20));
            uvc_host_stream_stop(*stream);
            close_res = uvc_host_stream_close(*stream);
        }
    }
    if (close_res != ESP_OK) {
        ESP_LOGW(TAG, "UVC stream close failed (%s); keeping handle for retry",
                 esp_err_to_name(close_res));
        return;
    }
    *stream = NULL;
}

static void snapshot_task(void *arg)
{
    (void)arg;
    const uvc_host_stream_config_t stream_config = {
        .event_cb = stream_callback,
        .frame_cb = frame_callback,
        .user_ctx = NULL,
        .usb = {
            .dev_addr = UVC_HOST_ANY_DEV_ADDR,
            .vid = UVC_HOST_ANY_VID,
            .pid = UVC_HOST_ANY_PID,
            .uvc_stream_index = 0,
        },
        .vs_format = {
            .h_res = CAMERA_WIDTH,
            .v_res = CAMERA_HEIGHT,
            .fps = CAMERA_FPS,
            .format = UVC_VS_FORMAT_MJPEG,
        },
        .advanced = {
            .number_of_frame_buffers = 3,
            .frame_size = CAMERA_FRAME_SIZE,
            .frame_heap_caps = MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT,
            .number_of_urbs = 4,
            .urb_size = 10 * 1024,
        },
    };

    while (true) {
        if (!atomic_load(&s_capture_requested)) {
            if (s_stream != NULL) {
                if (atomic_load(&s_capture_cancelled) || atomic_load(&s_stream_fatal) ||
                    s_warm_keepalive_ms == 0) {
                    close_uvc_stream(&s_stream);
                    release_idle_buffer_if_closed(s_stream);
                    continue;
                }
                ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(s_warm_keepalive_ms));
                if (!atomic_load(&s_capture_requested) || atomic_load(&s_capture_cancelled) ||
                    atomic_load(&s_stream_fatal)) {
                    close_uvc_stream(&s_stream);
                    release_idle_buffer_if_closed(s_stream);
                }
            } else {
                release_idle_buffer_if_closed(s_stream);
                ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
            }
            continue;
        }

        if (!atomic_exchange(&s_capture_requested, false)) {
            continue;
        }

        char capture_id[33];
        memcpy(capture_id, s_capture_id, sizeof(capture_id));
        const uint32_t keepalive_ms = atomic_load(&s_keepalive_ms);

        if (atomic_load(&s_capture_cancelled)) {
            atomic_store(&s_last_error, "uvc_cancelled");
            close_uvc_stream(&s_stream);
            release_idle_buffer_if_closed(s_stream);
            atomic_store(&s_capture_busy, false);
            continue;
        }

        if (s_snapshot_buffer == NULL) {
            s_snapshot_buffer = heap_caps_malloc(CAMERA_FRAME_SIZE, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
            if (s_snapshot_buffer == NULL) {
                atomic_store(&s_last_error, "uvc_oom");
                close_uvc_stream(&s_stream);
                if (s_capture_callback != NULL) {
                    s_capture_callback(capture_id, NULL, 0, 0, 0);
                }
                atomic_store(&s_capture_busy, false);
                continue;
            }
        }

        if (s_stream != NULL && atomic_load(&s_stream_fatal)) {
            close_uvc_stream(&s_stream);
        }

        const bool cold_open = (s_stream == NULL);
        if (cold_open) {
            atomic_store(&s_stream_fatal, false);
            atomic_store(&s_transfer_errors, 0);
            esp_err_t open_result = uvc_host_stream_open(&stream_config, pdMS_TO_TICKS(5000), &s_stream);
            if (open_result != ESP_OK && !atomic_load(&s_capture_cancelled)) {
                ESP_LOGW(TAG, "UVC stream open failed (%s); retrying once", esp_err_to_name(open_result));
                s_stream = NULL;
                vTaskDelay(pdMS_TO_TICKS(150));
                if (!atomic_load(&s_capture_cancelled)) {
                    open_result = uvc_host_stream_open(&stream_config, pdMS_TO_TICKS(5000), &s_stream);
                }
            }
            if (open_result != ESP_OK) {
                ESP_LOGE(TAG, "UVC stream open failed: %s", esp_err_to_name(open_result));
                atomic_store(&s_last_error,
                             open_result == ESP_ERR_NOT_FOUND ? "uvc_open_not_found" :
                             open_result == ESP_ERR_TIMEOUT ? "uvc_open_timeout" : "uvc_open_failed");
                s_stream = NULL;
                release_idle_buffer_if_closed(s_stream);
                if (s_capture_callback != NULL) {
                    s_capture_callback(capture_id, NULL, 0, 0, 0);
                }
                atomic_store(&s_capture_busy, false);
                continue;
            }

            uvc_host_stream_format_t selected;
            if (uvc_host_stream_format_get(s_stream, &selected) == ESP_OK) {
                ESP_LOGI(TAG, "UVC stream selected: %ux%u %.1ffps format=%d",
                         selected.h_res, selected.v_res, selected.fps, selected.format);
            }
            const esp_err_t start_result = atomic_load(&s_capture_cancelled) ? ESP_FAIL : uvc_host_stream_start(s_stream);
            if (start_result != ESP_OK) {
                ESP_LOGE(TAG, "UVC stream start failed: %s", esp_err_to_name(start_result));
                atomic_store(&s_last_error,
                             atomic_load(&s_capture_cancelled) ? "uvc_cancelled" : "uvc_start_failed");
                uvc_host_stream_close(s_stream);
                s_stream = NULL;
                release_idle_buffer_if_closed(s_stream);
                if (s_capture_callback != NULL) {
                    s_capture_callback(capture_id, NULL, 0, 0, 0);
                }
                atomic_store(&s_capture_busy, false);
                continue;
            }
            atomic_store(&s_skip_frames, COLD_WARMUP_FRAMES);
        } else {
            atomic_store(&s_transfer_errors, 0);
            atomic_store(&s_skip_frames, 0);
        }

        atomic_store(&s_frame_ready, false);
        atomic_store(&s_capture_armed, true);

        const int64_t deadline = esp_timer_get_time() + CAPTURE_WAIT_US;
        bool timed_out = false;
        while (!atomic_load(&s_frame_ready) && !atomic_load(&s_stream_fatal) &&
               !atomic_load(&s_capture_cancelled)) {
            const int64_t rem_us = deadline - esp_timer_get_time();
            if (rem_us <= 0) {
                timed_out = true;
                break;
            }
            TickType_t ticks = pdMS_TO_TICKS((uint32_t)(rem_us / 1000));
            if (ticks == 0) {
                ticks = 1;
            }
            ulTaskNotifyTake(pdTRUE, ticks);
        }
        atomic_store(&s_capture_armed, false);

        const bool got_frame = atomic_load(&s_frame_ready) && !atomic_load(&s_capture_cancelled);
        const bool keep_warm = got_frame && keepalive_ms > 0 && !atomic_load(&s_stream_fatal);
        if (!keep_warm) {
            close_uvc_stream(&s_stream);
        }
        s_warm_keepalive_ms = keep_warm ? keepalive_ms : 0;

        if (got_frame) {
            ESP_LOGI(TAG, "UVC snapshot validation: JPEG SOI/EOI present%s",
                     keep_warm ? " (stream warm)" : "");
            if (s_capture_callback != NULL) {
                s_capture_callback(capture_id, s_snapshot_buffer, s_snapshot_length,
                                   s_snapshot_width, s_snapshot_height);
            }
        } else {
            if (atomic_load(&s_capture_cancelled)) {
                atomic_store(&s_last_error, "uvc_cancelled");
            } else if (timed_out) {
                atomic_store(&s_last_error, "uvc_timeout");
            }
            ESP_LOGE(TAG, "UVC snapshot failed (%s) before a complete JPEG frame",
                     atomic_load(&s_last_error));
            if (s_capture_callback != NULL) {
                s_capture_callback(capture_id, NULL, 0, 0, 0);
            }
        }
        release_idle_buffer_if_closed(s_stream);
        atomic_store(&s_capture_busy, false);
    }
}

esp_err_t usb_diag_start(usb_diag_capture_callback_t callback)
{
    if (callback == NULL) return ESP_ERR_INVALID_ARG;
    s_capture_callback = callback;
    s_stream = NULL;
    s_warm_keepalive_ms = 0;
    const usb_host_config_t host_config = {
        .skip_phy_setup = false,
        .root_port_unpowered = false,
        .intr_flags = ESP_INTR_FLAG_LEVEL1,
    };
    esp_err_t result = usb_host_install(&host_config);
    if (result != ESP_OK) {
        ESP_LOGE(TAG, "USB host install failed: %s", esp_err_to_name(result));
        return result;
    }
    if (xTaskCreatePinnedToCore(usb_lib_task, "usb_lib", 4096, NULL, 10, NULL, 0) != pdPASS) {
        return ESP_ERR_NO_MEM;
    }

    const uvc_host_driver_config_t driver_config = {
        .driver_task_stack_size = 4096,
        .driver_task_priority = 10,
        .xCoreID = 0,
        .create_background_task = true,
        .event_cb = NULL,
        .user_ctx = NULL,
    };
    result = uvc_host_install(&driver_config);
    if (result != ESP_OK) {
        ESP_LOGE(TAG, "UVC driver install failed: %s", esp_err_to_name(result));
        return result;
    }
    if (xTaskCreatePinnedToCore(snapshot_task, "uvc_snapshot", 8192, NULL, 9, &s_snapshot_task, 0) != pdPASS) {
        return ESP_ERR_NO_MEM;
    }
    ESP_LOGI(TAG, "USB host UVC snapshot ready (waiting for explicit capture)");
    return ESP_OK;
}

esp_err_t usb_diag_request_capture_ex(const char *capture_id, uint32_t keepalive_ms)
{
    if (capture_id == NULL || strlen(capture_id) != 32) return ESP_ERR_INVALID_ARG;
    for (size_t i = 0; i < 32; ++i) {
        if (!((capture_id[i] >= '0' && capture_id[i] <= '9') ||
              (capture_id[i] >= 'a' && capture_id[i] <= 'f'))) return ESP_ERR_INVALID_ARG;
    }
    bool expected = false;
    if (!atomic_compare_exchange_strong(&s_capture_busy, &expected, true)) {
        return ESP_ERR_INVALID_STATE;
    }
    memcpy(s_capture_id, capture_id, sizeof(s_capture_id));
    atomic_store(&s_keepalive_ms, keepalive_ms);
    atomic_store(&s_capture_cancelled, false);
    atomic_store(&s_capture_requested, true);
    notify_snapshot_task();
    return ESP_OK;
}

esp_err_t usb_diag_request_capture(const char *capture_id)
{
    return usb_diag_request_capture_ex(capture_id, 0);
}

void usb_diag_cancel_capture(void)
{
    atomic_store(&s_capture_cancelled, true);
    notify_snapshot_task();
}

const char *usb_diag_last_error(void)
{
    const char *err = atomic_load(&s_last_error);
    return err != NULL ? err : "";
}
