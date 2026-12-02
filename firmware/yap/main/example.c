// StopWatch in a builder's LiveKit room (spike).
// Joins with the URL + token stored in NVS, publishes the mic (Opus), plays the avatar's audio, finds the agent,
// asks it for video with a data packet ("stopwatch.control", since SDK 0.3.12 can't invoke RPCs), and counts the
// JPEG frames arriving on "stopwatch.frame" (drawing them is the next step). See agent/STOPWATCH.md.

#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "livekit.h"
#include "board.h"
#include "media.h"
#include "example.h"
#include "video.h"

static const char *TAG = "watch";
#define AVATAR_IDENTITY "synthesia-avatar-agent"

static livekit_room_handle_t room_handle;
static char agent_identity[96];
static volatile bool hello_sent = false;
static volatile bool hello_pending = false;  // the agent isn't streaming what we asked for yet: keep asking

// frame stats (5 s windows)
static volatile uint32_t frames = 0, frame_bytes = 0;
static volatile bool ptt_down = false;
static volatile bool room_dead = false, closing = false, passes_expired = false;
// Agent presence: when the agent ends its session it deletes the room, but the SDK's auto-reconnect then re-creates an
// EMPTY room with the same name (no agent is dispatched into it). So "connected" isn't enough: the agent must be seen.
static volatile bool room_connected = false, agent_seen = false, end_request = false;
static volatile int64_t connected_us = 0;
static const int64_t AGENT_WAIT_US = 25 * 1000000LL;
static const char *room_url;
static bool (*room_next_token)(char *out, size_t len);
static bool join_room(void);
static void close_room(void);
static int frame_px = 155;

static int stream_fps = 20, stream_quality = 60;
static bool stream_reliable = false;

void example_set_frame_size(int px) { frame_px = px; }
void example_set_stream(int fps, int quality, bool reliable)
{
    stream_fps = fps;
    stream_quality = quality;
    stream_reliable = reliable;
}

static bool send_control(const char *json)
{
    if (!agent_identity[0]) return false;
    livekit_data_payload_t payload = { .bytes = (uint8_t *)json, .size = strlen(json) };
    char *dest[] = { agent_identity };
    livekit_data_publish_options_t opts = {
        .payload = &payload,
        .topic = "stopwatch.control",
        .lossy = false,
        .destination_identities = dest,
        .destination_identities_count = 1,
    };
    livekit_err_t err = livekit_room_publish_data(room_handle, &opts);
    ESP_LOGI(TAG, "control -> %s: %s (%s)", agent_identity, json, err == LIVEKIT_ERR_NONE ? "ok" : "FAILED");
    return err == LIVEKIT_ERR_NONE;
}

// Ask the agent for frames at our size. Rate-limited; re-sent whenever the agent's hello ack shows another size
// (its auto-start uses its default, and a hello sent before our data channel is ready fails).
static bool send_hello(void)
{
    static int64_t last_us = 0;
    int64_t now = esp_timer_get_time();
    if (last_us && now - last_us < 2000000) { hello_pending = true; return false; }
    last_us = now;
    char hello[128];
    snprintf(hello, sizeof hello, "{\"t\":\"hello\",\"size\":%d,\"fps\":%d,\"quality\":%d,\"reliable\":%s}", frame_px,
             stream_fps, stream_quality, stream_reliable ? "true" : "false");
    bool ok = send_control(hello);
    hello_pending = !ok;  // retried from the buttons loop until it goes out
    return ok;
}

// The ES8311 ADC needs a re-arm write after its I2S clock (re)starts, or capture stays silent. Closing a room stops
// capture and closes the codec. On a wake (rejoin), capture reopens it at a time the SDK chooses, so a single re-arm
// at connect +300 ms can land before the reopen: the 11 Nov woken room published a mic track but sent only silence.
// So re-arm at +300 ms and +1.5 s after connecting, and again on every push-to-talk press (about 90 ms, harmless).
static void arm_mic_task(void *arg)
{
    int delay_ms = (int)(intptr_t)arg;
    if (delay_ms > 0) vTaskDelay(pdMS_TO_TICKS(delay_ms));
    board_arm_mic();
    vTaskDelete(NULL);
}

static void arm_mic_later(int delay_ms)
{
    xTaskCreate(arm_mic_task, "arm_mic", 3072, (void *)(intptr_t)delay_ms, 5, NULL);
}

static void on_state_changed(livekit_connection_state_t state, void *ctx)
{
    ESP_LOGI(TAG, "Room state: %s", livekit_connection_state_str(state));
    livekit_failure_reason_t reason = livekit_room_get_failure_reason(room_handle);
    if (reason != LIVEKIT_FAILURE_REASON_NONE) {
        ESP_LOGE(TAG, "Failure reason: %s", livekit_failure_reason_str(reason));
    }
    room_connected = state == LIVEKIT_CONNECTION_STATE_CONNECTED;
    if (state == LIVEKIT_CONNECTION_STATE_CONNECTED) {
        agent_seen = false;  // must show up again (it does within ~2 s when the room is live)
        connected_us = esp_timer_get_time();
        arm_mic_later(300);
        arm_mic_later(1500);
        video_status("connected", "avatar joining...", 1);
    } else if (state == LIVEKIT_CONNECTION_STATE_FAILED || state == LIVEKIT_CONNECTION_STATE_DISCONNECTED) {
        if (closing) return;  // our own close during a rejoin
        room_dead = true;
        video_set_ring(0);
        if (reason == LIVEKIT_FAILURE_REASON_UNAUTHORIZED || reason == LIVEKIT_FAILURE_REASON_BAD_TOKEN) {
            // The room passes are past their validity (all from one batch expire together): retrying only burns passes.
            passes_expired = true;
            video_status("room passes expired", "re-run setup on the Mac", 1);
        } else {
            video_status("avatar asleep", "press yellow to wake", 1);
        }
    }
}

static void on_participant_info(const livekit_participant_info_t *info, void *ctx)
{
    ESP_LOGI(TAG, "participant %s kind=%d state=%d", info->identity ? info->identity : "?", info->kind, info->state);
    if (info->kind == LIVEKIT_PARTICIPANT_KIND_AGENT && info->identity && strcmp(info->identity, AVATAR_IDENTITY) != 0 &&
        info->state == LIVEKIT_PARTICIPANT_STATE_DISCONNECTED && strcmp(agent_identity, info->identity) == 0) {
        ESP_LOGI(TAG, "agent left the room: ending it here too");
        end_request = true;  // handled in the buttons loop (don't close the room from an SDK callback)
        return;
    }
    if (info->kind == LIVEKIT_PARTICIPANT_KIND_AGENT && info->identity &&
        strcmp(info->identity, AVATAR_IDENTITY) != 0 && info->state == LIVEKIT_PARTICIPANT_STATE_ACTIVE) {
        agent_seen = true;
        if (strcmp(agent_identity, info->identity) != 0) {
            strlcpy(agent_identity, info->identity, sizeof(agent_identity));
            hello_sent = false;
        }
        if (!hello_sent) hello_sent = send_hello();
    }
}

static void on_data_received(const livekit_data_received_t *data, void *ctx)
{
    const char *topic = data->topic ? data->topic : "";
    if (strncmp(topic, "stopwatch.", 10) == 0) agent_seen = true;
    if (strcmp(topic, "stopwatch.frame") == 0 && data->payload.size > 12) {
        frames++;
        frame_bytes += data->payload.size - 12;
        video_on_frame(data->payload.bytes, data->payload.size);
    } else if (strcmp(topic, "stopwatch.state") == 0) {
        const char *js = (const char *)data->payload.bytes;
        size_t n = data->payload.size;
        // While the avatar is on screen, state shows as a ring round its edge; text only when there's no video.
        if (memmem(js, n, "\"s\":\"listening\"", 15)) {
            if (!ptt_down) video_set_ring(0);
            video_status("ready", "hold yellow to talk", 0);
        } else if (memmem(js, n, "\"s\":\"thinking\"", 14)) {
            video_set_ring(2);
            video_status("thinking...", "", 0);
        } else if (memmem(js, n, "\"s\":\"speaking\"", 14)) {
            video_set_ring(0);
        } else if (memmem(js, n, "\"avatar_video\":false", 20)) {
            video_status("avatar joining...", "about 30 s", 0);
        }
        ESP_LOGI(TAG, "state: %.*s", (int)(n < 200 ? n : 200), js);
        const char *sz = memmem(js, n, "\"size\":", 7);
        if (memmem(js, n, "\"t\":\"hello\"", 11) && sz) {
            if (!agent_identity[0] && data->sender_identity) strlcpy(agent_identity, data->sender_identity, sizeof agent_identity);
            const char *fp = memmem(js, n, "\"fps\":", 6), *q = memmem(js, n, "\"quality\":", 10);
            bool same = atoi(sz + 7) == frame_px && (!fp || (int)(atof(fp + 6) + 0.5) == stream_fps) &&
                        (!q || atoi(q + 10) == stream_quality) &&
                        (!stream_reliable || memmem(js, n, "\"reliable\":true", 15));
            if (!same) hello_sent = send_hello();  // the agent is streaming its defaults, not what we asked for
            else hello_pending = false;
        }
    } else {
        ESP_LOGI(TAG, "data on '%s' from %s (%u bytes): %.*s", topic,
                 data->sender_identity ? data->sender_identity : "?", (unsigned)data->payload.size,
                 (int)(data->payload.size < 160 ? data->payload.size : 160), (const char *)data->payload.bytes);
    }
}

static void stats_task(void *arg)
{
    for (;;) {
        vTaskDelay(pdMS_TO_TICKS(5000));
        uint32_t f = frames, b = frame_bytes, shown, dropped, lost;
        float draw_ms, dec_ms;
        frames = frame_bytes = 0;
        video_take_stats(&shown, &dropped, &lost, &draw_ms, &dec_ms);
        ESP_LOGI(TAG, "STATS received %.1f fps (%.1f KB), shown %.1f fps, dropped %lu, lost %lu, draw %.1f ms, "
                 "decode %.1f ms | free internal %u KB, PSRAM %u KB",
                 f / 5.0f, f ? b / 1024.0f / f : 0.0f, shown / 5.0f, (unsigned long)dropped, (unsigned long)lost,
                 draw_ms, dec_ms,
                 (unsigned)(heap_caps_get_free_size(MALLOC_CAP_INTERNAL) / 1024),
                 (unsigned)(heap_caps_get_free_size(MALLOC_CAP_SPIRAM) / 1024));
    }
}

// The avatar is one mode of the carousel (mode_avatar.c), which feeds it the yellow button and calls example_service()
// from its tick. There's no lip-sync tuner any more (Merv, 11 Nov 2026): the delay comes from NVS "av_ms" (170 ms).

// Room housekeeping, called about every 20 ms while the avatar mode is on screen (never from an SDK callback).
void example_service(void)
{
    if (hello_pending && agent_identity[0] && !room_dead) send_hello();  // rate-limited to one try per 2 s
    if (!room_dead && room_connected && !agent_seen && esp_timer_get_time() - connected_us > AGENT_WAIT_US) {
        ESP_LOGW(TAG, "connected but no agent for 25 s (the room was ended and re-created empty): ending it");
        end_request = true;
    }
    if (end_request) {
        end_request = false;
        close_room();
        room_connected = false;
        room_dead = true;
        video_set_ring(0);
        video_status("avatar asleep", "press yellow to wake", 1);
    }
}

// Yellow button (KEYA) while the avatar mode is on screen: push-to-talk, or wake a room that has gone to sleep.
void example_ptt(bool down)
{
    if (down && passes_expired) {
        video_status("room passes expired", "re-run setup on the Mac", 1);
        return;
    }
    if (down && room_dead) {
        join_room();  // wake: fresh room, fresh agent + avatar
        return;
    }
    if (down != ptt_down) {
        ptt_down = down;
        if (down) arm_mic_later(0);  // make sure the mic isn't silent after a wake (see arm_mic_task)
        send_control(down ? "{\"t\":\"ptt\",\"state\":\"down\"}" : "{\"t\":\"ptt\",\"state\":\"up\"}");
        video_set_ring(down ? 1 : 2);  // green while talking, amber once sent
        if (down) video_status("listening...", "let go when done", 0);
    }
}

static char token_buf[1200];

static bool room_closed(livekit_connection_state_t st)
{
    return st == LIVEKIT_CONNECTION_STATE_DISCONNECTED || st == LIVEKIT_CONNECTION_STATE_FAILED;
}

static void close_room(void)
{
    if (room_handle == NULL) return;
    closing = true;
    livekit_room_close(room_handle);
    // livekit_room_close() only queues the close. livekit_room_destroy() then stops the engine task at once; if that
    // task hasn't handled the close yet (it's busy, e.g. the Opus encoder hogging a core), the queued close is dropped,
    // the peers are freed without stopping their tasks, and the subscriber task writes into freed memory (crash on
    // leaving Avatar, 12 Nov 2026). So wait until the engine reports Disconnected, which it does only after it has
    // stopped and freed the peers.
    int64_t t0 = esp_timer_get_time();
    while (!room_closed(livekit_room_get_state(room_handle)) && esp_timer_get_time() - t0 < 4000000) {
        vTaskDelay(pdMS_TO_TICKS(10));
    }
    int ms = (int)((esp_timer_get_time() - t0) / 1000);
    if (!room_closed(livekit_room_get_state(room_handle)))
        ESP_LOGW(TAG, "ROOM close: still %s after %d ms, destroying anyway",
                 livekit_connection_state_str(livekit_room_get_state(room_handle)), ms);
    else
        ESP_LOGI(TAG, "ROOM close: disconnected in %d ms", ms);
    livekit_room_destroy(room_handle);
    room_handle = NULL;
    closing = false;
}

// (Re)join: drop the old room if any, then connect to a fresh one with the next room pass.
static bool join_room(void)
{
    room_dead = false;
    close_room();
    agent_identity[0] = 0;
    hello_sent = false;
    hello_pending = false;
    agent_seen = false;
    end_request = false;
    ptt_down = false;
    video_reset_stream();
    if (!room_next_token || !room_next_token(token_buf, sizeof token_buf)) {
        ESP_LOGE(TAG, "No room passes left: re-run tools/yap_provision.py");
        video_status("no room passes left", "re-run setup", 1);
        return false;
    }
    video_status("waking up...", "about 30 s", 1);
    livekit_room_options_t room_options = {
        .publish = {
            .kind = LIVEKIT_MEDIA_TYPE_AUDIO,
            .audio_encode = { .codec = LIVEKIT_AUDIO_CODEC_OPUS, .sample_rate = 16000, .channel_count = 1 },
            .capturer = media_get_capturer(),
        },
        .subscribe = { .kind = LIVEKIT_MEDIA_TYPE_AUDIO, .renderer = media_get_renderer() },
        .on_state_changed = on_state_changed,
        .on_data_received = on_data_received,
        .on_participant_info = on_participant_info,
    };
    if (livekit_room_create(&room_handle, &room_options) != LIVEKIT_ERR_NONE) {
        ESP_LOGE(TAG, "Failed to create room");
        room_dead = true;
        return false;
    }
    if (livekit_room_connect(room_handle, room_url, token_buf) != LIVEKIT_ERR_NONE) {
        ESP_LOGE(TAG, "Failed to connect to room");
        room_dead = true;
        video_status("can't join", "press yellow to retry", 1);
        return false;
    }
    return true;
}

void room_init(const char *server_url, bool (*next_token)(char *out, size_t len))
{
    room_url = server_url;
    room_next_token = next_token;
    room_dead = true;  // no room until the avatar mode starts one
    xTaskCreate(stats_task, "stats", 3072, NULL, 3, NULL);
}

bool example_join(void)
{
    if (!room_url) return false;
    if (passes_expired) {
        video_status("room passes expired", "re-run setup on the Mac", 1);
        return false;
    }
    return join_room();
}

bool example_room_open(void) { return room_handle != NULL; }
bool example_configured(void) { return room_url && room_url[0] && room_next_token; }

// Leaving the avatar mode (or the agent ended the room): cancel a held push-to-talk, tell the agent to stop sending
// frames, and close. room_dead stops example_service() from later drawing "avatar asleep" over another mode.
void leave_room(void)
{
    if (room_handle == NULL) {
        room_dead = true;
        return;
    }
    if (ptt_down) {
        send_control("{\"t\":\"ptt\",\"state\":\"cancel\"}");
        ptt_down = false;
    }
    send_control("{\"t\":\"bye\"}");
    close_room();
    room_dead = true;
    room_connected = false;
    end_request = false;
    agent_identity[0] = 0;
    video_set_ring(0);
}
