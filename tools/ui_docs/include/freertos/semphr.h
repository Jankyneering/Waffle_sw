#ifndef HOST_FREERTOS_SEMPHR_H
#define HOST_FREERTOS_SEMPHR_H

#include <freertos/FreeRTOS.h>

typedef void *SemaphoreHandle_t;

static inline SemaphoreHandle_t xSemaphoreCreateRecursiveMutex(void) {
    return (SemaphoreHandle_t)1;
}

static inline int xSemaphoreTakeRecursive(SemaphoreHandle_t mutex, uint32_t delay) {
    (void)mutex;
    (void)delay;
    return 1;
}

static inline int xSemaphoreGiveRecursive(SemaphoreHandle_t mutex) {
    (void)mutex;
    return 1;
}

static inline void vSemaphoreDelete(SemaphoreHandle_t mutex) {
    (void)mutex;
}

#endif
