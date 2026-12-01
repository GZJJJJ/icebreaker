#pragma once

#include <stdbool.h>
#include <stddef.h>
#include "esp_err.h"
#include "freertos/FreeRTOS.h"

// The board's existing USB-to-UART connection carries the same JSON and
// binary messages as the Wi-Fi gateway, independently of either LAN.
esp_err_t serial_gateway_start(void (*link_changed)(bool), void (*receive_json)(const char *));
int serial_gateway_send(char kind, const void *data, size_t length, TickType_t timeout);
void serial_gateway_wifi_reason(unsigned reason);
