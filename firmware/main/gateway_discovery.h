#pragma once

#include <stddef.h>
#include <string.h>

#define DISCOVERY_PORT 38765
#define DISCOVERY_QUERY "ICEBREAKER_DISCOVER_1"

static inline unsigned discovery_reply_port(const char *data, size_t size)
{
    static const char prefix[] = "ICEBREAKER_GATEWAY_1 ";
    size_t start = sizeof(prefix) - 1;
    if (size <= start || size > start + 5 || memcmp(data, prefix, start)) return 0;
    unsigned port = 0;
    for (size_t i = start; i < size; ++i) {
        if (data[i] < '0' || data[i] > '9') return 0;
        port = port * 10 + (unsigned)(data[i] - '0');
    }
    return port <= 65535 ? port : 0;
}
