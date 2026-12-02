#pragma once
// Simulator: FreeRTOS on threads (sim/src/freertos.cpp). One tick = 1 ms. Cores and priorities are ignored.
#include <stddef.h>
#include <stdint.h>
#include <stdbool.h>
#include "esp_heap_caps.h"  // ESP-IDF pulls it in here too; example.c relies on it
typedef int BaseType_t;
typedef unsigned UBaseType_t;
typedef uint32_t TickType_t;
#define pdTRUE 1
#define pdFALSE 0
#define pdPASS 1
#define pdFAIL 0
#define portMAX_DELAY 0xFFFFFFFFu
#define portTICK_PERIOD_MS 1
#define pdMS_TO_TICKS(ms) ((TickType_t)(ms))
#define configTICK_RATE_HZ 1000
#define tskNO_AFFINITY 0x7FFFFFFF
#define portNUM_PROCESSORS 2

#ifdef __cplusplus
extern "C" {
#endif
typedef struct { void *m; } portMUX_TYPE;
#define portMUX_INITIALIZER_UNLOCKED { 0 }
void sim_critical_enter(portMUX_TYPE *mux);
void sim_critical_exit(portMUX_TYPE *mux);
#ifdef __cplusplus
}
#endif
#define taskENTER_CRITICAL(mux) sim_critical_enter(mux)
#define taskEXIT_CRITICAL(mux) sim_critical_exit(mux)
#define portENTER_CRITICAL(mux) sim_critical_enter(mux)
#define portEXIT_CRITICAL(mux) sim_critical_exit(mux)
