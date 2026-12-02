#pragma once
// Simulator: NVS lives in memory (sim/src/idf.cpp), pre-filled by sim_main.cpp with demo settings.
#include "esp_err.h"
#include "nvs.h"  // as in ESP-IDF, main.c relies on it
#ifdef __cplusplus
extern "C" {
#endif
esp_err_t nvs_flash_init(void);
#ifdef __cplusplus
}
#endif
