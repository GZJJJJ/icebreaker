#pragma once

#include "esp_err.h"
#include <stddef.h>
#include <stdint.h>

typedef void (*usb_diag_capture_callback_t)(const char *capture_id, const uint8_t *data, size_t length,
                                            unsigned width, unsigned height);

esp_err_t usb_diag_start(usb_diag_capture_callback_t callback);
esp_err_t usb_diag_request_capture(const char *capture_id);
esp_err_t usb_diag_request_capture_ex(const char *capture_id, uint32_t keepalive_ms);
void usb_diag_cancel_capture(void);
const char *usb_diag_last_error(void);
