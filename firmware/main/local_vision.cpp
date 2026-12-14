#include "local_vision.h"

#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wstring-plus-int"
#pragma clang diagnostic ignored "-Wformat"
#include "dl_image_jpeg.hpp"
#include "human_face_detect.hpp"
#pragma clang diagnostic pop

static const char *TAG = "local_vision";

static SemaphoreHandle_t s_vision_mutex = nullptr;
static HumanFaceDetect *s_detector = nullptr;

static bool ensure_mutex(void)
{
    if (s_vision_mutex != nullptr) {
        return true;
    }
    static portMUX_TYPE s_spinlock = portMUX_INITIALIZER_UNLOCKED;
    SemaphoreHandle_t created = xSemaphoreCreateMutex();
    if (created == nullptr) {
        return false;
    }
    portENTER_CRITICAL(&s_spinlock);
    if (s_vision_mutex == nullptr) {
        s_vision_mutex = created;
        created = nullptr;
    }
    portEXIT_CRITICAL(&s_spinlock);
    if (created != nullptr) {
        vSemaphoreDelete(created);
    }
    return true;
}

extern "C" esp_err_t local_vision_init(void)
{
    if (!ensure_mutex()) {
        return ESP_ERR_NO_MEM;
    }
    xSemaphoreTake(s_vision_mutex, portMAX_DELAY);
    if (s_detector == nullptr) {
        const int64_t t0 = esp_timer_get_time();
        s_detector = new HumanFaceDetect(HumanFaceDetect::ESPDET_PICO_416_416_FACE, false);
        if (s_detector == nullptr) {
            xSemaphoreGive(s_vision_mutex);
            ESP_LOGE(TAG, "Failed to allocate HumanFaceDetect");
            return ESP_ERR_NO_MEM;
        }
        s_detector->set_score_thr(0.38f, 0);
        ESP_LOGI(TAG, "HumanFaceDetect (ESPDET_PICO_416_416_FACE, thr=0.38) ready in %lld ms",
                 (long long)((esp_timer_get_time() - t0) / 1000));
    }
    xSemaphoreGive(s_vision_mutex);
    return ESP_OK;
}

extern "C" esp_err_t local_vision_count_faces(const uint8_t *jpeg, size_t jpeg_len, local_vision_result_t *out)
{
    if (jpeg == nullptr || jpeg_len < 4 || out == nullptr) {
        return ESP_ERR_INVALID_ARG;
    }
    *out = {};

    esp_err_t err = local_vision_init();
    if (err != ESP_OK) {
        return err;
    }

    xSemaphoreTake(s_vision_mutex, portMAX_DELAY);
    if (s_detector == nullptr) {
        xSemaphoreGive(s_vision_mutex);
        return ESP_ERR_INVALID_STATE;
    }

    const int64_t t0 = esp_timer_get_time();
    dl::image::jpeg_img_t jimg = {
        .data = const_cast<uint8_t *>(jpeg),
        .data_len = jpeg_len,
    };
    dl::image::img_t img = dl::image::sw_decode_jpeg(jimg, dl::image::DL_IMAGE_PIX_TYPE_RGB888);
    if (img.data == nullptr || img.width == 0 || img.height == 0) {
        if (img.data != nullptr) {
            heap_caps_free(img.data);
        }
        xSemaphoreGive(s_vision_mutex);
        ESP_LOGW(TAG, "JPEG decode failed (%u bytes)", (unsigned)jpeg_len);
        return ESP_ERR_INVALID_RESPONSE;
    }
    const int64_t t1 = esp_timer_get_time();

    std::list<dl::detect::result_t> &results = s_detector->run(img);
    const int64_t t2 = esp_timer_get_time();

    out->face_count = static_cast<int>(results.size());
    out->decode_ms = static_cast<uint32_t>((t1 - t0) / 1000);
    out->detect_ms = static_cast<uint32_t>((t2 - t1) / 1000);
    out->width = img.width;
    out->height = img.height;
    int idx = 0;
    for (const auto &r : results) {
        if (idx >= LOCAL_VISION_MAX_BOXES) {
            break;
        }
        if (r.box.size() >= 4) {
            out->boxes[idx][0] = static_cast<int16_t>(r.box[0]);
            out->boxes[idx][1] = static_cast<int16_t>(r.box[1]);
            out->boxes[idx][2] = static_cast<int16_t>(r.box[2]);
            out->boxes[idx][3] = static_cast<int16_t>(r.box[3]);
            out->scores[idx] = r.score;
            idx++;
        }
    }
    out->box_count = idx;

    heap_caps_free(img.data);
    img.data = nullptr;
    xSemaphoreGive(s_vision_mutex);

    ESP_LOGI(TAG, "local vision: faces=%d (%ux%u) decode=%ums detect=%ums",
             out->face_count, out->width, out->height,
             (unsigned)out->decode_ms, (unsigned)out->detect_ms);
    return ESP_OK;
}
