#ifndef HOST_ESP_TIMER_H
#define HOST_ESP_TIMER_H

#include <stdint.h>

/* Fixed time keeps captures deterministic; tests advance it explicitly. */
static int64_t host_esp_timer_now_us = 1000000LL;

static inline int64_t esp_timer_get_time(void) {
    return host_esp_timer_now_us;
}

static inline void host_esp_timer_advance_ms(int64_t milliseconds) {
    host_esp_timer_now_us += milliseconds * 1000;
}

#endif
