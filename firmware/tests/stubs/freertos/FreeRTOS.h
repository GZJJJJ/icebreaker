#pragma once
#include <stddef.h>
#include <stdint.h>
typedef int BaseType_t;
typedef uint32_t TickType_t;
typedef void *QueueHandle_t;
typedef void *SemaphoreHandle_t;
typedef void *TaskHandle_t;
#define pdTRUE 1
#define pdPASS 1
#define portMAX_DELAY UINT32_MAX
#define portYIELD_FROM_ISR() ((void)0)
int xPortInIsrContext(void);
uint32_t ulTaskNotifyTake(BaseType_t xClearCountOnExit, TickType_t xTicksToWait);
BaseType_t xTaskNotifyGive(TaskHandle_t xTaskToNotify);
void vTaskNotifyGiveFromISR(TaskHandle_t xTaskToNotify, BaseType_t *pxHigherPriorityTaskWoken);
void vTaskDelay(TickType_t xTicksToDelay);
QueueHandle_t xQueueCreate(unsigned count, size_t size);
BaseType_t xQueueSend(QueueHandle_t queue, const void *item, TickType_t timeout);
BaseType_t xQueueReceive(QueueHandle_t queue, void *item, TickType_t timeout);
void vQueueDelete(QueueHandle_t queue);
SemaphoreHandle_t xSemaphoreCreateMutex(void);
BaseType_t xSemaphoreTake(SemaphoreHandle_t gate, TickType_t timeout);
BaseType_t xSemaphoreGive(SemaphoreHandle_t gate);
void vSemaphoreDelete(SemaphoreHandle_t gate);
BaseType_t xTaskCreate(void (*task)(void *), const char *name, unsigned stack,
                       void *arg, unsigned priority, void *handle);
static inline BaseType_t xTaskCreatePinnedToCore(void (*task)(void *), const char *name,
                                                 unsigned stack, void *arg, unsigned priority,
                                                 void *handle, int core_id)
{
    (void)core_id;
    return xTaskCreate(task, name, stack, arg, priority, handle);
}
