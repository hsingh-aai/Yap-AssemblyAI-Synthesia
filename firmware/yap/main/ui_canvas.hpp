#pragma once
// C++ only: the UI canvas, for modes that draw their own shapes (Wi-Fi list, keyboard). Draw, then ui_present().
#include "video_lcd.hpp"

M5Canvas *ui_canvas(void);
