#pragma once

#include "gateway_client.h"

typedef enum {
    APP_STATE_BOOT,
    APP_STATE_WIFI_CONNECTING,
    APP_STATE_IDLE,
    APP_STATE_LISTENING,
    APP_STATE_THINKING,
    APP_STATE_SPEAKING,
    APP_STATE_INTERRUPTED,
    APP_STATE_ERROR,
    APP_STATE_PAUSED,
    APP_STATE_HOSTING,
    APP_STATE_MIC_ERROR,
    APP_STATE_UPLOAD_ERROR,
    APP_STATE_DISCONNECTED,
} app_state_t;

static inline bool app_turn_failed(app_state_t state)
{
    return state == APP_STATE_ERROR || state == APP_STATE_MIC_ERROR || state == APP_STATE_UPLOAD_ERROR;
}

static inline app_state_t app_resting_state(activity_state_t activity)
{
    return activity == ACTIVITY_ACTIVE ? APP_STATE_HOSTING :
           activity == ACTIVITY_PAUSED ? APP_STATE_PAUSED : APP_STATE_IDLE;
}
