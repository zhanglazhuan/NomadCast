"""Host tests for the production event dispatcher and cooperative app lifecycle.
Run: python tests/runtime/test_owner_services.py (requires gcc).
"""
from pathlib import Path
import os
import shutil
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[2]
CC = shutil.which("gcc")
if not CC:
    raise SystemExit("gcc is required")
with tempfile.TemporaryDirectory(prefix="nomadcast-owner-") as directory:
    work = Path(directory)
    headers = {
        "esp_log.h": "#pragma once\n#define ESP_LOGI(tag, ...) ((void)(tag))\n#define ESP_LOGE(tag, ...) ((void)(tag))\n#define ESP_LOGW(tag, ...) ((void)(tag))\n#define ESP_LOGD(tag, ...) ((void)(tag))\n",
        "freertos/FreeRTOS.h": r"""
#pragma once
#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>
#define pdTRUE 1
#define pdFALSE 0
#define portMAX_DELAY 0xffffffffu
#define pdMS_TO_TICKS(ms) (ms)
typedef int portMUX_TYPE;
#define portMUX_INITIALIZER_UNLOCKED 0
#define portENTER_CRITICAL(lock) ((void)(lock))
#define portEXIT_CRITICAL(lock) ((void)(lock))
""",
        "freertos/task.h": "#pragma once\n",
        "freertos/semphr.h": r"""
#pragma once
#include "FreeRTOS.h"
typedef void *SemaphoreHandle_t;
static inline void *xSemaphoreCreateMutex(void) { return (void *)1; }
static inline int xSemaphoreTake(void *m, unsigned ticks) { (void)m; (void)ticks; return pdTRUE; }
static inline void xSemaphoreGive(void *m) { (void)m; }
""",
        "freertos/queue.h": r"""
#pragma once
#include "FreeRTOS.h"
#include <stdlib.h>
#include <string.h>
static bool mock_queue_fail;
typedef struct { unsigned item, capacity, count, head, tail; unsigned char *data; } *QueueHandle_t;
static inline QueueHandle_t xQueueCreate(unsigned capacity, unsigned item) {
    if (mock_queue_fail) return NULL;
    QueueHandle_t q = calloc(1, sizeof(*q));
    q->capacity = capacity; q->item = item; q->data = malloc(capacity * item); return q;
}
static inline int xQueueSend(QueueHandle_t q, const void *item, unsigned wait) {
    (void)wait; if (q->count == q->capacity) return pdFALSE;
    memcpy(q->data + q->head * q->item, item, q->item);
    q->head = (q->head + 1) % q->capacity; ++q->count; return pdTRUE;
}
static inline int xQueueReceive(QueueHandle_t q, void *item, unsigned wait) {
    (void)wait; if (!q->count) return pdFALSE;
    memcpy(item, q->data + q->tail * q->item, q->item);
    q->tail = (q->tail + 1) % q->capacity; --q->count; return pdTRUE;
}
""",
        "lvgl.h": r"""
#pragma once
#include <stdlib.h>
#include <stdbool.h>
#include <stdint.h>
typedef struct lv_obj_t { struct lv_obj_t *parent, *child, *next; } lv_obj_t;
typedef struct { int unused; } lv_group_t;
typedef struct lv_timer_t { void (*callback)(struct lv_timer_t *); } lv_timer_t;
static int live_objects;
static lv_obj_t layer;
static inline lv_obj_t *lv_layer_top(void) { return &layer; }
static inline lv_obj_t *lv_obj_create(lv_obj_t *parent) {
    lv_obj_t *obj = calloc(1, sizeof(*obj)); obj->parent = parent;
    if (parent) { obj->next = parent->child; parent->child = obj; }
    ++live_objects; return obj;
}
static inline lv_obj_t *lv_label_create(lv_obj_t *parent) { return lv_obj_create(parent); }
static inline void lv_obj_delete(lv_obj_t *obj) {
    while (obj->child) lv_obj_delete(obj->child);
    if (obj->parent) {
        lv_obj_t **entry = &obj->parent->child;
        while (*entry != obj) entry = &(*entry)->next;
        *entry = obj->next;
    }
    --live_objects; free(obj);
}
static inline lv_timer_t *lv_timer_create(void (*cb)(lv_timer_t *), unsigned period, void *data) {
    (void)period; (void)data; lv_timer_t *t = malloc(sizeof(*t)); t->callback = cb; return t;
}
static inline void lv_timer_delete(lv_timer_t *timer) { free(timer); }
#define lv_timer_set_repeat_count(...) ((void)0)
#define lv_obj_set_size(...) ((void)0)
#define lv_obj_set_style_bg_opa(...) ((void)0)
#define lv_obj_remove_flag(...) ((void)0)
#define lv_label_set_text(...) ((void)0)
#define lv_obj_center(obj) ((void)(obj))
#define LV_OBJ_FLAG_SCROLLABLE 1
#define LV_OPA_50 128
#define LV_PCT(value) (value)
""",
    }
    for name, content in headers.items():
        path = work / name
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_text(content)
    for module, filenames in {"events": ("app_event.c", "app_event.h"), "app_manager": ("app_manager.c", "app_manager.h")}.items():
        for filename in filenames:
            shutil.copyfile(ROOT / "system" / module / filename, work / filename)
    (work / "events_test.c").write_text(r"""
#include <assert.h>
#include <stdio.h>
#include "app_event.c"
static int calls[APP_EVENT_COUNT], old_calls, new_calls, last_minute;
static void added(app_event_t event, const void *data) { (void)event; (void)data; ++new_calls; }
static void removed(app_event_t event, const void *data) { (void)event; (void)data; ++old_calls; }
static void listener(app_event_t event, const void *data) {
    ++calls[event];
    if (event == APP_EVENT_CLOCK_TICK) last_minute = ((const app_event_clock_tick_t *)data)->minute;
    if (event == APP_EVENT_WEATHER_UPDATED) { app_event_unregister(removed); assert(app_event_register(added)); }
}
int main(void) {
    assert(!app_event_fire(APP_EVENT_WIFI_CONNECTED, NULL));
    mock_queue_fail = true; assert(!app_event_init()); mock_queue_fail = false;
    assert(app_event_init());
    assert(app_event_register(listener)); assert(app_event_register(removed));
    assert(app_event_fire(APP_EVENT_WEATHER_UPDATED, NULL)); app_event_process();
    assert(old_calls == 0 && new_calls == 0); // dispatch snapshot excludes a newly added listener
    for (int i = 0; i < 1000; ++i) {
        app_event_clock_tick_t tick = { .minute = i };
        assert(app_event_fire(APP_EVENT_CLOCK_TICK, &tick));
    }
    assert(app_event_fire(APP_EVENT_WIFI_DISCONNECTED, NULL));
    assert(app_event_fire(APP_EVENT_WIFI_CONNECTED, NULL));
    app_event_process();
    assert(calls[APP_EVENT_CLOCK_TICK] == 1 && last_minute == 999);
    assert(calls[APP_EVENT_WIFI_CONNECTED] == 1 && calls[APP_EVENT_WIFI_DISCONNECTED] == 0);
    for (int i = 0; i < KEY_QUEUE_SIZE + 4; ++i)
        assert(app_event_fire(APP_EVENT_KEY_VOL_UP, NULL) == (i < KEY_QUEUE_SIZE));
    // Even with a full key FIFO, completion/state notifications are retained.
    assert(app_event_fire(APP_EVENT_DOWNLOAD_COMPLETED, NULL));
    app_event_process();
    assert(calls[APP_EVENT_KEY_VOL_UP] == KEY_QUEUE_SIZE);
    assert(calls[APP_EVENT_DOWNLOAD_COMPLETED] == 1 && app_event_dropped_keys() == 4);
    assert(!app_event_fire(APP_EVENT_COUNT, NULL));
    int unsupported = 0; assert(!app_event_fire(APP_EVENT_RADIO_UPDATED, &unsupported));
    free(s_app_event_ctx.keys->data); free(s_app_event_ctx.keys);
    puts("Owner events passed: init failure, mutation-safe listeners, coalescing, key overflow, completion retention");
    return 0;
}
""")
    (work / "manager_test.c").write_text(r"""
#include <assert.h>
#include <stdio.h>
#include "app_manager.c"
static int starts, stops, closed;
static bool start_ok = true, consume_back;
static bool start(lv_obj_t *root, lv_group_t *group) { (void)root; (void)group; ++starts; return start_ok; }
static bool stop(void) { return ++stops >= 3; }
static bool back(void) { return consume_back; }
static void close_done(void) { ++closed; }
static void run_start(void) {
    lv_timer_t *timer = s_app_manager_ctx.async_app_start_timer; assert(timer);
    timer->callback(timer); lv_timer_delete(timer); // emulate the one-shot LVGL timer
}
static void run_close(void) {
    lv_timer_t *timer = s_app_manager_ctx.async_app_close_timer; assert(timer); timer->callback(timer);
}
int main(void) {
    application_t app = { .name = "test", .start_func = start, .stop_func = stop, .back_func = back };
    app_manager_init(); app_manager_add_application(&app);
    assert(app_manager_show(close_done, NULL, NULL, "test") == 0); run_start();
    assert(starts == 1 && app.current_state == APP_STATE_UI_VISIBLE);
    consume_back = true; app_manager_exit_app(); run_close();
    assert(stops == 0 && app_manager_is_app_running());
    app_manager_delete(); run_close();
    assert(app.current_state == APP_STATE_STOPPING && stops == 1 && closed == 0);
    assert(app_manager_show(close_done, NULL, NULL, "test") < 0); // cannot overwrite a draining app
    run_close(); assert(stops == 2 && closed == 0 && live_objects > 0);
    run_close(); assert(!app_manager_is_app_running() && closed == 1 && live_objects == 0);
    assert(app.current_state == APP_STATE_STOPPED);
    // Failed startup follows the same safe shutdown protocol.
    start_ok = false; stops = 0;
    assert(app_manager_show(close_done, NULL, NULL, "test") == 0); run_start();
    run_close(); run_close(); assert(app_manager_is_app_running()); run_close();
    assert(closed == 2 && !app_manager_is_app_running() && live_objects == 0);
    // Closing before the scheduled start cancels that start.
    start_ok = true; stops = 0;
    assert(app_manager_show(close_done, NULL, NULL, "test") == 0);
    app_manager_delete(); assert(s_app_manager_ctx.async_app_start_timer == NULL);
    run_close(); run_close(); run_close();
    assert(starts == 2 && closed == 3 && live_objects == 0);
    puts("App lifecycle passed: back consumption, stop acknowledgment, startup rollback, pending-start cancellation");
    return 0;
}
""")
    for name in ("events", "manager"):
        executable = work / (name + (".exe" if os.name == "nt" else ""))
        subprocess.run([CC, "-std=c11", "-Wall", "-Wextra", "-Werror", "-Wno-unused-parameter",
                        "-I", str(work), str(work / f"{name}_test.c"), "-o", str(executable)], check=True)
        subprocess.run([str(executable)], check=True)
