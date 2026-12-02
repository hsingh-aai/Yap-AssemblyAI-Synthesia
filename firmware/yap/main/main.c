// StopWatch firmware: the Pocket Voice carousel (app.c) with the live avatar as one of its modes.
// Wi-Fi + room credentials come from NVS (namespace "watch"), written by tools/yap_provision.py from the local
// .env. Nothing secret is compiled in. Both are optional now: without them the watch still boots into the carousel.

#include <string.h>
#include "esp_event.h"
#include "esp_log.h"
#include "esp_netif.h"
#include "esp_netif_sntp.h"
#include "esp_wifi.h"
#include "freertos/FreeRTOS.h"
#include "freertos/event_groups.h"
#include "livekit.h"
#include "nvs_flash.h"

#include "app.h"
#include "board.h"
#include "example.h"
#include "input.h"
#include "media.h"
#include "ui.h"
#include "video.h"
#include "wifi.h"

static const char *TAG = "main";

static bool nvs_get(nvs_handle_t h, const char *key, char *out, size_t len)
{
    size_t n = len;
    return nvs_get_str(h, key, out, &n) == ESP_OK && out[0];
}

// Room passes: tools/yap_provision.py writes a batch of single-use tokens ("tok0".."tokN-1", count "tok_n"), each for
// its own new room with the agent dispatched. Every join uses the next one ("tok_next", saved), because the agent deletes
// its room when it goes idle and a fresh room is what brings the agent (and the avatar) back. Older provisioning wrote a
// single "token": that is used once.
static bool next_token(char *out, size_t len)
{
    nvs_handle_t h;
    if (nvs_open("watch", NVS_READWRITE, &h) != ESP_OK) return false;
    uint32_t n = 0, next = 0;
    bool ok = false;
    if (nvs_get_u32(h, "tok_n", &n) == ESP_OK) {
        nvs_get_u32(h, "tok_next", &next);
        if (next < n) {
            char key[16];
            snprintf(key, sizeof key, "tok%u", (unsigned)next);
            ok = nvs_get(h, key, out, len);
            ESP_LOGI(TAG, "room pass %u of %u", (unsigned)(next + 1), (unsigned)n);
            nvs_set_u32(h, "tok_next", next + 1);
            nvs_commit(h);
        }
    } else if (nvs_get_u32(h, "tok_next", &next) != ESP_OK) {
        ok = nvs_get(h, "token", out, len);  // single-token provisioning: one use
        nvs_set_u32(h, "tok_next", 1);
        nvs_commit(h);
    }
    nvs_close(h);
    return ok;
}

static void splash(const char *status)
{
    ui_clear();
    ui_caption("STOPWATCH");
    ui_title("Starting", UI_PAPER);
    ui_status(status, UI_MUTED);
    ui_present();
}

void app_main(void)
{
    esp_log_level_set("*", ESP_LOG_INFO);
    esp_err_t err = nvs_flash_init();
    if (err == ESP_ERR_NVS_NO_FREE_PAGES || err == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_LOGE(TAG, "NVS needs re-provisioning (run tools/yap_provision.py)");
    }

    static char ssid[33], pass[65], url[160];
    uint32_t av_ms = 170;  // lip sync: how long to hold each frame behind its timestamp (170 matched by eye)
    uint32_t frame_px = 155;  // frame size asked from the agent (small frames survive the lossy channel best)
    uint32_t view_px = 466;   // circle diameter on screen (466 = full screen; 155 -> 466 is a smooth 3x)
    uint32_t fps = 20, quality = 60;  // frame rate and JPEG quality asked from the agent (20 fps chosen by Merv)
    uint32_t reliable = 0;            // 1 = ask for frames on the reliable (retransmitted) data channel
    bool have_wifi = false, have_room = false;
    nvs_handle_t h;
    if (nvs_open("watch", NVS_READONLY, &h) == ESP_OK) {
        have_wifi = nvs_get(h, "ssid", ssid, sizeof ssid);
        if (have_wifi && !nvs_get(h, "pass", pass, sizeof pass)) pass[0] = 0;  // open network
        have_room = nvs_get(h, "url", url, sizeof url);
        nvs_get_u32(h, "av_ms", &av_ms);
        nvs_get_u32(h, "frame_px", &frame_px);
        nvs_get_u32(h, "view_px", &view_px);
        nvs_get_u32(h, "fps", &fps);
        nvs_get_u32(h, "quality", &quality);
        nvs_get_u32(h, "reliable", &reliable);
        nvs_close(h);
    }
    ESP_LOGI(TAG, "Settings: Wi-Fi %s, avatar server %s", have_wifi ? ssid : "(none)", have_room ? url : "(none)");

    livekit_system_init();
    board_init();  // also powers the display (IO expander)
    video_init((int)av_ms, (int)view_px);
    ui_init();
    input_init();
    example_set_frame_size((int)frame_px);
    example_set_stream((int)fps, (int)quality, reliable != 0);
    media_init();

    wifi_init();
    bool wifi_ok = false;
    if (have_wifi) {  // the first saved network that's in range (wifi.h)
        splash("joining Wi-Fi");
        char joined[33] = "";
        wifi_ok = wifi_join_known(joined, sizeof joined);
        if (wifi_ok) ui_log("boot: joined '%s'", joined);
        else ui_log("boot: Wi-Fi '%s' failed: %s", joined, wifi_why());
    }
    if (wifi_ok) {
        splash("setting the clock");
        wifi_wait_time(10000);  // TLS needs the right time
    }
    if (have_room) room_init(url, next_token);
    ui_log("boot: %s", board_power_why());
    ui_log("boot: wifi %s, avatar %s, touch %s", wifi_ok ? "up" : "down", have_room ? "set up" : "not set up",
           input_touch_chip());
    app_run(wifi_ok ? MODE_BLURT : MODE_WIFI);
}
