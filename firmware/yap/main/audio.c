// Mic + speaker outside LiveKit (see audio.h).
//
// Codec hand-over rules (esp_codec_dev 1.4, read 11 Nov 2026):
//  - the playback and record devices share one ES8311; closing either disables the codec for both;
//  - opening a device already marked open returns OK without re-enabling the codec.
// LiveKit closes the record device when a room ends but leaves av_render's playback device marked open, so
// mode_avatar.c calls av_render_reset() on leave. Here both devices are opened together and closed together.

#include "audio.h"

#include <math.h>
#include <string.h>
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/stream_buffer.h"
#include "freertos/task.h"

#include "board.h"
#include "example.h"

static const char *TAG = "audio";

#define BLOCK      320                       // 20 ms of 16 kHz mono
#define MIC_BYTES  (AUDIO_RATE * 2 * 4)      // 4 s of mic
#define SPK_BYTES  (AUDIO_RATE * 2 * 2)      // 2 s of playback

static StreamBufferHandle_t mic_sb, spk_sb;
static StaticStreamBuffer_t mic_sb_s, spk_sb_s;
static SemaphoreHandle_t done_sem;
static volatile bool running;
static volatile uint16_t lvl_peak, lvl_rms;
static volatile uint32_t overruns;
static volatile bool flush_req;  // the writer drains the speaker ring itself (a blocked stream buffer can't be reset)
static esp_codec_dev_handle_t rec, play;

static void reader_task(void *arg)
{
    int16_t st[BLOCK * 2], mono[BLOCK];
    board_arm_mic();  // the ES8311 ADC stays silent until re-armed after its clock starts
    // Diagnostics: both channels' levels once a second (debug level; used to find the mic gain, 11 Nov 2026).
    double dsum[2] = { 0, 0 };
    int32_t dpk[2] = { 0, 0 };
    int dblocks = 0;
    float hp_x = 0, hp_y = 0;
    while (running) {
        if (esp_codec_dev_read(rec, st, sizeof st) != 0) {
            vTaskDelay(pdMS_TO_TICKS(10));
            continue;
        }
        int32_t peak = 0;
        int64_t sum = 0;
        for (int i = 0; i < BLOCK * 2; i++) {
            int32_t a = st[i] < 0 ? -st[i] : st[i];
            dsum[i & 1] += (double)st[i] * st[i];
            if (a > dpk[i & 1]) dpk[i & 1] = a;
        }
        if (++dblocks == 50) {
            ESP_LOGD(TAG, "AUDIO mic L rms %d peak %d | R rms %d peak %d", (int)sqrt(dsum[0] / (BLOCK * 50)), (int)dpk[0],
                     (int)sqrt(dsum[1] / (BLOCK * 50)), (int)dpk[1]);
            dsum[0] = dsum[1] = 0;
            dpk[0] = dpk[1] = 0;
            dblocks = 0;
        }
        for (int i = 0; i < BLOCK; i++) {
            // Left = mic. Remove its DC offset with a one-pole high-pass (~25 Hz) before anything uses it.
            float x = st[2 * i];
            hp_y = x - hp_x + 0.99f * hp_y;
            hp_x = x;
            float f = hp_y > 32767.0f ? 32767.0f : (hp_y < -32768.0f ? -32768.0f : hp_y);
            int16_t v = (int16_t)f;
            mono[i] = v;
            int32_t a = v < 0 ? -v : v;
            if (a > peak) peak = a;
            sum += (int32_t)v * v;
        }
        lvl_peak = (uint16_t)(peak > 32767 ? 32767 : peak);
        float r = sqrtf((float)(sum / BLOCK));
        lvl_rms = (uint16_t)(r > 32767.0f ? 32767.0f : r);
        // Whole blocks only: a partial write would leave the ring misaligned.
        if (xStreamBufferSpacesAvailable(mic_sb) >= sizeof mono) xStreamBufferSend(mic_sb, mono, sizeof mono, 0);
        else overruns++;
    }
    xSemaphoreGive(done_sem);
    vTaskDelete(NULL);
}

static void writer_task(void *arg)
{
    int16_t mono[BLOCK], st[BLOCK * 2];
    while (running) {
        if (flush_req) {
            while (xStreamBufferReceive(spk_sb, mono, sizeof mono, 0) > 0) {}
            flush_req = false;
        }
        size_t n = xStreamBufferReceive(spk_sb, mono, sizeof mono, pdMS_TO_TICKS(50));
        n /= 2;
        if (!n) continue;
        for (size_t i = 0; i < n; i++) st[2 * i] = st[2 * i + 1] = mono[i];
        esp_codec_dev_write(play, st, (int)(n * 4));
    }
    xSemaphoreGive(done_sem);
    vTaskDelete(NULL);
}

bool audio_start(void)
{
    if (running) return true;
    if (example_room_open()) {
        ESP_LOGW(TAG, "AUDIO busy: an avatar room owns the codec");
        return false;
    }
    if (!mic_sb) {
        uint8_t *m = heap_caps_malloc(MIC_BYTES + 2, MALLOC_CAP_SPIRAM);
        uint8_t *s = heap_caps_malloc(SPK_BYTES + 2, MALLOC_CAP_SPIRAM);
        if (!m || !s) return false;
        // A static stream buffer holds one byte LESS than its size. With an odd capacity a partial write splits a
        // sample and every later sample plays byte-shifted: full-scale noise (the end of Blurt's playback, 11 Nov 2026).
        // Size + 1 gives exactly the even capacity wanted; all transfers are whole samples.
        mic_sb = xStreamBufferCreateStatic(MIC_BYTES + 1, 1, m, &mic_sb_s);
        spk_sb = xStreamBufferCreateStatic(SPK_BYTES + 1, 1, s, &spk_sb_s);
        done_sem = xSemaphoreCreateCounting(2, 0);
    }
    rec = get_record_handle();
    play = get_playback_handle();
    esp_codec_dev_sample_info_t fs = { .bits_per_sample = 16, .channel = 2, .sample_rate = AUDIO_RATE };
    if (esp_codec_dev_open(rec, &fs) != 0 || esp_codec_dev_open(play, &fs) != 0) {
        ESP_LOGE(TAG, "AUDIO codec open failed");
        esp_codec_dev_close(rec);
        esp_codec_dev_close(play);
        return false;
    }
    esp_codec_dev_set_in_gain(rec, BOARD_MIC_GAIN_DB);
    esp_codec_dev_set_out_vol(play, CONFIG_LK_EXAMPLE_SPEAKER_VOLUME);
    xStreamBufferReset(mic_sb);
    xStreamBufferReset(spk_sb);
    overruns = 0;
    lvl_peak = lvl_rms = 0;
    running = true;
    xTaskCreatePinnedToCore(reader_task, "aud_rd", 4096, NULL, 9, NULL, 0);
    xTaskCreatePinnedToCore(writer_task, "aud_wr", 4096, NULL, 9, NULL, 0);
    ESP_LOGI(TAG, "AUDIO start (16 kHz, mic + speaker)");
    return true;
}

void audio_stop(void)
{
    if (!running) return;
    running = false;
    for (int i = 0; i < 2; i++) xSemaphoreTake(done_sem, pdMS_TO_TICKS(500));
    audio_speaker(false);
    esp_codec_dev_close(play);
    esp_codec_dev_close(rec);
    xStreamBufferReset(mic_sb);
    xStreamBufferReset(spk_sb);
    ESP_LOGI(TAG, "AUDIO stop (mic overruns %u)", (unsigned)overruns);
}

bool audio_running(void) { return running; }

size_t audio_mic_read(int16_t *out, size_t max_samples, uint32_t timeout_ms)
{
    if (!running || !mic_sb) return 0;
    return xStreamBufferReceive(mic_sb, out, max_samples * 2, pdMS_TO_TICKS(timeout_ms)) / 2;
}

void audio_mic_flush(void)
{
    if (mic_sb) xStreamBufferReset(mic_sb);
}

void audio_mic_level(uint16_t *peak, uint16_t *rms)
{
    if (peak) *peak = lvl_peak;
    if (rms) *rms = lvl_rms;
}

uint32_t audio_mic_overruns(void) { return overruns; }

size_t audio_play(const int16_t *pcm, size_t samples, uint32_t timeout_ms)
{
    if (!running || !spk_sb) return 0;
    size_t bytes = xStreamBufferSend(spk_sb, pcm, samples * 2, pdMS_TO_TICKS(timeout_ms));
    if (bytes & 1) ESP_LOGE(TAG, "AUDIO odd write (%u bytes): playback misaligned", (unsigned)bytes);  // can't happen now
    return bytes / 2;
}

size_t audio_play_queued(void) { return spk_sb ? xStreamBufferBytesAvailable(spk_sb) / 2 : 0; }

void audio_play_flush(void)
{
    if (running) flush_req = true;  // takes effect within 50 ms (the writer's wait)
}

void audio_speaker(bool on) { board_set_speaker_amp(on); }
