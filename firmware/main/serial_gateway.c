#include "serial_gateway.h"

#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "driver/uart.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_netif.h"
#include "esp_rom_crc.h"
#include "esp_timer.h"
#include "esp_wifi.h"
#include "cJSON.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "lwip/inet.h"
#include "network_config.h"
#include "gateway_client.h"
#include "board.h"
#include "audio_player.h"
#include "wifi_scan_status.h"

static const uint8_t MAGIC[] = {0x1e, 'I', 'B', 'U', '1'};
enum { HEADER_SIZE = 14, MAX_JSON = 16 * 1024, BAUD = 921600 };
static SemaphoreHandle_t tx_gate;
static atomic_bool connected;
static atomic_uint disconnect_reason;
static vprintf_like_t console_log;
static void (*on_link)(bool);
static void (*on_json)(const char *);

static int console_when_idle(const char *format, va_list args)
{
    return connected || !console_log ? 0 : console_log(format, args);
}

void serial_gateway_wifi_reason(unsigned reason)
{
    disconnect_reason = reason;
}

int serial_gateway_send(char kind, const void *data, size_t length, TickType_t timeout)
{
    if (!connected || !tx_gate || xSemaphoreTake(tx_gate, timeout) != pdTRUE) return -1;
    uint8_t header[HEADER_SIZE];
    memcpy(header, MAGIC, sizeof(MAGIC));
    header[5] = kind;
    uint32_t n = htonl((uint32_t)length);
    uint32_t crc = htonl(length ? esp_rom_crc32_le(0, data, length) : 0);
    memcpy(header + 6, &n, 4);
    memcpy(header + 10, &crc, 4);
    bool sent = uart_write_bytes(UART_NUM_0, header, sizeof(header)) == sizeof(header);
    const uint8_t *bytes = data;
    if (kind == 'B' && length >= 40 && !memcmp(bytes, "IBJPEG1", 8)) {
        // The CH343 receiver can overrun on an uninterrupted JPEG-sized burst.
        for (size_t off = 0; sent && off < length; off += 1024) {
            size_t count = length - off < 1024 ? length - off : 1024;
            sent = uart_write_bytes(UART_NUM_0, bytes + off, count) == (int)count;
            if (sent && off + count < length) {
                sent = uart_wait_tx_done(UART_NUM_0, pdMS_TO_TICKS(200)) == ESP_OK;
                vTaskDelay(1);
            }
        }
    } else if (sent && length) {
        sent = uart_write_bytes(UART_NUM_0, data, length) == (int)length;
    }
    xSemaphoreGive(tx_gate);
    return sent ? (int)length : -1;
}

static void wifi_status(void)
{
    esp_netif_ip_info_t ip = {0};
    wifi_ap_record_t ap = {0};
    const bool wifi_enabled = ICEBREAKER_WIFI_SSID[0] != '\0';
    esp_netif_t *sta = wifi_enabled ? esp_netif_get_handle_from_ifkey("WIFI_STA_DEF") : NULL;
    bool associated = sta && esp_wifi_sta_get_ap_info(&ap) == ESP_OK &&
                      esp_netif_get_ip_info(sta, &ip) == ESP_OK && ip.ip.addr;
    char address[16] = "";
    if (associated) esp_ip4addr_ntoa(&ip.ip, address, sizeof(address));
    cJSON *status = cJSON_CreateObject();
    if (!status) return;
    cJSON_AddBoolToObject(status, "wifi_enabled", wifi_enabled);
    cJSON_AddBoolToObject(status, "sequenced_usb", true);
    cJSON_AddStringToObject(status, "app_state", board_app_status());
    cJSON_AddStringToObject(status, "last_fault", board_last_fault());
    cJSON_AddStringToObject(status, "ssid", associated ? (const char *)ap.ssid : "");
    cJSON_AddStringToObject(status, "target", ICEBREAKER_WIFI_SSID);
    cJSON_AddStringToObject(status, "ip", address);
    cJSON_AddNumberToObject(status, "reason", associated ? 0 : disconnect_reason);
    char nearby[33] = "";
    int rssi = 0;
    unsigned channel = 0;
    unsigned scans = wifi_scan_status(nearby, &rssi, &channel);
    cJSON_AddNumberToObject(status, "scans", scans);
    if (!associated && nearby[0]) cJSON_AddStringToObject(status, "nearby", nearby);
    cJSON_AddBoolToObject(status, "standby", gateway_client_standby());
    cJSON_AddBoolToObject(status, "camera", gateway_client_standby_camera() || gateway_client_vision_enabled());
    activity_state_t state = gateway_client_activity_state();
    const char *stage = state == ACTIVITY_ACTIVE ? "active" : state == ACTIVITY_PAUSED ? "paused" :
                        state == ACTIVITY_ENDED ? "ended" : "none";
    cJSON_AddStringToObject(status, "state", stage);
    unsigned reads, voice_chunks, wake_sent, level;
    board_wake_stats(&reads, &voice_chunks, &wake_sent, &level);
    cJSON_AddNumberToObject(status, "mic_reads", reads);
    cJSON_AddNumberToObject(status, "voice_chunks", voice_chunks);
    cJSON_AddNumberToObject(status, "wake_sent", wake_sent);
    cJSON_AddNumberToObject(status, "level", level);
    cJSON_AddNumberToObject(status, "speaker_bytes", audio_player_bytes_written());
    cJSON_AddNumberToObject(status, "speaker_errors", audio_player_failures());
    char *json = cJSON_PrintUnformatted(status);
    if (json) serial_gateway_send('S', json, strlen(json), pdMS_TO_TICKS(500));
    cJSON_free(json);
    cJSON_Delete(status);
}

static bool read_exact(uint8_t *dest, size_t size)
{
    while (size) {
        int n = uart_read_bytes(UART_NUM_0, dest, size, pdMS_TO_TICKS(400));
        if (n <= 0) return false;
        dest += n;
        size -= n;
    }
    return true;
}

static void reader(void *arg)
{
    uint8_t *payload = arg;
    uint8_t nonce[8] = {0};
    uint32_t last_sequence = 0;
    size_t matched = 0;
    int64_t last_rx = 0, last_status = 0;
    while (true) {
        if (connected && esp_timer_get_time() - last_rx > 9000000) {
            connected = false;
            on_link(false);
        }
        uint8_t next;
        if (!read_exact(&next, 1)) { matched = 0; continue; }
        if (next != MAGIC[matched]) { matched = next == MAGIC[0] ? 1 : 0; continue; }
        if (++matched != sizeof(MAGIC)) continue;
        matched = 0;
        uint8_t tail[9];
        if (!read_exact(tail, sizeof(tail))) continue;
        uint32_t size, crc;
        memcpy(&size, tail + 1, 4);
        memcpy(&crc, tail + 5, 4);
        size = ntohl(size);
        if (size >= MAX_JSON + (tail[0] == 'D' ? 4 : 0) || !read_exact(payload, size) ||
            ntohl(crc) != (size ? esp_rom_crc32_le(0, payload, size) : 0)) continue;
        last_rx = esp_timer_get_time();
        if (tail[0] == 'H' && size == 8) {
            if (connected && !memcmp(payload, nonce, sizeof(nonce))) {
                serial_gateway_send('H', payload, size, portMAX_DELAY);
                continue;
            }
            if (connected) { connected = false; on_link(false); }
            memcpy(nonce, payload, sizeof(nonce));
            last_sequence = 0;
            connected = true;
            on_link(true);
            serial_gateway_send('H', payload, size, portMAX_DELAY);
            last_status = 0;
            wifi_status();
        } else if (connected && tail[0] == 'P' && size == 0) {
            serial_gateway_send('P', NULL, 0, portMAX_DELAY);
            if (last_status == 0 || last_rx - last_status >= 5000000) {
                last_status = last_rx;
                wifi_status();
            }
        } else if (connected && tail[0] == 'D' && size > 4) {
            uint32_t net_sequence;
            memcpy(&net_sequence, payload, 4);
            uint32_t sequence = ntohl(net_sequence);
            if (sequence == last_sequence + 1u) {
                payload[size] = 0;
                on_json((char *)payload + 4);
                last_sequence = sequence;
            }
            if (sequence == last_sequence) serial_gateway_send('K', &net_sequence, 4, portMAX_DELAY);
        } else if (connected && tail[0] == 'T' && size) {
            payload[size] = 0;
            on_json((char *)payload);
            serial_gateway_send('A', &crc, sizeof(crc), portMAX_DELAY);
        }
    }
}

esp_err_t serial_gateway_start(void (*link_changed)(bool), void (*receive_json)(const char *))
{
    uint8_t *payload = heap_caps_malloc(MAX_JSON + 4, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    tx_gate = xSemaphoreCreateMutex();
    if (!payload || !tx_gate) return ESP_ERR_NO_MEM;
    on_link = link_changed;
    on_json = receive_json;
    // UART0 already has the board's console pins and 8N1 format.
    esp_err_t err = uart_driver_install(UART_NUM_0, 8192, 4096, 0, NULL, 0);
    if (err != ESP_OK) return err;
    if ((err = uart_set_baudrate(UART_NUM_0, BAUD)) != ESP_OK) return err;
    console_log = esp_log_set_vprintf(console_when_idle);
    return xTaskCreate(reader, "usb_gateway", 8192, payload, 7, NULL) == pdPASS ? ESP_OK : ESP_ERR_NO_MEM;
}
