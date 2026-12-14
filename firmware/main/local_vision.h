#pragma once

#include <stddef.h>
#include <stdint.h>

#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

#define LOCAL_VISION_MAX_BOXES 8

typedef struct {
    int face_count;
    uint32_t decode_ms;
    uint32_t detect_ms;
    unsigned width;
    unsigned height;
    int box_count;
    int16_t boxes[LOCAL_VISION_MAX_BOXES][4];
    float scores[LOCAL_VISION_MAX_BOXES];
} local_vision_result_t;

esp_err_t local_vision_init(void);
esp_err_t local_vision_count_faces(const uint8_t *jpeg, size_t jpeg_len, local_vision_result_t *out);

#ifdef __cplusplus
}
#endif
