#pragma once
// Simulator stand-in for M5GFX's Panel_CO5300 and the ESP32 Bus_SPI, so video.cpp's LGFX_StopWatch class compiles
// unchanged on the Mac: its bus settings are accepted and ignored, and the "panel" is M5GFX's SDL panel (a window,
// or just a framebuffer when headless). This header shadows the real one because sim/include comes first on the
// include path. The class has its own name (aliased into lgfx::), so it can't clash with the real Panel_CO5300 that
// M5GFX.cpp compiles.

#define LGFX_USE_V1
#include <M5GFX.h>

#ifndef SPI2_HOST
#define SPI2_HOST 1
#endif
#ifndef SPI_DMA_CH_AUTO
#define SPI_DMA_CH_AUTO 3
#endif

namespace lgfx {
namespace sim {

struct Bus_SPI_sim {
    struct config_t {
        int spi_host = 0, spi_mode = 0;
        uint32_t freq_write = 0, freq_read = 0;
        bool spi_3wire = false, use_lock = false;
        int dma_channel = 0;
        int pin_sclk = -1, pin_mosi = -1, pin_miso = -1, pin_dc = -1;
        int pin_io0 = -1, pin_io1 = -1, pin_io2 = -1, pin_io3 = -1;
    };
    config_t config(void) const { return _cfg; }
    void config(const config_t &c) { _cfg = c; }
    config_t _cfg;
};

struct Panel_CO5300_sim : public lgfx::v1::Panel_sdl {
    Panel_CO5300_sim(void);
    void setBus(Bus_SPI_sim *) {}  // no bus: the SDL panel draws into memory
    const config_t &config(void) const { return Panel_sdl::config(); }
    void config(const config_t &c)
    {
        config_t k = c;
        k.offset_x = k.offset_y = 0;  // the CO5300's 6 px column offset is a controller quirk, not a picture shift
        k.memory_width = k.panel_width;
        k.memory_height = k.panel_height;
        k.readable = true;  // the simulator reads the screen back for PNGs
        Panel_sdl::config(k);
    }
    /// Bumped on every write to the panel.
    unsigned modified(void) const { return (unsigned)_modified_counter; }

    static Panel_CO5300_sim *instance;
};

}  // namespace sim

using Bus_SPI = sim::Bus_SPI_sim;
using Panel_CO5300 = sim::Panel_CO5300_sim;

}  // namespace lgfx
