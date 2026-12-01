#pragma once

#include "sdkconfig.h"

// An optional machine-local hotspot profile applies to both idf.py and build.ps1.
#ifdef ICEBREAKER_HAS_LOCAL_NETWORK
#include "network.local.h"
#else
#define ICEBREAKER_WIFI_SSID CONFIG_ICEBREAKER_WIFI_SSID
#define ICEBREAKER_WIFI_PASSWORD CONFIG_ICEBREAKER_WIFI_PASSWORD
#define ICEBREAKER_GATEWAY_URI CONFIG_ICEBREAKER_GATEWAY_URI
#ifdef CONFIG_ICEBREAKER_WIFI_AUTH_ENTERPRISE
#define ICEBREAKER_USE_ENTERPRISE 1
#endif
#endif
