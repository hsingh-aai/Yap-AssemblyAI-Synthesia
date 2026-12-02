// Buttons + touch for the carousel.
//
// Buttons: KEYA (yellow) GPIO2, KEYB (blue) GPIO1, active level read at start (as example.c did), 3 x 10 ms debounce.
// Touch: StopWatch units ship with one of two chips on the internal I2C bus (from M5GFX's board code):
//   - CST820 (CST816 protocol) at 0x15, coordinates already in screen pixels on this unit (not 0..233 as M5GFX says);
//   - CST9217 at 0x5A, coordinates 0..466.
// Both pull INT (GPIO13) low while a finger is down. The chip sleeps between touches and doesn't answer I2C then, so
// it's only read while INT is low (or right after, to see the finger lift): no NACK spam on the shared bus.

#include "input.h"

#include <stdlib.h>
#include "driver/gpio.h"
#include "driver/i2c_master.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/task.h"

#include "board.h"

static const char *TAG = "input";

#define PIN_KEYA  GPIO_NUM_2
#define PIN_KEYB  GPIO_NUM_1
#define PIN_TINT  GPIO_NUM_13
#define ADDR_CST820  0x15
#define ADDR_CST9217 0x5A

static QueueHandle_t q;
static i2c_master_dev_handle_t touch_dev;
static enum { TOUCH_NONE, TOUCH_CST820, TOUCH_CST9217 } chip = TOUCH_NONE;
static volatile bool a_held, b_held;

static void post(input_kind_t k, int x, int y)
{
    input_event_t ev = { .kind = k, .x = (int16_t)x, .y = (int16_t)y };
    if (xQueueSend(q, &ev, 0) != pdTRUE) ESP_LOGW(TAG, "event queue full, dropped %d", k);
}

// One touch read. Returns true with *down = finger present and x/y in screen pixels; false if the chip didn't answer.
static bool touch_read(bool *down, int *x, int *y)
{
    *down = false;
    if (!touch_dev) return false;
    if (chip == TOUCH_CST820) {
        uint8_t reg = 0x02, d[6];
        if (i2c_master_transmit_receive(touch_dev, &reg, 1, d, sizeof d, 20) != ESP_OK) return false;
        if ((d[0] & 0x0F) == 0) return true;
        // Full-screen pixels already: M5GFX assumes 0..233 and doubles, but this unit reported x=272 y=359 for a tap
        // in the lower right, and doubled taps all landed on the bottom row of the Wi-Fi list (12 Nov 2026).
        *x = d[2] | (d[1] & 0x0F) << 8;
        *y = d[4] | (d[3] & 0x0F) << 8;
        if (*x > 467) *x = 467;
        if (*y > 467) *y = 467;
        *down = true;
        return true;
    }
    // CST9217: read report at 0xD000, then acknowledge it (0xD000 <- 0xAB). Byte 6 must be 0xAB for a valid report.
    uint8_t reg[2] = { 0xD0, 0x00 }, d[10] = { 0 };
    esp_err_t err = i2c_master_transmit_receive(touch_dev, reg, 2, d, sizeof d, 20);
    uint8_t ack[3] = { 0xD0, 0x00, 0xAB };
    i2c_master_transmit(touch_dev, ack, sizeof ack, 20);
    if (err != ESP_OK) return false;
    if (d[6] != 0xAB || d[0] == 0xAB || d[0] == 0 || (d[5] & 0x7F) == 0) return true;
    if ((d[0] & 0x0F) != 0x06) return true;  // first slot not "pressed"
    *x = (d[1] << 4) | (d[3] >> 4);
    *y = (d[2] << 4) | (d[3] & 0x0F);
    *down = true;
    return true;
}

static void touch_probe(void)
{
    i2c_master_bus_handle_t bus = board_i2c_bus();
    if (!bus) return;
    // CST9217 can take up to ~50 ms to answer after power-up; the CST820 may be asleep (no ACK) until touched.
    int addr = 0;
    for (int i = 0; i < 6 && !addr; i++) {
        if (i2c_master_probe(bus, ADDR_CST9217, 20) == ESP_OK) addr = ADDR_CST9217;
        else if (i2c_master_probe(bus, ADDR_CST820, 20) == ESP_OK) addr = ADDR_CST820;
        else vTaskDelay(pdMS_TO_TICKS(10));
    }
    if (!addr) addr = ADDR_CST820;  // asleep at boot: the common chip
    chip = addr == ADDR_CST9217 ? TOUCH_CST9217 : TOUCH_CST820;
    i2c_device_config_t cfg = { .dev_addr_length = I2C_ADDR_BIT_LEN_7, .device_address = addr, .scl_speed_hz = 100000 };
    if (i2c_master_bus_add_device(bus, &cfg, &touch_dev) != ESP_OK) {
        chip = TOUCH_NONE;
        touch_dev = NULL;
    }
    ESP_LOGI(TAG, "INPUT touch=%s@0x%02X", input_touch_chip(), addr);
}

static void input_task(void *arg)
{
    gpio_config_t io = { .pin_bit_mask = (1ULL << PIN_KEYA) | (1ULL << PIN_KEYB) | (1ULL << PIN_TINT),
                         .mode = GPIO_MODE_INPUT, .pull_up_en = GPIO_PULLUP_ENABLE };
    gpio_config(&io);
    vTaskDelay(pdMS_TO_TICKS(50));
    touch_probe();
    const int idleA = gpio_get_level(PIN_KEYA), idleB = gpio_get_level(PIN_KEYB);
    int stA = idleA, cntA = 0, stB = idleB, cntB = 0;

    bool t_down = false;
    int t_x0 = 0, t_y0 = 0, t_x = 0, t_y = 0, t_quiet = 0;
    int64_t t_start = 0;

    int pwr_poll = 0;
    for (;;) {
        vTaskDelay(pdMS_TO_TICKS(10));
        if (++pwr_poll >= 20) {  // power button: ask the power chip every 200 ms
            pwr_poll = 0;
            int p = board_power_button();
            if (p) ESP_LOGI(TAG, "POWER button %s", p == 2 ? "double click" : "click");
            if (p == 2) post(IN_POWER_OFF, 0, 0);
        }
        int v = gpio_get_level(PIN_KEYA);
        if (v != stA) {
            if (++cntA >= 3) {
                stA = v; cntA = 0;
                a_held = v != idleA;
                post(a_held ? IN_A_DOWN : IN_A_UP, 0, 0);
            }
        } else cntA = 0;
        v = gpio_get_level(PIN_KEYB);
        if (v != stB) {
            if (++cntB >= 3) {
                stB = v; cntB = 0;
                b_held = v != idleB;
                post(b_held ? IN_B_DOWN : IN_B_UP, 0, 0);
            }
        } else cntB = 0;

        // Touch: read while INT is low, and for a few reads after it goes high (to catch the lift).
        if (chip == TOUCH_NONE) continue;
        bool int_low = gpio_get_level(PIN_TINT) == 0;
        if (!int_low && !t_down) continue;
        bool down = false;
        int x = 0, y = 0;
        bool answered = touch_read(&down, &x, &y);
        if (down) {
            t_quiet = 0;
            if (!t_down) {
                t_down = true;
                t_start = esp_timer_get_time();
                t_x0 = x; t_y0 = y;
            }
            t_x = x; t_y = y;
        } else if (t_down && (!answered || ++t_quiet >= 2 || !int_low)) {
            t_down = false;
            t_quiet = 0;
            int64_t held_ms = (esp_timer_get_time() - t_start) / 1000;
            if (held_ms < 600 && abs(t_x - t_x0) < 40 && abs(t_y - t_y0) < 40) {
                ESP_LOGI(TAG, "INPUT tap x=%d y=%d", t_x0, t_y0);
                post(IN_TAP, t_x0, t_y0);
            }
        }
    }
}

void input_init(void)
{
    q = xQueueCreate(16, sizeof(input_event_t));
    xTaskCreatePinnedToCore(input_task, "input", 3072, NULL, 5, NULL, 1);
}

bool input_next(input_event_t *ev, uint32_t timeout_ms)
{
    return q && xQueueReceive(q, ev, pdMS_TO_TICKS(timeout_ms)) == pdTRUE;
}

const char *input_touch_chip(void)
{
    return chip == TOUCH_CST820 ? "CST820" : chip == TOUCH_CST9217 ? "CST9217" : "none";
}

bool input_both_held(void) { return a_held && b_held; }
