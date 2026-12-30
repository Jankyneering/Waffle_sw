#ifndef HOST_ESP_TIMER_H
#define HOST_ESP_TIMER_H

#include <stdint.h>

/* Fixed time keeps ticker and auto-scroll captures deterministic. */
static inline int64_t esp_timer_get_time(void) {
    return 1000000LL;
}

#endif
