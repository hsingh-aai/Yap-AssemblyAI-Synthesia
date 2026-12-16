#pragma once
// C++ only: the UI canvas and fonts, for code that draws outside the ui_* helpers. Draw, then ui_present().
#include "video_lcd.hpp"

#include "ui.h"

M5Canvas *ui_canvas(void);
/// One of Keenan's fonts, for drawing outside the canvas (video.cpp's status screen).
const lgfx::IFont *ui_font_ptr(ui_font_t font);
