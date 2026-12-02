#pragma once
// Buttons and touch for the carousel (app.c). One task polls both buttons every 10 ms (30 ms debounce) and reads the
// touch chip when it signals (INT on GPIO13), and puts events on a queue.

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    IN_A_DOWN,   // yellow (KEYA, GPIO2) pressed
    IN_A_UP,     // yellow released
    IN_B_DOWN,   // blue (KEYB, GPIO1) pressed
    IN_B_UP,     // blue released
    IN_TAP,      // finger down and up again within 600 ms, moved less than 40 px; x/y in screen pixels (0..467)
    IN_POWER_OFF,  // power button double-clicked (the power chip reports it; app.c turns the watch off)
} input_kind_t;

typedef struct {
    input_kind_t kind;
    int16_t x, y;
} input_event_t;

/// Start the input task (after board_init: the touch chip is on the board's I2C bus).
void input_init(void);

/// Next event, waiting up to timeout_ms (0 = don't wait). False if none.
bool input_next(input_event_t *ev, uint32_t timeout_ms);

/// Which touch chip answered at boot: "CST820", "CST9217", or "none".
const char *input_touch_chip(void);

/// Both buttons currently held.
bool input_both_held(void);

#ifdef __cplusplus
}
#endif
