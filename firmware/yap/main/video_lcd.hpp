#pragma once
// C++ only: the panel device that video.cpp owns, so ui.cpp can draw on the same screen (under video_lock()).
#define LGFX_USE_V1
#include <M5GFX.h>

lgfx::LGFX_Device &video_lcd(void);
