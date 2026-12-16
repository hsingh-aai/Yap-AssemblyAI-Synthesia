#pragma once
// Keenan's typefaces as VLW fonts (tools/keenan_fonts.py). Sizes are device px.
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

extern const uint8_t kf_serif_md_17[13687];  // network names (Figma 9)
extern const uint8_t kf_serif_md_25[26333];  // Status stat values (13)
extern const uint8_t kf_serif_md_36[50292];  // Wi-Fi network name (19)
extern const uint8_t kf_serif_md_48[89784];  // Avatar headline, ui_title (25)
extern const uint8_t kf_serif_md_53[108366];  // Scanning (28)
extern const uint8_t kf_serif_bk_65[154671];  // Status 'Online' (34)
extern const uint8_t kf_mono_md_12[8239];  // Log summary (6.5)
extern const uint8_t kf_mono_md_13[9260];  // stat labels, list footer (7)
extern const uint8_t kf_mono_md_15[11495];  // rim hints, buttons, special keys (8)
extern const uint8_t kf_mono_md_17[13477];  // rim titles, meta lines, log rows (9)
extern const uint8_t kf_mono_md_21[20091];  // keyboard letters (11)

#ifdef __cplusplus
}
#endif
