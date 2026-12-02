#pragma once
// Simulator: microseconds since the simulator started (the watch: since boot).
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif
int64_t esp_timer_get_time(void);
#ifdef __cplusplus
}
#endif
