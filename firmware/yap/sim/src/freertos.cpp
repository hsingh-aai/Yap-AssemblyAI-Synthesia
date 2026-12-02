// FreeRTOS on POSIX threads, just enough for the watch UI: tasks are detached threads, queues and semaphores are a
// mutex + condition variable, one tick is 1 ms. Priorities and cores are ignored (the Mac has plenty of both).

#include <pthread.h>
#include <string.h>
#include <unistd.h>

#include <chrono>
#include <condition_variable>
#include <deque>
#include <mutex>
#include <vector>

#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "freertos/task.h"

using clk = std::chrono::steady_clock;

static clk::time_point deadline(TickType_t ticks)
{
    return clk::now() + std::chrono::milliseconds(ticks);
}

// ---------------------------------------------------------------------------------------------------------------
// Tasks
// ---------------------------------------------------------------------------------------------------------------
struct sim_task {
    TaskFunction_t fn;
    void *arg;
    char name[16];
};

static void *task_main(void *p)
{
    sim_task *t = (sim_task *)p;
    pthread_setname_np(t->name);
    t->fn(t->arg);
    return nullptr;  // a FreeRTOS task must not return, but a thread may
}

extern "C" BaseType_t xTaskCreatePinnedToCore(TaskFunction_t fn, const char *name, uint32_t, void *arg, UBaseType_t,
                                              TaskHandle_t *out, BaseType_t)
{
    sim_task *t = new sim_task{ fn, arg, {} };
    strlcpy(t->name, name ? name : "task", sizeof t->name);
    pthread_attr_t attr;
    pthread_attr_init(&attr);
    pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
    pthread_attr_setstacksize(&attr, 1 << 20);  // the watch's stacks are 3-8 KB; the Mac's libc wants more
    pthread_t th;
    int err = pthread_create(&th, &attr, task_main, t);
    pthread_attr_destroy(&attr);
    if (out) *out = t;
    return err == 0 ? pdPASS : pdFAIL;
}

extern "C" void vTaskDelay(TickType_t ticks) { usleep((useconds_t)ticks * 1000); }

extern "C" void vTaskDelete(TaskHandle_t t)
{
    if (t == nullptr) pthread_exit(nullptr);  // only "delete myself" is used
}

extern "C" TickType_t xTaskGetTickCount(void) { return (TickType_t)(esp_timer_get_time() / 1000); }
extern "C" UBaseType_t uxTaskGetStackHighWaterMark(TaskHandle_t) { return 4096; }

// ---------------------------------------------------------------------------------------------------------------
// Queues
// ---------------------------------------------------------------------------------------------------------------
struct sim_queue {
    std::mutex m;
    std::condition_variable not_empty, not_full;
    std::deque<std::vector<uint8_t>> items;
    size_t length, item_size;
};

extern "C" QueueHandle_t xQueueCreate(UBaseType_t length, UBaseType_t item_size)
{
    sim_queue *q = new sim_queue;
    q->length = length;
    q->item_size = item_size;
    return q;
}

extern "C" BaseType_t xQueueSend(QueueHandle_t q, const void *item, TickType_t wait)
{
    std::unique_lock<std::mutex> lk(q->m);
    auto room = [q] { return q->items.size() < q->length; };
    if (wait == portMAX_DELAY) q->not_full.wait(lk, room);
    else if (!q->not_full.wait_until(lk, deadline(wait), room)) return pdFALSE;
    const uint8_t *p = (const uint8_t *)item;
    q->items.emplace_back(p, p + q->item_size);
    q->not_empty.notify_one();
    return pdTRUE;
}

extern "C" BaseType_t xQueueReceive(QueueHandle_t q, void *item, TickType_t wait)
{
    std::unique_lock<std::mutex> lk(q->m);
    auto some = [q] { return !q->items.empty(); };
    if (wait == portMAX_DELAY) q->not_empty.wait(lk, some);
    else if (!q->not_empty.wait_until(lk, deadline(wait), some)) return pdFALSE;
    memcpy(item, q->items.front().data(), q->item_size);
    q->items.pop_front();
    q->not_full.notify_one();
    return pdTRUE;
}

extern "C" UBaseType_t uxQueueMessagesWaiting(QueueHandle_t q)
{
    std::lock_guard<std::mutex> lk(q->m);
    return (UBaseType_t)q->items.size();
}

extern "C" void vQueueDelete(QueueHandle_t q) { delete q; }

// ---------------------------------------------------------------------------------------------------------------
// Semaphores (mutexes are binary semaphores that start given; the UI never takes one recursively)
// ---------------------------------------------------------------------------------------------------------------
struct sim_sem {
    std::mutex m;
    std::condition_variable cv;
    int count;
};

extern "C" SemaphoreHandle_t xSemaphoreCreateMutex(void) { return new sim_sem{ {}, {}, 1 }; }
extern "C" SemaphoreHandle_t xSemaphoreCreateBinary(void) { return new sim_sem{ {}, {}, 0 }; }

extern "C" BaseType_t xSemaphoreTake(SemaphoreHandle_t s, TickType_t wait)
{
    std::unique_lock<std::mutex> lk(s->m);
    auto avail = [s] { return s->count > 0; };
    if (wait == portMAX_DELAY) s->cv.wait(lk, avail);
    else if (!s->cv.wait_until(lk, deadline(wait), avail)) return pdFALSE;
    s->count--;
    return pdTRUE;
}

extern "C" BaseType_t xSemaphoreGive(SemaphoreHandle_t s)
{
    std::lock_guard<std::mutex> lk(s->m);
    if (s->count > 0) return pdFALSE;
    s->count++;
    s->cv.notify_one();
    return pdTRUE;
}

extern "C" void vSemaphoreDelete(SemaphoreHandle_t s) { delete s; }

// ---------------------------------------------------------------------------------------------------------------
// Critical sections: one process-wide recursive lock (they guard a few bytes, e.g. ui.cpp's log ring)
// ---------------------------------------------------------------------------------------------------------------
static std::recursive_mutex critical;
extern "C" void sim_critical_enter(portMUX_TYPE *) { critical.lock(); }
extern "C" void sim_critical_exit(portMUX_TYPE *) { critical.unlock(); }
