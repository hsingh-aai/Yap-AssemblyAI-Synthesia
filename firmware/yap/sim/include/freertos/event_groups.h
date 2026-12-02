#pragma once
// Simulator: main.c includes this; nothing in the UI path calls it.
#include "FreeRTOS.h"
#include "task.h"  // ESP-IDF's event_groups.h brings task.h; main.c relies on it
