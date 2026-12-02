// ESP-IDF odds and ends for the simulator: the clock, logging, heap numbers and an in-memory NVS.

#include <stdarg.h>
#include <stdio.h>
#include <string.h>

#include <chrono>
#include <map>
#include <mutex>
#include <string>

#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "nvs.h"
#include "nvs_flash.h"

#include "sim.h"

// ---------------------------------------------------------------------------------------------------------------
// Clock: microseconds since start, like esp_timer since boot
// ---------------------------------------------------------------------------------------------------------------
static const auto t_start = std::chrono::steady_clock::now();

extern "C" int64_t esp_timer_get_time(void)
{
    return std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - t_start).count();
}

// ---------------------------------------------------------------------------------------------------------------
// Logging: the serial monitor's format, to stderr or a file
// ---------------------------------------------------------------------------------------------------------------
static FILE *log_fp;
static std::mutex log_mtx;
volatile int sim_log_errors = 0;

extern "C" void sim_log_to(const char *path)
{
    std::lock_guard<std::mutex> lk(log_mtx);
    if (log_fp && log_fp != stderr && log_fp != stdout) fclose(log_fp);
    log_fp = !path ? stderr : strcmp(path, "-") == 0 ? stdout : fopen(path, "w");
    if (!log_fp) log_fp = stderr;
}

extern "C" void sim_log(char level, const char *tag, const char *fmt, ...)
{
    if (level == 'E') sim_log_errors++;
    char msg[512];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(msg, sizeof msg, fmt, ap);
    va_end(ap);
    std::lock_guard<std::mutex> lk(log_mtx);
    FILE *f = log_fp ? log_fp : stderr;
    fprintf(f, "%c (%lld) %s: %s\n", level, (long long)(esp_timer_get_time() / 1000), tag, msg);
    fflush(f);
}

// ---------------------------------------------------------------------------------------------------------------
// Heap: typical numbers from the watch with a room closed (the Status face shows them)
// ---------------------------------------------------------------------------------------------------------------
extern "C" size_t heap_caps_get_free_size(unsigned caps) { return (caps & MALLOC_CAP_SPIRAM) ? 6100 * 1024 : 142 * 1024; }
extern "C" size_t heap_caps_get_minimum_free_size(unsigned caps) { return (caps & MALLOC_CAP_SPIRAM) ? 5900 * 1024 : 96 * 1024; }
extern "C" size_t heap_caps_get_largest_free_block(unsigned) { return 64 * 1024; }

// ---------------------------------------------------------------------------------------------------------------
// NVS in memory: "namespace/key" -> value
// ---------------------------------------------------------------------------------------------------------------
struct nvs_value {
    bool is_str;
    std::string s;
    uint32_t u;
};
static std::map<std::string, nvs_value> store;
static std::map<nvs_handle_t, std::string> handles;
static nvs_handle_t next_handle = 1;
static std::recursive_mutex nvs_mtx;

static std::string full_key(nvs_handle_t h, const char *key)
{
    auto it = handles.find(h);
    return (it == handles.end() ? std::string("?") : it->second) + "/" + key;
}

extern "C" esp_err_t nvs_flash_init(void) { return ESP_OK; }

extern "C" esp_err_t nvs_open(const char *ns, nvs_open_mode_t mode, nvs_handle_t *out)
{
    std::lock_guard<std::recursive_mutex> lk(nvs_mtx);
    if (mode == NVS_READONLY) {  // like the watch: a namespace that was never written doesn't open read-only
        std::string prefix = std::string(ns) + "/";
        bool any = false;
        for (auto &kv : store) if (kv.first.compare(0, prefix.size(), prefix) == 0) { any = true; break; }
        if (!any) return ESP_ERR_NVS_NOT_FOUND;
    }
    *out = next_handle++;
    handles[*out] = ns;
    return ESP_OK;
}

extern "C" void nvs_close(nvs_handle_t h)
{
    std::lock_guard<std::recursive_mutex> lk(nvs_mtx);
    handles.erase(h);
}

extern "C" esp_err_t nvs_commit(nvs_handle_t) { return ESP_OK; }

extern "C" esp_err_t nvs_get_str(nvs_handle_t h, const char *key, char *out, size_t *len)
{
    std::lock_guard<std::recursive_mutex> lk(nvs_mtx);
    auto it = store.find(full_key(h, key));
    if (it == store.end() || !it->second.is_str) return ESP_ERR_NVS_NOT_FOUND;
    size_t need = it->second.s.size() + 1;
    if (!out) { *len = need; return ESP_OK; }
    if (*len < need) return ESP_ERR_INVALID_ARG;
    memcpy(out, it->second.s.c_str(), need);
    *len = need;
    return ESP_OK;
}

extern "C" esp_err_t nvs_set_str(nvs_handle_t h, const char *key, const char *value)
{
    std::lock_guard<std::recursive_mutex> lk(nvs_mtx);
    store[full_key(h, key)] = nvs_value{ true, value ? value : "", 0 };
    return ESP_OK;
}

extern "C" esp_err_t nvs_get_u32(nvs_handle_t h, const char *key, uint32_t *out)
{
    std::lock_guard<std::recursive_mutex> lk(nvs_mtx);
    auto it = store.find(full_key(h, key));
    if (it == store.end() || it->second.is_str) return ESP_ERR_NVS_NOT_FOUND;
    *out = it->second.u;
    return ESP_OK;
}

extern "C" esp_err_t nvs_set_u32(nvs_handle_t h, const char *key, uint32_t value)
{
    std::lock_guard<std::recursive_mutex> lk(nvs_mtx);
    store[full_key(h, key)] = nvs_value{ false, "", value };
    return ESP_OK;
}

extern "C" esp_err_t nvs_erase_key(nvs_handle_t h, const char *key)
{
    std::lock_guard<std::recursive_mutex> lk(nvs_mtx);
    return store.erase(full_key(h, key)) ? ESP_OK : ESP_ERR_NVS_NOT_FOUND;
}
