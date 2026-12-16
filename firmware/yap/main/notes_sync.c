// Notetaker notes saved to the dashboard (see notes_sync.h).

#include "notes_sync.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "cJSON.h"
#include "esp_crt_bundle.h"
#include "esp_http_client.h"
#include "esp_log.h"
#include "esp_mac.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "nvs.h"

static const char *TAG = "notes_sync";

#define TRIES      3
#define TIMEOUT_MS 15000

typedef struct {
    char url[160];
    char auth[96];  // "Bearer <token>"
    char *body;
} job_t;

static bool nvs_str(const char *name, char *out, size_t len)
{
    nvs_handle_t h;
    if (nvs_open("notes", NVS_READONLY, &h) != ESP_OK) return false;
    size_t n = len;
    bool ok = nvs_get_str(h, name, out, &n) == ESP_OK && out[0];
    nvs_close(h);
    return ok;
}

static int post(const job_t *job)
{
    esp_http_client_config_t cfg = {
        .url = job->url,
        .method = HTTP_METHOD_POST,
        .crt_bundle_attach = esp_crt_bundle_attach,
        .timeout_ms = TIMEOUT_MS,
        .buffer_size = 1024,
        .buffer_size_tx = 1024,
    };
    esp_http_client_handle_t c = esp_http_client_init(&cfg);
    if (!c) return -1;
    esp_http_client_set_header(c, "authorization", job->auth);
    esp_http_client_set_header(c, "content-type", "application/json");
    esp_http_client_set_post_field(c, job->body, (int)strlen(job->body));
    int status = esp_http_client_perform(c) == ESP_OK ? esp_http_client_get_status_code(c) : -1;
    esp_http_client_cleanup(c);
    return status;
}

static void run(void *arg)
{
    job_t *job = (job_t *)arg;
    int status = -1;
    for (int i = 1; i <= TRIES; i++) {
        status = post(job);
        if (status >= 200 && status < 300) break;
        if (status == 401 || status == 400 || status == 413) break;  // retrying won't help
        ESP_LOGW(TAG, "NOTES save try %d failed (%d)", i, status);
        vTaskDelay(pdMS_TO_TICKS(2000 * i));
    }
    if (status >= 200 && status < 300) ESP_LOGI(TAG, "NOTES saved to the dashboard");
    else ESP_LOGE(TAG, "NOTES not saved to the dashboard (%d)", status);
    memset(job->auth, 0, sizeof job->auth);
    free(job->body);
    free(job);
    vTaskDelete(NULL);
}

void notes_sync_save(const char *notes, const char *transcript, bool summarized)
{
    job_t *job = calloc(1, sizeof *job);
    if (!job) return;
    char tok[72];
    if (!nvs_str("url", job->url, sizeof job->url) || !nvs_str("tok", tok, sizeof tok)) {
        ESP_LOGI(TAG, "NOTES no dashboard set up on this watch (provision with NOTES_URL and NOTES_TOKEN in .env)");
        free(job);
        return;
    }
    snprintf(job->auth, sizeof job->auth, "Bearer %s", tok);
    memset(tok, 0, sizeof tok);

    uint8_t mac[6] = { 0 };
    char device[24];
    esp_read_mac(mac, ESP_MAC_WIFI_STA);
    snprintf(device, sizeof device, "watch-%02x%02x%02x", mac[3], mac[4], mac[5]);

    cJSON *o = cJSON_CreateObject();
    cJSON_AddStringToObject(o, "notes", notes ? notes : "");
    cJSON_AddStringToObject(o, "transcript", transcript ? transcript : "");
    cJSON_AddBoolToObject(o, "summarized", summarized);
    cJSON_AddStringToObject(o, "device", device);
    job->body = cJSON_PrintUnformatted(o);
    cJSON_Delete(o);
    if (!job->body || xTaskCreate(run, "notes_sync", 6144, job, 4, NULL) != pdPASS) {
        ESP_LOGE(TAG, "NOTES not saved: out of memory");
        memset(job->auth, 0, sizeof job->auth);
        free(job->body);
        free(job);
    }
}
