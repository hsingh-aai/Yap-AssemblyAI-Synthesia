// AssemblyAI streaming speech-to-text (see stt.h).

#include "stt.h"

#include <stdio.h>
#include <string.h>

#include "cJSON.h"
#include "esp_crt_bundle.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "esp_websocket_client.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "nvs.h"

static const char *TAG = "stt";

// universal-streaming-english + format_turns: each finished turn arrives twice, first raw (end_of_turn) and then
// punctuated (end_of_turn + turn_is_formatted). We keep only the formatted one, so no turn is shown twice.
#define STT_URI "wss://streaming.assemblyai.com/v3/ws?sample_rate=16000&encoding=pcm_s16le" \
                "&speech_model=universal-streaming-english&format_turns=true"

#define FINAL_MAX   2048
#define PARTIAL_MAX 512
#define MSG_MAX     (24 * 1024)  // a long turn carries every word with timings

static esp_websocket_client_handle_t client;
static SemaphoreHandle_t mtx;
static char *final_txt, *partial_txt, *msg;  // PSRAM
static size_t msg_len;
static volatile bool ready, failed, done;
static volatile uint32_t version;
static int last_turn = -1;
static int64_t start_us;
static char why[64];
static char headers[160];  // "Authorization: <key>\r\n" only between building it and the client copying it; never logged

static bool load_key(char *out, size_t len)
{
    nvs_handle_t h;
    if (nvs_open("aai", NVS_READONLY, &h) != ESP_OK) return false;
    size_t n = len;
    bool ok = nvs_get_str(h, "key", out, &n) == ESP_OK && out[0];
    nvs_close(h);
    return ok;
}

bool stt_has_key(void)
{
    char k[128];
    bool ok = load_key(k, sizeof k);
    memset(k, 0, sizeof k);
    return ok;
}

static void set_failed(const char *w)
{
    if (!failed) {
        strlcpy(why, w, sizeof why);
        failed = true;
        ESP_LOGW(TAG, "STT failed: %s", why);
    }
}

static void on_message(const char *json, size_t len)
{
    cJSON *root = cJSON_ParseWithLength(json, len);
    if (!root) {
        ESP_LOGW(TAG, "STT unparsable message (%u bytes)", (unsigned)len);
        return;
    }
    const char *type = cJSON_GetStringValue(cJSON_GetObjectItem(root, "type"));
    if (!type) {
        // Errors come as {"error": "..."} (no type) before the server closes.
        const char *err = cJSON_GetStringValue(cJSON_GetObjectItem(root, "error"));
        if (err) {
            ESP_LOGW(TAG, "STT server error: %.120s", err);
            set_failed("AssemblyAI said no");
        }
    } else if (strcmp(type, "Begin") == 0) {
        ready = true;
        ESP_LOGI(TAG, "STT ready in %d ms", (int)((esp_timer_get_time() - start_us) / 1000));
    } else if (strcmp(type, "Turn") == 0) {
        const char *t = cJSON_GetStringValue(cJSON_GetObjectItem(root, "transcript"));
        bool eot = cJSON_IsTrue(cJSON_GetObjectItem(root, "end_of_turn"));
        bool fmt = cJSON_IsTrue(cJSON_GetObjectItem(root, "turn_is_formatted"));
        cJSON *ord = cJSON_GetObjectItem(root, "turn_order");
        int order = cJSON_IsNumber(ord) ? ord->valueint : -1;
        if (t) {
            xSemaphoreTake(mtx, portMAX_DELAY);
            if (eot && fmt) {
                if (order > last_turn && t[0]) {
                    size_t n = strlen(final_txt);
                    if (n && n < FINAL_MAX - 2) final_txt[n++] = ' ', final_txt[n] = 0;
                    strlcpy(final_txt + n, t, FINAL_MAX - n);
                    last_turn = order;
                    ESP_LOGI(TAG, "STT turn %d: %u chars", order, (unsigned)strlen(t));
                }
                partial_txt[0] = 0;
            } else if (order > last_turn) {
                strlcpy(partial_txt, t, PARTIAL_MAX);
            }
            version++;
            xSemaphoreGive(mtx);
        }
    } else if (strcmp(type, "Termination") == 0) {
        cJSON *a = cJSON_GetObjectItem(root, "audio_duration_seconds");
        ESP_LOGI(TAG, "STT terminated after %.1f s of audio", cJSON_IsNumber(a) ? a->valuedouble : -1.0);
        done = true;
    }
    cJSON_Delete(root);
}

static void on_event(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    esp_websocket_event_data_t *d = (esp_websocket_event_data_t *)data;
    switch (id) {
    case WEBSOCKET_EVENT_CONNECTED:
        ESP_LOGI(TAG, "STT connected in %d ms", (int)((esp_timer_get_time() - start_us) / 1000));
        break;
    case WEBSOCKET_EVENT_DATA:
        if (d->op_code == 0x08) {  // close frame: 2-byte code, then a reason
            int code = d->data_len >= 2 ? ((uint8_t)d->data_ptr[0] << 8) | (uint8_t)d->data_ptr[1] : 0;
            ESP_LOGW(TAG, "STT closed by server: %d %.*s", code, d->data_len > 2 ? (int)(d->data_len - 2) : 0,
                     d->data_len > 2 ? d->data_ptr + 2 : "");
            if (code == 1008 || code == 3001 || code == 4001 || code == 4003) set_failed("key not accepted");
            else if (!done && code != 1000) set_failed("AssemblyAI closed the session");
            done = true;
            break;
        }
        if (d->op_code != 0x01 && d->op_code != 0x00) break;  // text (and its continuations) only
        if (d->payload_offset == 0) msg_len = 0;
        if (d->payload_len > MSG_MAX - 1) {
            if (d->payload_offset == 0) ESP_LOGW(TAG, "STT message too big (%d bytes), skipped", d->payload_len);
            break;
        }
        memcpy(msg + d->payload_offset, d->data_ptr, d->data_len);
        msg_len = d->payload_offset + d->data_len;
        if (msg_len >= (size_t)d->payload_len) on_message(msg, msg_len);
        break;
    case WEBSOCKET_EVENT_ERROR:
        set_failed(ready ? "connection lost" : "can't reach AssemblyAI");
        done = true;
        break;
    case WEBSOCKET_EVENT_DISCONNECTED:
    case WEBSOCKET_EVENT_CLOSED:
        if (!done && !ready) set_failed("can't reach AssemblyAI");
        done = true;
        break;
    default:
        break;
    }
}

bool stt_start(void)
{
    stt_stop();
    if (!mtx) mtx = xSemaphoreCreateMutex();
    if (!final_txt) final_txt = heap_caps_calloc(1, FINAL_MAX, MALLOC_CAP_SPIRAM);
    if (!partial_txt) partial_txt = heap_caps_calloc(1, PARTIAL_MAX, MALLOC_CAP_SPIRAM);
    if (!msg) msg = heap_caps_malloc(MSG_MAX, MALLOC_CAP_SPIRAM);
    if (!mtx || !final_txt || !partial_txt || !msg) return false;
    final_txt[0] = partial_txt[0] = 0;
    ready = failed = done = false;
    last_turn = -1;
    why[0] = 0;
    version++;

    char key[128];
    if (!load_key(key, sizeof key)) {
        set_failed("no AssemblyAI key");
        return false;
    }
    snprintf(headers, sizeof headers, "Authorization: %s\r\n", key);
    memset(key, 0, sizeof key);

    esp_websocket_client_config_t cfg = {
        .uri = STT_URI,
        .headers = headers,
        .crt_bundle_attach = esp_crt_bundle_attach,  // verify AssemblyAI's certificate
        .buffer_size = 4096,
        .task_stack = 6144,
        .task_prio = 6,
        .network_timeout_ms = 10000,
        .disable_auto_reconnect = true,
    };
    start_us = esp_timer_get_time();
    client = esp_websocket_client_init(&cfg);
    if (!client) {
        memset(headers, 0, sizeof headers);
        set_failed("out of memory");
        return false;
    }
    memset(headers, 0, sizeof headers);  // the client keeps its own copy until stt_stop()
    esp_websocket_register_events(client, WEBSOCKET_EVENT_ANY, on_event, NULL);
    if (esp_websocket_client_start(client) != ESP_OK) {
        set_failed("can't reach AssemblyAI");
        stt_stop();
        return false;
    }
    return true;
}

bool stt_ready(void) { return ready && !failed; }
bool stt_failed(void) { return failed; }
const char *stt_why(void) { return why; }
bool stt_done(void) { return done; }

bool stt_send(const int16_t *pcm, size_t samples)
{
    if (!client || !ready || done) return false;
    return esp_websocket_client_send_bin(client, (const char *)pcm, samples * 2, pdMS_TO_TICKS(500)) >= 0;
}

uint32_t stt_text(char *final, size_t final_len, char *partial, size_t partial_len)
{
    if (!mtx || !final_txt) {
        if (final_len) final[0] = 0;
        if (partial_len) partial[0] = 0;
        return 0;
    }
    xSemaphoreTake(mtx, portMAX_DELAY);
    strlcpy(final, final_txt, final_len);
    strlcpy(partial, partial_txt, partial_len);
    uint32_t v = version;
    xSemaphoreGive(mtx);
    return v;
}

void stt_finish(void)
{
    if (!client || done) return;
    static const char term[] = "{\"type\":\"Terminate\"}";
    if (!ready || esp_websocket_client_send_text(client, term, sizeof term - 1, pdMS_TO_TICKS(500)) < 0) done = true;
}

void stt_stop(void)
{
    if (client) {
        esp_websocket_client_stop(client);
        esp_websocket_client_destroy(client);
        client = NULL;
    }
    memset(headers, 0, sizeof headers);
    ready = false;
}
