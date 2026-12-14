#include <assert.h>
#include <setjmp.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdbool.h>
#include <stdint.h>

#define pdMS_TO_TICKS(ms) (ms)
#define pdFALSE 0
#define tskNO_AFFINITY (-1)
static unsigned allocations;
static void tracked_free(void *pointer) { if (pointer) --allocations; free(pointer); }
#define free tracked_free
#include "../main/usb_diag.c"
#undef free

enum { VALID, PADDING_TRIM, OVERFLOW_RECOVER, OPEN_FAIL, START_FAIL, TIMEOUT, CANCEL_OPEN, CANCEL_STREAM, TRANSFER_ERROR };
static int mode;
static jmp_buf idle;
static unsigned opens, starts, closes, callbacks, successes, frames;
static bool streaming;
static int64_t now;
static const char *id = "0123456789abcdef0123456789abcdef";

int xPortInIsrContext(void) { return 0; }
BaseType_t xTaskNotifyGive(TaskHandle_t task) { (void)task; return pdPASS; }
void vTaskNotifyGiveFromISR(TaskHandle_t task, BaseType_t *woken)
{
    (void)task;
    if (woken) *woken = pdFALSE;
}
void vTaskDelay(TickType_t ticks) { now += (int64_t)ticks * 1000; }

void *heap_caps_malloc(size_t size, unsigned caps)
{
    (void)caps;
    void *pointer = malloc(size);
    if (pointer) ++allocations;
    return pointer;
}

BaseType_t xTaskCreate(void (*task)(void *), const char *name, unsigned stack,
                       void *arg, unsigned priority, void *handle)
{
    (void)task; (void)name; (void)stack; (void)arg; (void)priority;
    if (handle != NULL) *(TaskHandle_t *)handle = (TaskHandle_t)1;
    return pdPASS;
}

esp_err_t usb_host_install(const usb_host_config_t *config) { (void)config; return ESP_OK; }
esp_err_t usb_host_lib_handle_events(uint32_t timeout, uint32_t *flags)
{ (void)timeout; *flags = 0; return ESP_OK; }
void usb_host_device_free_all(void) {}
esp_err_t uvc_host_install(const uvc_host_driver_config_t *config) { (void)config; return ESP_OK; }
esp_err_t uvc_host_stream_open(const uvc_host_stream_config_t *config, uint32_t timeout, uvc_host_stream_hdl_t *stream)
{
    assert(config->vs_format.h_res == 320 && timeout == 5000);
    assert(config->advanced.number_of_frame_buffers == 3);
    ++opens;
    if (mode == CANCEL_OPEN) usb_diag_cancel_capture();
    *stream = (void *)1;
    return mode == OPEN_FAIL ? ESP_FAIL : ESP_OK;
}
esp_err_t uvc_host_stream_format_get(uvc_host_stream_hdl_t stream, uvc_host_stream_format_t *format)
{ (void)stream; *format = (uvc_host_stream_format_t){320, 240, 25, 1}; return ESP_OK; }
esp_err_t uvc_host_stream_start(uvc_host_stream_hdl_t stream)
{ (void)stream; ++starts; streaming = mode != START_FAIL; frames = 0; return streaming ? ESP_OK : ESP_FAIL; }
esp_err_t uvc_host_stream_stop(uvc_host_stream_hdl_t stream) { (void)stream; streaming = false; return ESP_OK; }
esp_err_t uvc_host_stream_close(uvc_host_stream_hdl_t stream) { (void)stream; ++closes; return ESP_OK; }
int64_t esp_timer_get_time(void) { return now; }

static bool wait_should_close_warm;
uint32_t ulTaskNotifyTake(BaseType_t clear, TickType_t ticks)
{
    (void)clear;
    const TickType_t step = ticks == portMAX_DELAY ? 50 : (ticks > 50 ? 50 : ticks);
    now += (int64_t)step * 1000;
    if (!s_capture_busy && (!streaming || wait_should_close_warm)) {
        if (!streaming) longjmp(idle, 1);
        return 0; // Let idle loop time out warm keepalive and close stream.
    }
    if (!s_capture_busy && streaming) {
        longjmp(idle, 2); // Pause while warm stream stays open for next capture.
    }
    if (!streaming) return 0;
    if (mode == CANCEL_STREAM) { usb_diag_cancel_capture(); return 1; }
    if (mode == TRANSFER_ERROR) {
        const uvc_host_stream_event_data_t error = {.type = UVC_HOST_TRANSFER_ERROR};
        stream_callback(&error, NULL);
        return 0;
    }
    if (mode == OVERFLOW_RECOVER && frames == 0) {
        const uvc_host_stream_event_data_t ovf = {.type = UVC_HOST_FRAME_BUFFER_OVERFLOW};
        stream_callback(&ovf, NULL);
    }
    if (mode != VALID && mode != PADDING_TRIM && mode != OVERFLOW_RECOVER) return 0;

    uint8_t bytes[14] = {0xff, 0xd8, 0, 0, 0xff, 0xd9, 0, 0, 0, 0, 0, 0, 0, 0};
    ++frames;
    const size_t valid_len = mode == PADDING_TRIM ? sizeof(bytes) : 6u;
    uvc_host_frame_t frame = {.data = bytes, .data_len = frames == 1 ? 3 : valid_len,
                              .vs_format = {320, 240, 25, 1}};
    assert(frame_callback(&frame, NULL));
    memset(bytes, 0, sizeof(bytes)); // Callback must copy, not retain the driver's buffer.
    return 1;
}

static void callback(const char *capture_id, const uint8_t *data, size_t length, unsigned width, unsigned height)
{
    ++callbacks;
    assert(strcmp(capture_id, id) == 0);
    if (atomic_load(&s_keepalive_ms) == 0) {
        assert(!streaming);
    }
    if (data) {
        ++successes;
        assert(length == 6 && width == 320 && height == 240);
        assert(data[0] == 0xff && data[1] == 0xd8 && data[5] == 0xd9);
    }
}

static void run_task(bool expect_idle_closed)
{
    wait_should_close_warm = expect_idle_closed;
    if (setjmp(idle) == 0) snapshot_task(NULL);
    assert(!s_capture_busy);
    if (expect_idle_closed) {
        assert(!streaming && allocations == 0 && s_snapshot_buffer == NULL);
    } else {
        assert(streaming && allocations == 1 && s_snapshot_buffer != NULL);
    }
}

int main(void)
{
    (void)TAG;
    assert(usb_diag_start(callback) == ESP_OK);
    run_task(true);
    assert(opens == 0 && starts == 0 && callbacks == 0); // Boot never captures.
    assert(usb_diag_request_capture("invalid") == ESP_ERR_INVALID_ARG);
    assert(usb_diag_request_capture(id) == ESP_OK);
    assert(usb_diag_request_capture(id) == ESP_ERR_INVALID_STATE);
    usb_diag_cancel_capture();
    run_task(true);
    assert(opens == 0 && callbacks == 0); // Cancel queued request before USB opens.
    for (mode = VALID; mode <= TRANSFER_ERROR; ++mode) {
        assert(usb_diag_request_capture(id) == ESP_OK);
        run_task(true);
    }
    // VALID + PADDING_TRIM + OVERFLOW_RECOVER succeed (successes=3); OPEN_FAIL retries once (opens=10);
    // CANCEL_OPEN skips start (starts=7); the 8 successful opens all close (closes=8).
    assert(opens == 10 && starts == 7 && closes == 8 && callbacks == 9 && successes == 3);
    assert(strcmp(usb_diag_last_error(), "uvc_xfer_err") == 0);

    // Warm preview keepalive reuses open UVC stream on consecutive capture, then closes cleanly on timeout.
    mode = VALID;
    const unsigned opens_before_warm = opens;
    const unsigned closes_before_warm = closes;
    assert(usb_diag_request_capture_ex(id, 3000) == ESP_OK);
    run_task(false);
    assert(opens == opens_before_warm + 1 && closes == closes_before_warm && successes == 4);
    assert(strcmp(usb_diag_last_error(), "ok") == 0);

    assert(usb_diag_request_capture_ex(id, 3000) == ESP_OK);
    run_task(false);
    assert(opens == opens_before_warm + 1 && closes == closes_before_warm && successes == 5);

    // Keepalive timeout expires -> stream stops/closes and snapshot buffer freed.
    run_task(true);
    assert(closes == closes_before_warm + 1);
    puts("PASS: no boot capture, consent ID, busy, cancel, overflow recover, warm keepalive, errors");
}
