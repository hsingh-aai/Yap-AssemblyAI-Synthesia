// Board initialization for the M5Stack StopWatch (C152, ESP32-S3).
//
// Adapted from LiveKit's custom_hardware example. Pins and quirks come from M5Unified's StopWatch board code
// (see docs/device.md, "ESP-IDF port: hardware notes"):
//   - one ES8311 codec does both speaker (DAC) and mic (ADC), on shared I2S clocks;
//   - codec power and the speaker amp (AW8737A) are switched by the M5IOE1 I2C IO expander, not plain GPIOs;
//   - the ES8311 is clocked from BCLK (M5Unified writes REG01 = 0xB5/0xBA), so use_mclk = false;
//   - the ES8311 ADC needs a re-arm write (REG0D = 0x01) shortly after the I2S clock starts, or capture stays silent.
// Recording is 2 channels: left = mic, right = the codec's own DAC output (no_dac_ref = false), which the SDK's
// echo canceller can use as its reference.

#include "board.h"

#include <stdio.h>

#include "driver/gpio.h"
#include "driver/i2c_master.h"
#include "driver/i2s_std.h"
#include "esp_check.h"
#include "esp_codec_dev.h"
#include "esp_codec_dev_defaults.h"
#include "esp_log.h"
#include "esp_system.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

static const char *TAG = "board";

// ---------------------------------------------------------------------------
// Pins: M5Stack StopWatch (from M5Unified)
// ---------------------------------------------------------------------------
#define BOARD_I2C_SDA  GPIO_NUM_47
#define BOARD_I2C_SCL  GPIO_NUM_48

#define BOARD_I2S_MCLK GPIO_NUM_18
#define BOARD_I2S_BCLK GPIO_NUM_17
#define BOARD_I2S_WS   GPIO_NUM_15
#define BOARD_I2S_DOUT GPIO_NUM_21  // ESP32 -> ES8311 DAC (speaker)
#define BOARD_I2S_DIN  GPIO_NUM_16  // ES8311 ADC -> ESP32 (mic)

// M5IOE1 IO expander (I2C 0x4F). Pin index = M5's gpioN - 1; registers come in L/H pairs (pins 0-7 / 8-13).
#define IOE1_ADDR          0x4F
#define IOE1_REG_GPIO_MODE 0x03  // 1 = output
#define IOE1_REG_GPIO_OUT  0x05
#define IOE1_REG_GPIO_DRV  0x13  // 0 = push-pull, 1 = open drain
#define IOE1_REG_I2C_CFG   0x23  // 0 = no I2C idle sleep, 100 kHz
#define IOE1_PIN_CODEC_PWR 2     // M5IOE1 G3
#define IOE1_PIN_DISP_PWR  3     // M5IOE1 G4
#define IOE1_PIN_SPK_AMP   9     // M5IOE1 G10

// ES8311: CE low -> 7-bit 0x18. esp_codec_dev wants the 8-bit (shifted) form.
#define ES8311_ADDR        ES8311_CODEC_DEFAULT_ADDR  // 0x30
#define ES8311_ADDR_7BIT   0x18

static i2c_master_bus_handle_t i2c_bus;
static i2c_master_dev_handle_t ioe1_dev;
static i2c_master_dev_handle_t es8311_raw_dev;  // for the capture re-arm write
static i2s_chan_handle_t       i2s_tx;
static i2s_chan_handle_t       i2s_rx;
static esp_codec_dev_handle_t  play_dev;
static esp_codec_dev_handle_t  rec_dev;

// ---------------------------------------------------------------------------
// I2C + M5IOE1
// ---------------------------------------------------------------------------
static esp_err_t init_i2c(void)
{
    i2c_master_bus_config_t cfg = {
        .clk_source = I2C_CLK_SRC_DEFAULT,
        .i2c_port   = I2C_NUM_0,
        .scl_io_num = BOARD_I2C_SCL,
        .sda_io_num = BOARD_I2C_SDA,
        .glitch_ignore_cnt = 7,
        .flags.enable_internal_pullup = true,
    };
    return i2c_new_master_bus(&cfg, &i2c_bus);
}

static esp_err_t ioe1_read(uint8_t reg, uint8_t *val)
{
    return i2c_master_transmit_receive(ioe1_dev, &reg, 1, val, 1, 100);
}

static esp_err_t ioe1_write(uint8_t reg, uint8_t val)
{
    uint8_t cmd[] = { reg, val };
    return i2c_master_transmit(ioe1_dev, cmd, sizeof(cmd), 100);
}

// Set or clear one pin's bit in a register pair (reg_low for pins 0-7, reg_low+1 for 8-13).
static esp_err_t ioe1_bit(uint8_t reg_low, int pin, bool on)
{
    uint8_t reg = reg_low + (pin >> 3), mask = 1 << (pin & 7), v = 0;
    ESP_RETURN_ON_ERROR(ioe1_read(reg, &v), TAG, "IOE1 read 0x%02x", reg);
    v = on ? (v | mask) : (v & ~mask);
    return ioe1_write(reg, v);
}

static esp_err_t ioe1_output(int pin, bool level)
{
    ESP_RETURN_ON_ERROR(ioe1_bit(IOE1_REG_GPIO_DRV, pin, false), TAG, "drv");   // push-pull
    ESP_RETURN_ON_ERROR(ioe1_bit(IOE1_REG_GPIO_MODE, pin, true), TAG, "mode");  // output
    return ioe1_bit(IOE1_REG_GPIO_OUT, pin, level);
}

// Set/clear bits in one register (read-modify-write).
static esp_err_t ioe1_bits(uint8_t reg, uint8_t mask, bool on)
{
    uint8_t v = 0;
    ESP_RETURN_ON_ERROR(ioe1_read(reg, &v), TAG, "IOE1 read 0x%02x", reg);
    return ioe1_write(reg, on ? (v | mask) : (v & ~mask));
}

// M5PM1 power chip (I2C 0x6E): switches the rails the AMOLED panel needs.
#define PM1_ADDR 0x6E
static i2c_master_dev_handle_t pm1_dev;
static char power_why[96];

static esp_err_t pm1_write(uint8_t reg, uint8_t val)
{
    uint8_t cmd[] = { reg, val };
    return i2c_master_transmit(pm1_dev, cmd, sizeof(cmd), 100);
}

// Power-on sequence copied from M5GFX's board_detect (pmic_ops.hpp, stopwatch_power_on):
//   PM1: REG09 = 0, REG0A = 0, REG06 |= 0x17 (rails on); display CS (GPIO39) high;
//   IOE1: no idle sleep; pins G1/G3/G4/G5/G8 (bits 0x9D) push-pull outputs; G1/G4/G5/G8 high (0x99);
//         then pulse G4+G5 (0x18) low for 8 ms = panel power/reset; G10 (amp) output, off.
static esp_err_t init_power(void)
{
    i2c_device_config_t pm = { .dev_addr_length = I2C_ADDR_BIT_LEN_7, .device_address = PM1_ADDR, .scl_speed_hz = 100000 };
    ESP_RETURN_ON_ERROR(i2c_master_bus_add_device(i2c_bus, &pm, &pm1_dev), TAG, "add PM1");
    // Why we're running (power-button debugging, 11 Nov 2026). WAKE_SRC: 0x01 timer, 0x02 VIN, 0x04 power button,
    // 0x08 reset button, 0x10 reset command, 0x20 GPIO, 0x40 5VINOUT. PWR_SRC: 0x01 USB 5V, 0x04 battery.
    // IRQ_STATUS3: button clicks (bit0 click, bit2 double). GPIO0 is BOOT, driven by the PM1's BOOT_OUT (open drain).
    {
        uint8_t r, src = 0, wake = 0, irq3 = 0;
        r = 0x04; i2c_master_transmit_receive(pm1_dev, &r, 1, &src, 1, 100);
        r = 0x05; i2c_master_transmit_receive(pm1_dev, &r, 1, &wake, 1, 100);
        r = 0x42; i2c_master_transmit_receive(pm1_dev, &r, 1, &irq3, 1, 100);
        snprintf(power_why, sizeof power_why, "reset %d, PM1 wake 0x%02x, source 0x%02x, button irq 0x%02x, BOOT %d",
                 (int)esp_reset_reason(), wake, src, irq3, gpio_get_level(GPIO_NUM_0));
        ESP_LOGI(TAG, "POWER %s", power_why);
        // The PM1 keeps these until cleared, so clear them: the next boot then shows only its own reason.
        pm1_write(0x05, 0x00);
        pm1_write(0x42, 0x00);
    }
    ESP_RETURN_ON_ERROR(pm1_write(0x09, 0x00), TAG, "PM1 09");
    ESP_RETURN_ON_ERROR(pm1_write(0x0A, 0x00), TAG, "PM1 0A");
    uint8_t reg = 0x06, v = 0;
    ESP_RETURN_ON_ERROR(i2c_master_transmit_receive(pm1_dev, &reg, 1, &v, 1, 100), TAG, "PM1 read 06");
    ESP_RETURN_ON_ERROR(pm1_write(0x06, v | 0x17), TAG, "PM1 06");

    gpio_config_t cs = { .pin_bit_mask = 1ULL << GPIO_NUM_39, .mode = GPIO_MODE_OUTPUT };
    gpio_config(&cs);
    gpio_set_level(GPIO_NUM_39, 1);

    i2c_device_config_t cfg = { .dev_addr_length = I2C_ADDR_BIT_LEN_7, .device_address = IOE1_ADDR, .scl_speed_hz = 100000 };
    ESP_RETURN_ON_ERROR(i2c_master_bus_add_device(i2c_bus, &cfg, &ioe1_dev), TAG, "add IOE1");
    esp_err_t err = ESP_FAIL;
    for (int i = 0; i < 50 && err != ESP_OK; i++) {  // IOE1 boots later than PM1: wait up to ~500 ms
        err = ioe1_write(IOE1_REG_I2C_CFG, 0x00);
        if (err != ESP_OK) vTaskDelay(pdMS_TO_TICKS(10));
    }
    ESP_RETURN_ON_ERROR(err, TAG, "IOE1 not answering");
    ESP_RETURN_ON_ERROR(ioe1_bits(0x13, 0x9D, false), TAG, "drv");
    ESP_RETURN_ON_ERROR(ioe1_bits(0x03, 0x9D, true), TAG, "mode");
    ESP_RETURN_ON_ERROR(ioe1_bits(0x05, 0x99, true), TAG, "out");
    vTaskDelay(pdMS_TO_TICKS(10));
    ESP_RETURN_ON_ERROR(ioe1_bits(0x05, 0x18, false), TAG, "panel reset low");
    vTaskDelay(pdMS_TO_TICKS(8));
    ESP_RETURN_ON_ERROR(ioe1_bits(0x05, 0x18, true), TAG, "panel reset high");
    vTaskDelay(pdMS_TO_TICKS(2));
    ESP_RETURN_ON_ERROR(ioe1_bits(0x14, 0x02, false), TAG, "amp drv");
    ESP_RETURN_ON_ERROR(ioe1_bits(0x04, 0x02, true), TAG, "amp mode");
    ESP_RETURN_ON_ERROR(ioe1_bits(0x06, 0x02, false), TAG, "amp off");
    ESP_LOGI(TAG, "power: PM1 rails on, panel power/reset pulsed");
    return ESP_OK;
}

static esp_err_t init_ioe1(void)
{
    ESP_RETURN_ON_ERROR(init_power(), TAG, "power sequence");
    ESP_RETURN_ON_ERROR(ioe1_output(IOE1_PIN_CODEC_PWR, true), TAG, "codec power");
    vTaskDelay(pdMS_TO_TICKS(10));  // let the codec rail settle before talking to it
    ESP_LOGI(TAG, "M5IOE1: display + codec power on");
    return ESP_OK;
}

void board_set_speaker_amp(bool on)
{
    if (ioe1_dev) {
        ioe1_output(IOE1_PIN_SPK_AMP, on);
    }
}

static void i2c_bus_scan(void)
{
    ESP_LOGI(TAG, "Scanning I2C bus ...");
    for (uint8_t addr = 0x03; addr <= 0x77; addr++) {
        if (i2c_master_probe(i2c_bus, addr, 50) == ESP_OK) {
            ESP_LOGI(TAG, "  0x%02X ACK", addr);
        }
    }
}

// ---------------------------------------------------------------------------
// I2S: one full-duplex standard port (TX = speaker on DOUT 21, RX = mic on DIN 16, shared clocks)
// ---------------------------------------------------------------------------
static esp_err_t init_i2s(void)
{
    i2s_chan_config_t chan_cfg = I2S_CHANNEL_DEFAULT_CONFIG(I2S_NUM_0, I2S_ROLE_MASTER);
    chan_cfg.auto_clear = true;
    ESP_RETURN_ON_ERROR(i2s_new_channel(&chan_cfg, &i2s_tx, &i2s_rx), TAG, "I2S channel");

    i2s_std_config_t std_cfg = {
        .clk_cfg  = I2S_STD_CLK_DEFAULT_CONFIG(16000),
        .slot_cfg = I2S_STD_PHILIPS_SLOT_DEFAULT_CONFIG(I2S_DATA_BIT_WIDTH_16BIT, I2S_SLOT_MODE_STEREO),
        .gpio_cfg = {
            .mclk = BOARD_I2S_MCLK,
            .bclk = BOARD_I2S_BCLK,
            .ws   = BOARD_I2S_WS,
            .dout = BOARD_I2S_DOUT,
            .din  = BOARD_I2S_DIN,
        },
    };
    ESP_RETURN_ON_ERROR(i2s_channel_init_std_mode(i2s_tx, &std_cfg), TAG, "I2S TX");
    ESP_RETURN_ON_ERROR(i2s_channel_init_std_mode(i2s_rx, &std_cfg), TAG, "I2S RX");
    i2s_channel_enable(i2s_tx);
    i2s_channel_enable(i2s_rx);
    return ESP_OK;
}

// ---------------------------------------------------------------------------
// ES8311 for both directions
// ---------------------------------------------------------------------------
static esp_err_t init_es8311(void)
{
    audio_codec_i2c_cfg_t i2c_cfg = { .port = I2C_NUM_0, .bus_handle = i2c_bus, .addr = ES8311_ADDR };
    const audio_codec_ctrl_if_t *ctrl = audio_codec_new_i2c_ctrl(&i2c_cfg);
    ESP_RETURN_ON_FALSE(ctrl, ESP_FAIL, TAG, "ES8311 I2C ctrl");
    const audio_codec_gpio_if_t *gpio = audio_codec_new_gpio();
    ESP_RETURN_ON_FALSE(gpio, ESP_FAIL, TAG, "gpio if");

    es8311_codec_cfg_t codec_cfg = {
        .codec_mode = ESP_CODEC_DEV_WORK_MODE_BOTH,
        .ctrl_if    = ctrl,
        .gpio_if    = gpio,
        .pa_pin     = -1,     // the amp is on the IO expander: board_set_speaker_amp()
        .use_mclk   = false,  // clocked from BCLK, as M5Unified does
        .no_dac_ref = false,  // record right channel = DAC output (echo-canceller reference)
        .hw_gain    = { .pa_gain = 6.0 },
    };
    const audio_codec_if_t *codec = es8311_codec_new(&codec_cfg);
    ESP_RETURN_ON_FALSE(codec, ESP_FAIL, TAG, "ES8311 codec");

    audio_codec_i2s_cfg_t i2s_cfg = { .port = I2S_NUM_0, .tx_handle = i2s_tx, .rx_handle = i2s_rx };
    const audio_codec_data_if_t *data = audio_codec_new_i2s_data(&i2s_cfg);
    ESP_RETURN_ON_FALSE(data, ESP_FAIL, TAG, "I2S data if");

    esp_codec_dev_cfg_t out_cfg = { .codec_if = codec, .data_if = data, .dev_type = ESP_CODEC_DEV_TYPE_OUT };
    play_dev = esp_codec_dev_new(&out_cfg);
    ESP_RETURN_ON_FALSE(play_dev, ESP_FAIL, TAG, "playback dev");
    esp_codec_dev_cfg_t in_cfg = { .codec_if = codec, .data_if = data, .dev_type = ESP_CODEC_DEV_TYPE_IN };
    rec_dev = esp_codec_dev_new(&in_cfg);
    ESP_RETURN_ON_FALSE(rec_dev, ESP_FAIL, TAG, "record dev");

    // As loud as it goes. The default curve tops out at 0 dB, and the driver then takes off the amp's gain (2.4 dB with
    // pa_gain 6 into 5 V), so volume 100 left the DAC at -2.4 dB. This curve puts 100 at +6 dB on the DAC (8.4 dB
    // louder): past that, speech peaks clip into distortion.
    static esp_codec_dev_vol_map_t loud[] = { { .vol = 0, .db_value = -50.0f }, { .vol = 100, .db_value = 8.4f } };
    esp_codec_dev_vol_curve_t curve = { .vol_map = loud, .count = 2 };
    esp_codec_dev_set_vol_curve(play_dev, &curve);
    esp_codec_dev_set_out_vol(play_dev, CONFIG_LK_EXAMPLE_SPEAKER_VOLUME);
    esp_codec_dev_set_in_gain(rec_dev, BOARD_MIC_GAIN_DB);  // cached, applied on every open (LiveKit and audio.c)

    i2c_device_config_t raw = { .dev_addr_length = I2C_ADDR_BIT_LEN_7, .device_address = ES8311_ADDR_7BIT,
                                .scl_speed_hz = 100000 };
    i2c_master_bus_add_device(i2c_bus, &raw, &es8311_raw_dev);
    return ESP_OK;
}

// The ES8311 ADC only starts capturing if REG0D = 0x01 is written ~25+ ms after the I2S clock runs (M5Unified
// writes it at +30/+60/+90 ms). Call this after capture starts (after the room connects).
void board_arm_mic(void)
{
    if (!es8311_raw_dev) return;
    for (int i = 0; i < 3; i++) {
        vTaskDelay(pdMS_TO_TICKS(30));
        uint8_t cmd[] = { 0x0D, 0x01 };
        i2c_master_transmit(es8311_raw_dev, cmd, sizeof(cmd), 100);
    }
    ESP_LOGI(TAG, "ES8311 capture re-armed");
}

void board_init(void)
{
    ESP_LOGI(TAG, "Initializing M5Stack StopWatch");
    ESP_ERROR_CHECK(init_i2c());
    ESP_ERROR_CHECK(init_ioe1());
    i2c_bus_scan();
    ESP_ERROR_CHECK(init_i2s());
    ESP_ERROR_CHECK(init_es8311());
    // Amp off until a mode actually plays sound: with no room at boot nothing opens the codec, and the amp would turn
    // the idle DAC into a constant hiss (heard 11 Nov 2026). mode_avatar.c switches it on and off.
    board_set_speaker_amp(false);
    ESP_LOGI(TAG, "Board init complete: ES8311 playback + record, amp off until needed");
}

esp_codec_dev_handle_t get_playback_handle(void) { return play_dev; }
esp_codec_dev_handle_t get_record_handle(void) { return rec_dev; }
i2c_master_bus_handle_t board_i2c_bus(void) { return i2c_bus; }
const char *board_power_why(void) { return power_why; }

// Battery: VBAT_L/H (0x22/0x23) is a 12-bit reading in mV, which the PM1 keeps updated (M5PM1 library: readVbat).
// PWR_SRC (0x04) reads as flags on the StopWatch: 0x01 USB 5V in, 0x04 battery (0x05 seen on USB with a battery).
// Charge level from a Li-ion resting-voltage curve: good to ~10%, which is all a watch face needs.
static int battery_percent(int mv)
{
    static const int curve[][2] = { { 3300, 0 },  { 3450, 5 },  { 3620, 10 }, { 3690, 20 }, { 3720, 30 }, { 3750, 40 },
                                    { 3790, 50 }, { 3840, 60 }, { 3900, 70 }, { 3970, 80 }, { 4050, 90 }, { 4150, 100 } };
    const int n = sizeof curve / sizeof curve[0];
    if (mv <= curve[0][0]) return 0;
    for (int i = 1; i < n; i++)
        if (mv < curve[i][0])
            return curve[i - 1][1] + (mv - curve[i - 1][0]) * (curve[i][1] - curve[i - 1][1]) / (curve[i][0] - curve[i - 1][0]);
    return 100;
}

bool board_battery(int *mv, int *percent, bool *usb)
{
    if (!pm1_dev) return false;
    uint8_t reg = 0x22, v[2] = { 0 }, src = 0;
    if (i2c_master_transmit_receive(pm1_dev, &reg, 1, v, 2, 50) != ESP_OK) return false;
    reg = 0x04;
    if (i2c_master_transmit_receive(pm1_dev, &reg, 1, &src, 1, 50) != ESP_OK) return false;
    *mv = (v[0] | (v[1] << 8)) & 0x0FFF;
    *percent = battery_percent(*mv);
    *usb = src & 0x01;
    return true;
}

// The PM1 only reports power-button clicks (IRQ_STATUS3 bit0 = click, bit2 = double click); turning off is the
// firmware's job (M5Unified does the same: getPekPress + powerOff). Clear only the bits we consume.
int board_power_button(void)
{
    if (!pm1_dev) return 0;
    uint8_t reg = 0x42, v = 0;
    if (i2c_master_transmit_receive(pm1_dev, &reg, 1, &v, 1, 50) != ESP_OK) return 0;
    uint8_t pending = v & 0x05;
    if (!pending) return 0;
    pm1_write(0x42, (uint8_t)(~pending & 0x07));
    return (pending & 0x04) ? 2 : 1;
}

void board_power_off(void)
{
    board_set_speaker_amp(false);
    ESP_LOGW(TAG, "POWER off: PM1 shutdown command");
    for (int i = 0; i < 3 && pm1_write(0x0C, 0xA1) != ESP_OK; i++) vTaskDelay(pdMS_TO_TICKS(10));
}
