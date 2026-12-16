#pragma once

#include <stdbool.h>
#include "esp_codec_dev.h"
#include "driver/i2c_master.h"

#ifdef __cplusplus
extern "C" {
#endif

/// Mic gain for the ES8311 (dB). The driver rounds down to 6 dB steps, so the old "27" was really 24 dB, and speech
/// came in around -43 dBFS (11 Nov 2026). At 42 dB (the driver's maximum) normal speech clipped; 36 dB leaves headroom.
#define BOARD_MIC_GAIN_DB 36.0

/// Initialize the M5Stack StopWatch for audio: I2C, the M5IOE1 IO expander (display + codec power, speaker amp),
/// one full-duplex I2S port and the ES8311 codec (speaker and mic).
void board_init(void);

/// Playback device (ES8311 DAC).
esp_codec_dev_handle_t get_playback_handle(void);

/// Record device (ES8311 ADC: left = mic, right = DAC reference for echo cancellation).
esp_codec_dev_handle_t get_record_handle(void);

/// Switch the speaker amplifier (on the IO expander).
void board_set_speaker_amp(bool on);

/// ES8311 capture quirk: re-arm the ADC after the I2S clock is running. Call once capture has started.
void board_arm_mic(void);

/// The internal I2C bus (codec, IO expander, power chip, touch), for other drivers on it (input.c: touch).
i2c_master_bus_handle_t board_i2c_bus(void);

/// Why the watch started (ESP reset reason and the power chip's wake source), for the boot log.
const char *board_power_why(void);

/// The battery, from the power chip: voltage (mV), a rough charge level (0-100, from the voltage), and whether USB
/// power is in (then it's charging, and the level reads a little high). False if the chip didn't answer.
bool board_battery(int *mv, int *percent, bool *usb);

/// Power-button clicks the power chip saw since the last call: 0 none, 1 single click, 2 double click.
int board_power_button(void);

/// Cut the power (the power chip's shutdown command). A single click on the power button turns it back on.
void board_power_off(void);

#ifdef __cplusplus
}
#endif
