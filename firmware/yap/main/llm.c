// AssemblyAI LLM Gateway (see llm.h).

#include "llm.h"

#include <stdio.h>
#include <string.h>

#include "cJSON.h"
#include "esp_crt_bundle.h"
#include "esp_heap_caps.h"
#include "esp_http_client.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "nvs.h"

static const char *TAG = "llm";

#define LLM_URL     "https://llm-gateway.assemblyai.com/v1/chat/completions"
#define RESP_MAX    (32 * 1024)  // the reply echoes the request, so it's bigger than the answer
#define ANSWER_MAX  2048
#define TIMEOUT_MS  30000

typedef struct {
    uint32_t gen;
    char key[128];
    char *body;
} job_t;

static SemaphoreHandle_t mtx;
static volatile uint32_t gen;  // bumped by every start/cancel; a job only reports if it's still current
static volatile bool done, failed;
static char why[64];
static char *answer;  // PSRAM

static bool nvs_str(const char *name, char *out, size_t len)
{
    nvs_handle_t h;
    if (nvs_open("aai", NVS_READONLY, &h) != ESP_OK) return false;
    size_t n = len;
    bool ok = nvs_get_str(h, name, out, &n) == ESP_OK && out[0];
    nvs_close(h);
    return ok;
}

// The watch's fonts are ASCII only, and the face can't show markdown: map the usual typography, drop the rest.
static void clean(const char *in, char *out, size_t len)
{
    size_t n = 0;
    const unsigned char *p = (const unsigned char *)in;
    while (*p && n + 4 < len) {
        const char *rep = NULL;
        int skip = 1;
        if (p[0] == 0xE2 && p[1] == 0x80) {  // U+2000..U+203F
            skip = 3;
            switch (p[2]) {
            case 0x98: case 0x99: rep = "'"; break;
            case 0x9C: case 0x9D: rep = "\""; break;
            case 0x93: case 0x94: case 0x90: case 0x91: rep = "-"; break;
            case 0xA2: rep = "-"; break;
            case 0xA6: rep = "..."; break;
            default: rep = ""; break;
            }
        } else if (p[0] == 0xC2 && p[1] == 0xA0) {
            skip = 2; rep = " ";
        } else if (p[0] >= 0x80) {
            skip = (p[0] >= 0xF0) ? 4 : (p[0] >= 0xE0) ? 3 : (p[0] >= 0xC0) ? 2 : 1;
            rep = "";
        } else if (p[0] == '*' || p[0] == '#' || p[0] == '`' || p[0] == '_' || p[0] == '\r') {
            rep = "";
        }
        if (rep) {
            for (const char *r = rep; *r && n + 1 < len; r++) out[n++] = *r;
        } else if (p[0] == '\n' && (n == 0 || out[n - 1] == '\n')) {
            // no blank lines
        } else {
            out[n++] = (char)p[0];
        }
        for (int i = 0; i < skip && *p; i++) p++;
    }
    while (n && (out[n - 1] == '\n' || out[n - 1] == ' ')) n--;
    out[n] = 0;
}

static void finish(uint32_t g, const char *text, const char *fail)
{
    xSemaphoreTake(mtx, portMAX_DELAY);
    if (g == gen) {
        if (fail) {
            strlcpy(why, fail, sizeof why);
            failed = true;
            ESP_LOGW(TAG, "LLM failed: %s", why);
        } else {
            clean(text, answer, ANSWER_MAX);
        }
        done = true;
    }
    xSemaphoreGive(mtx);
}

static void run(void *arg)
{
    job_t *job = (job_t *)arg;
    char *resp = heap_caps_malloc(RESP_MAX, MALLOC_CAP_SPIRAM);
    const char *fail = NULL;
    char *text = NULL;
    cJSON *root = NULL;
    int64_t t0 = esp_timer_get_time();

    esp_http_client_config_t cfg = {
        .url = LLM_URL,
        .method = HTTP_METHOD_POST,
        .crt_bundle_attach = esp_crt_bundle_attach,  // verify AssemblyAI's certificate
        .timeout_ms = TIMEOUT_MS,
        .buffer_size = 2048,
        .buffer_size_tx = 1024,
    };
    esp_http_client_handle_t c = resp ? esp_http_client_init(&cfg) : NULL;
    if (!c) {
        memset(job->key, 0, sizeof job->key);
        fail = "out of memory";
        goto out;
    }
    esp_http_client_set_header(c, "authorization", job->key);  // the client keeps its own copy
    memset(job->key, 0, sizeof job->key);
    esp_http_client_set_header(c, "content-type", "application/json");

    int body_len = (int)strlen(job->body);
    if (esp_http_client_open(c, body_len) != ESP_OK) { fail = "can't reach AssemblyAI"; goto out; }
    if (esp_http_client_write(c, job->body, body_len) != body_len) { fail = "connection lost"; goto out; }
    esp_http_client_fetch_headers(c);
    int status = esp_http_client_get_status_code(c);
    int n = 0, r;
    while (n < RESP_MAX - 1 && (r = esp_http_client_read(c, resp + n, RESP_MAX - 1 - n)) > 0) n += r;
    resp[n] = 0;
    int ms = (int)((esp_timer_get_time() - t0) / 1000);

    root = cJSON_ParseWithLength(resp, n);
    if (status != 200) {
        // Errors look like {"message": "...", "metadata": {"errors": ["..."]}, "request_id": "..."}: nothing secret.
        cJSON *errs = root ? cJSON_GetObjectItem(cJSON_GetObjectItem(root, "metadata"), "errors") : NULL;
        const char *detail = cJSON_GetStringValue(cJSON_GetArrayItem(errs, 0));
        if (!detail && root) detail = cJSON_GetStringValue(cJSON_GetObjectItem(root, "message"));
        ESP_LOGW(TAG, "LLM HTTP %d after %d ms: %.120s", status, ms, detail ? detail : "(no detail)");
        if (status == 401 || status == 403) fail = "key not accepted";
        else if (detail && strstr(detail, "access to this")) fail = "this key can't use that model";
        else if (status == 429) fail = "too many requests";
        else if (status >= 500) fail = "AssemblyAI is having trouble";
        else if (status <= 0) fail = "no answer";
        else fail = "AssemblyAI said no";
        goto out;
    }
    cJSON *msg = cJSON_GetObjectItem(cJSON_GetArrayItem(cJSON_GetObjectItem(root, "choices"), 0), "message");
    text = cJSON_GetStringValue(cJSON_GetObjectItem(msg, "content"));
    if (!text || !text[0]) { fail = "empty answer"; goto out; }
    cJSON *usage = cJSON_GetObjectItem(root, "usage");
    cJSON *out_tok = cJSON_GetObjectItem(usage, "completion_tokens");
    ESP_LOGI(TAG, "LLM answer in %d ms: %u chars, %d tokens out", ms, (unsigned)strlen(text),
             cJSON_IsNumber(out_tok) ? out_tok->valueint : -1);

out:
    finish(job->gen, text, fail);
    if (root) cJSON_Delete(root);
    if (c) esp_http_client_cleanup(c);
    heap_caps_free(resp);
    cJSON_free(job->body);
    heap_caps_free(job);
    vTaskDelete(NULL);
}

bool llm_start(const char *system, const char *user, int max_tokens)
{
    if (!mtx) mtx = xSemaphoreCreateMutex();
    if (!answer) answer = heap_caps_calloc(1, ANSWER_MAX, MALLOC_CAP_SPIRAM);
    xSemaphoreTake(mtx, portMAX_DELAY);
    uint32_t g = ++gen;
    done = failed = false;
    why[0] = 0;
    if (answer) answer[0] = 0;
    xSemaphoreGive(mtx);

    const char *err = NULL;
    job_t *job = heap_caps_calloc(1, sizeof *job, MALLOC_CAP_INTERNAL);  // holds the key briefly: not in PSRAM
    char model[48];
    if (!nvs_str("llm", model, sizeof model)) strlcpy(model, LLM_DEFAULT_MODEL, sizeof model);
    if (!answer || !job) err = "out of memory";
    else if (!nvs_str("key", job->key, sizeof job->key)) err = "no AssemblyAI key";
    if (!err) {
        cJSON *req = cJSON_CreateObject();
        cJSON_AddStringToObject(req, "model", model);
        cJSON_AddNumberToObject(req, "max_tokens", max_tokens);
        cJSON *msgs = cJSON_AddArrayToObject(req, "messages");
        cJSON *m = cJSON_CreateObject();
        cJSON_AddStringToObject(m, "role", "system");
        cJSON_AddStringToObject(m, "content", system);
        cJSON_AddItemToArray(msgs, m);
        m = cJSON_CreateObject();
        cJSON_AddStringToObject(m, "role", "user");
        cJSON_AddStringToObject(m, "content", user);
        cJSON_AddItemToArray(msgs, m);
        job->body = cJSON_PrintUnformatted(req);
        cJSON_Delete(req);
        job->gen = g;
        if (!job->body) err = "out of memory";
    }
    // 8 KB internal stack: TLS handshakes need it, and NVS/flash work can't run on a PSRAM stack.
    if (!err && xTaskCreate(run, "llm", 8192, job, 5, NULL) != pdPASS) err = "out of memory";
    if (err) {
        if (job) {
            memset(job->key, 0, sizeof job->key);
            if (job->body) cJSON_free(job->body);
            heap_caps_free(job);
        }
        finish(g, NULL, err);
        return false;
    }
    ESP_LOGI(TAG, "LLM asking %s (%u chars in)", model, (unsigned)strlen(user));
    return true;
}

bool llm_done(void) { return done; }
bool llm_failed(void) { return failed; }
const char *llm_why(void) { return why; }

size_t llm_result(char *out, size_t len)
{
    if (!len) return 0;
    out[0] = 0;
    if (!mtx || !answer) return 0;
    xSemaphoreTake(mtx, portMAX_DELAY);
    if (done && !failed) strlcpy(out, answer, len);
    xSemaphoreGive(mtx);
    return strlen(out);
}

void llm_cancel(void)
{
    if (!mtx) return;
    xSemaphoreTake(mtx, portMAX_DELAY);
    gen++;
    done = failed = false;
    xSemaphoreGive(mtx);
}
