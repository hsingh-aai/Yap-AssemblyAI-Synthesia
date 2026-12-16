// The hardware the Mac doesn't have: the board (IO expander, power chip), the LiveKit media pipelines and the ES8311
// mic/speaker (audio.h). The mic hands out silence at the real 16 kHz rate with a level the meters can show; the
// speaker swallows samples at the same rate.

#include <math.h>
#include <string.h>

#include <mutex>

#include "esp_log.h"
#include "esp_timer.h"

#include "audio.h"
#include "board.h"
#include "media.h"

#include "sim.h"

static const char *TAG = "sim_board";

// ---------------------------------------------------------------------------------------------------------------
// Board
// ---------------------------------------------------------------------------------------------------------------
extern "C" {
void board_init(void) { ESP_LOGI(TAG, "board: simulated StopWatch"); }
esp_codec_dev_handle_t get_playback_handle(void) { return nullptr; }
esp_codec_dev_handle_t get_record_handle(void) { return nullptr; }
void board_set_speaker_amp(bool on) { ESP_LOGI(TAG, "speaker amp %s", on ? "on" : "off"); }
void board_arm_mic(void) {}
i2c_master_bus_handle_t board_i2c_bus(void) { return nullptr; }
const char *board_power_why(void) { return "simulator start"; }
bool board_battery(int *mv, int *percent, bool *usb)
{
    *mv = 3950;  // a watch at about three quarters, off USB
    *percent = 77;
    *usb = false;
    return true;
}
int board_power_button(void) { return 0; }  // the P key posts IN_POWER_OFF directly (sim_input.cpp)
void board_power_off(void) { ESP_LOGW(TAG, "power off requested: the simulator stays on (the watch would be off)"); }

int media_init(void) { return 0; }
esp_capture_handle_t media_get_capturer(void) { return nullptr; }
av_render_handle_t media_get_renderer(void) { return nullptr; }
int av_render_reset(av_render_handle_t) { return 0; }
}

// ---------------------------------------------------------------------------------------------------------------
// Audio
// ---------------------------------------------------------------------------------------------------------------
static std::mutex mtx;
static bool running;
static int64_t mic_t;          // mic samples are "available" from this time (us) on
static int64_t spk_t;          // when the speaker queue was last drained (us)
static size_t spk_queued;
static const size_t MIC_RING = 4 * AUDIO_RATE;  // like audio.c: 4 s
static const size_t SPK_RING = 2 * AUDIO_RATE;

static size_t mic_available(int64_t now)
{
    int64_t n = (now - mic_t) * AUDIO_RATE / 1000000;
    if (n > (int64_t)MIC_RING) { mic_t = now - (int64_t)MIC_RING * 1000000 / AUDIO_RATE; n = MIC_RING; }
    return n > 0 ? (size_t)n : 0;
}

static void spk_drain(int64_t now)
{
    size_t gone = (size_t)((now - spk_t) * AUDIO_RATE / 1000000);
    spk_queued = gone >= spk_queued ? 0 : spk_queued - gone;
    spk_t = now;
}

extern "C" {
bool audio_start(void)
{
    std::lock_guard<std::mutex> lk(mtx);
    running = true;
    mic_t = spk_t = esp_timer_get_time();
    spk_queued = 0;
    return true;
}

void audio_stop(void)
{
    std::lock_guard<std::mutex> lk(mtx);
    running = false;
}

bool audio_running(void) { return running; }

size_t audio_mic_read(int16_t *out, size_t max_samples, uint32_t timeout_ms)
{
    (void)timeout_ms;  // the modes read with 0
    std::lock_guard<std::mutex> lk(mtx);
    if (!running) return 0;
    int64_t now = esp_timer_get_time();
    size_t n = mic_available(now);
    if (n > max_samples) n = max_samples;
    memset(out, 0, n * sizeof *out);
    mic_t += (int64_t)n * 1000000 / AUDIO_RATE;
    return n;
}

void audio_mic_flush(void)
{
    std::lock_guard<std::mutex> lk(mtx);
    mic_t = esp_timer_get_time();
}

void audio_mic_level(uint16_t *peak, uint16_t *rms)
{
    float level = sim_knobs.mic_level;
    if (level < 0) {  // someone talking nearby: a level that wanders
        float t = esp_timer_get_time() / 1e6f;
        level = 0.45f + 0.25f * sinf(t * 2.3f) * sinf(t * 0.9f + 1.0f) + 0.08f * sinf(t * 11.0f);
    }
    if (level < 0) level = 0;
    if (level > 1) level = 1;
    float db = level * 60.0f - 60.0f;  // the inverse of the modes' meter()
    float r = 32768.0f * powf(10.0f, db / 20.0f);
    *rms = (uint16_t)(r > 32767 ? 32767 : r);
    *peak = (uint16_t)(r * 2 > 32767 ? 32767 : r * 2);
}

uint32_t audio_mic_overruns(void) { return 0; }

size_t audio_play(const int16_t *pcm, size_t samples, uint32_t timeout_ms)
{
    (void)pcm;
    (void)timeout_ms;
    std::lock_guard<std::mutex> lk(mtx);
    spk_drain(esp_timer_get_time());
    size_t room = SPK_RING - spk_queued;
    if (samples > room) samples = room;
    spk_queued += samples;
    return samples;
}

size_t audio_play_queued(void)
{
    std::lock_guard<std::mutex> lk(mtx);
    spk_drain(esp_timer_get_time());
    return spk_queued;
}

void audio_play_flush(void)
{
    std::lock_guard<std::mutex> lk(mtx);
    spk_queued = 0;
}

void audio_speaker(bool on) { (void)on; }
}
