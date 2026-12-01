#pragma once

#include <string.h>

// Copies the best matching AP from the latest completed scan, or an empty name.
unsigned wifi_scan_status(char nearby[33], int *rssi, unsigned *channel);

static inline void wifi_lower_name(char out[33], const char *input)
{
    size_t i = 0;
    for (; i < 32 && input[i]; ++i) {
        char c = input[i];
        out[i] = c >= 'A' && c <= 'Z' ? (char)(c + ('a' - 'A')) : c;
    }
    out[i] = 0;
}

static inline int wifi_candidate_score(const char *ssid, const char *target)
{
    if (!ssid[0] || !target[0]) return 0;
    if (!strcmp(ssid, target)) return 5;
    char name[33], expected[33];
    wifi_lower_name(name, ssid);
    wifi_lower_name(expected, target);
    if (!strcmp(name, expected)) return 4;
    if (!strcmp(expected, "copper") || !strcmp(expected, "cooper")) {
        const char *other = !strcmp(expected, "copper") ? "cooper" : "copper";
        if (!strcmp(name, other)) return 3;
        if (strstr(name, expected)) return 2;
        if (strstr(name, other)) return 1;
    }
    return 0;
}
