// A scripted LiveKit room with a fake agent, behind the SDK calls example.c makes. It speaks the same data protocol as
// avatar/stopwatch.py: "stopwatch.state" JSON ({"s":"listening"|"thinking"|"speaking"}, the hello ack) and
// "stopwatch.frame" packets (seq u32 | t_ms u32 | w u16 | h u16 | JPEG) at 20 fps, using real 155 px avatar frames
// from sim/assets. Push-to-talk up makes the agent think, then speak, then listen again.

#include <dirent.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

#include <atomic>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "esp_log.h"
#include "esp_timer.h"
#include "livekit.h"

#include "sim.h"

static const char *TAG = "sim_livekit";
static const char *AGENT_ID = "agent-AJ_sim";

static std::vector<std::vector<uint8_t>> frames;  // JPEGs, loaded once

static void load_frames(void)
{
    if (!frames.empty()) return;
    for (int i = 0; i < 16; i++) {
        char path[1024];
        snprintf(path, sizeof path, "%s/watch_frame_%d.jpg", sim_assets_dir, i);
        FILE *f = fopen(path, "rb");
        if (!f) break;
        std::vector<uint8_t> d;
        uint8_t buf[4096];
        size_t n;
        while ((n = fread(buf, 1, sizeof buf, f)) > 0) d.insert(d.end(), buf, buf + n);
        fclose(f);
        frames.push_back(d);
    }
    if (frames.empty()) ESP_LOGE(TAG, "no avatar frames in %s: the avatar shows status text only", sim_assets_dir);
    else ESP_LOGI(TAG, "%u avatar frames from %s", (unsigned)frames.size(), sim_assets_dir);
}

enum agent_phase { A_NONE, A_JOINING, A_LISTENING, A_THINKING, A_SPEAKING, A_GONE };

struct sim_room {
    livekit_room_options_t opt;
    std::atomic<livekit_connection_state_t> state{ LIVEKIT_CONNECTION_STATE_DISCONNECTED };
    std::atomic<livekit_failure_reason_t> reason{ LIVEKIT_FAILURE_REASON_NONE };
    std::atomic<bool> stop{ false }, closing{ false }, hello{ false }, ptt_up{ false }, bye{ false }, leave{ false };
    std::thread th;
};

static std::mutex rooms_mtx;
static sim_room *current;  // the newest room (for "agent leave")

static void set_state(sim_room *r, livekit_connection_state_t s)
{
    r->state = s;
    if (r->opt.on_state_changed) r->opt.on_state_changed(s, r->opt.ctx);
}

static void send_data(sim_room *r, const char *topic, const uint8_t *p, size_t n)
{
    if (!r->opt.on_data_received) return;
    livekit_data_received_t d = {};
    d.payload.bytes = (uint8_t *)p;
    d.payload.size = n;
    d.topic = (char *)topic;
    d.sender_identity = (char *)AGENT_ID;
    r->opt.on_data_received(&d, r->opt.ctx);
}

static void send_state(sim_room *r, const char *json)
{
    send_data(r, "stopwatch.state", (const uint8_t *)json, strlen(json));
}

static void participant(sim_room *r, livekit_participant_state_t st)
{
    if (!r->opt.on_participant_info) return;
    livekit_participant_info_t p = {};
    p.identity = AGENT_ID;
    p.name = "agent";
    p.kind = LIVEKIT_PARTICIPANT_KIND_AGENT;
    p.state = st;
    r->opt.on_participant_info(&p, r->opt.ctx);
}

static bool sleep_ms(sim_room *r, int ms)
{
    for (int i = 0; i < ms / 10 && !r->stop && !r->closing; i++) usleep(10000);
    return !r->stop && !r->closing;
}

static void room_main(sim_room *r)
{
    load_frames();
    if (!sleep_ms(r, 700)) goto closed;
    if (sim_should_fail(sim_knobs.room)) {
        r->reason = LIVEKIT_FAILURE_REASON_UNAUTHORIZED;
        set_state(r, LIVEKIT_CONNECTION_STATE_FAILED);
        return;
    }
    set_state(r, LIVEKIT_CONNECTION_STATE_CONNECTED);
    if (!sleep_ms(r, 500)) goto closed;
    participant(r, LIVEKIT_PARTICIPANT_STATE_ACTIVE);  // example.c answers with its hello
    {
        agent_phase phase = A_JOINING;
        int64_t phase_t = esp_timer_get_time() / 1000, stream_t0 = 0, next_frame = 0;
        uint32_t seq = 0;
        bool acked = false;
        while (!r->stop && !r->closing) {
            int64_t now = esp_timer_get_time() / 1000;
            if (r->hello && !acked) {
                acked = true;
                send_state(r, "{\"t\":\"hello\",\"size\":155,\"fps\":20,\"quality\":60,\"reliable\":false}");
                send_state(r, "{\"t\":\"state\",\"avatar_video\":false}");
            }
            if (r->leave) {  // the agent ends its session: the avatar stops first, then the agent leaves the room
                r->leave = false;
                phase = A_GONE;
                phase_t = now;
            }
            if (phase == A_GONE && phase_t && now - phase_t > 1000) {
                phase_t = 0;
                participant(r, LIVEKIT_PARTICIPANT_STATE_DISCONNECTED);
            }
            if (phase == A_JOINING && acked && now - phase_t > 1800) {
                phase = A_LISTENING;
                phase_t = now;
                stream_t0 = now;
                send_state(r, "{\"t\":\"state\",\"s\":\"listening\",\"avatar_video\":true}");
            }
            if (r->ptt_up.exchange(false) && phase == A_LISTENING) {
                phase = A_THINKING;
                phase_t = now;
                send_state(r, "{\"t\":\"state\",\"s\":\"thinking\"}");
            }
            if (phase == A_THINKING && now - phase_t > 1300) {
                phase = A_SPEAKING;
                phase_t = now;
                send_state(r, "{\"t\":\"state\",\"s\":\"speaking\"}");
            }
            if (phase == A_SPEAKING && now - phase_t > 2800) {
                phase = A_LISTENING;
                phase_t = now;
                send_state(r, "{\"t\":\"state\",\"s\":\"listening\"}");
            }
            bool streaming = !r->bye && !frames.empty() && (phase == A_LISTENING || phase == A_THINKING || phase == A_SPEAKING);
            if (streaming && now >= next_frame) {
                next_frame = now + 50;  // 20 fps, as the watch asks for
                // Idle: mostly the closed-mouth frame; speaking: cycle through the mouths.
                static const int talk[] = { 0, 1, 2, 1 };
                size_t fi = phase == A_SPEAKING ? talk[seq % 4] % frames.size() : ((seq / 40) % 6 == 5 ? 1 % frames.size() : 0);
                const std::vector<uint8_t> &j = frames[fi];
                std::vector<uint8_t> pkt(12 + j.size());
                uint32_t s = ++seq, t = (uint32_t)(now - stream_t0);
                uint16_t w = 155, h = 155;
                memcpy(&pkt[0], &s, 4);
                memcpy(&pkt[4], &t, 4);
                memcpy(&pkt[8], &w, 2);
                memcpy(&pkt[10], &h, 2);
                memcpy(&pkt[12], j.data(), j.size());
                send_data(r, "stopwatch.frame", pkt.data(), pkt.size());
            }
            usleep(5000);
        }
    }
closed:
    if (r->closing) {
        usleep(50000);
        set_state(r, LIVEKIT_CONNECTION_STATE_DISCONNECTED);
    }
}

extern "C" {
livekit_err_t livekit_system_init(void) { return LIVEKIT_ERR_NONE; }

livekit_err_t livekit_room_create(livekit_room_handle_t *handle, const livekit_room_options_t *options)
{
    sim_room *r = new sim_room;
    r->opt = *options;
    *handle = r;
    return LIVEKIT_ERR_NONE;
}

livekit_err_t livekit_room_connect(livekit_room_handle_t handle, const char *server_url, const char *token)
{
    (void)token;  // never logged, like the SDK
    sim_room *r = (sim_room *)handle;
    ESP_LOGI(TAG, "connecting to %s", server_url ? server_url : "?");
    r->state = LIVEKIT_CONNECTION_STATE_CONNECTING;
    {
        std::lock_guard<std::mutex> lk(rooms_mtx);
        current = r;
    }
    r->th = std::thread(room_main, r);
    return LIVEKIT_ERR_NONE;
}

livekit_err_t livekit_room_close(livekit_room_handle_t handle)
{
    sim_room *r = (sim_room *)handle;
    r->closing = true;
    if (!r->th.joinable()) r->state = LIVEKIT_CONNECTION_STATE_DISCONNECTED;
    return LIVEKIT_ERR_NONE;
}

livekit_err_t livekit_room_destroy(livekit_room_handle_t handle)
{
    sim_room *r = (sim_room *)handle;
    r->stop = true;
    if (r->th.joinable()) r->th.join();
    {
        std::lock_guard<std::mutex> lk(rooms_mtx);
        if (current == r) current = nullptr;
    }
    delete r;
    return LIVEKIT_ERR_NONE;
}

livekit_connection_state_t livekit_room_get_state(livekit_room_handle_t handle) { return ((sim_room *)handle)->state; }

const char *livekit_connection_state_str(livekit_connection_state_t s)
{
    static const char *names[] = { "Disconnected", "Connecting", "Connected", "Reconnecting", "Failed" };
    return (unsigned)s < 5 ? names[s] : "?";
}

livekit_failure_reason_t livekit_room_get_failure_reason(livekit_room_handle_t handle)
{
    return ((sim_room *)handle)->reason;
}

const char *livekit_failure_reason_str(livekit_failure_reason_t reason)
{
    return reason == LIVEKIT_FAILURE_REASON_NONE ? "none" : reason == LIVEKIT_FAILURE_REASON_UNAUTHORIZED ? "unauthorized" : "other";
}

// The watch talking to the agent ("stopwatch.control"): hello, ptt down/up/cancel, bye.
livekit_err_t livekit_room_publish_data(livekit_room_handle_t handle, livekit_data_publish_options_t *o)
{
    sim_room *r = (sim_room *)handle;
    if (r->state != LIVEKIT_CONNECTION_STATE_CONNECTED) return LIVEKIT_ERR_INVALID_STATE;
    std::string js((const char *)o->payload->bytes, o->payload->size);
    if (js.find("\"t\":\"hello\"") != std::string::npos) r->hello = true;
    else if (js.find("\"state\":\"up\"") != std::string::npos) r->ptt_up = true;
    else if (js.find("\"t\":\"bye\"") != std::string::npos) r->bye = true;
    return LIVEKIT_ERR_NONE;
}
}

void sim_agent_leave(void)
{
    std::lock_guard<std::mutex> lk(rooms_mtx);
    if (current) current->leave = true;
}
