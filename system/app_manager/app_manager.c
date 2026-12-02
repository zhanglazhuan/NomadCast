/*
 * NomadCast — Application Manager Implementation
 *
 * Adapted from EPOS/Zephyr (epos_app_manager.c) to ESP-IDF + FreeRTOS.
 *
 * Changes from Zephyr original:
 *   - zephyr/kernel.h, zephyr/init.h    → freertos/FreeRTOS.h, freertos/task.h
 *   - zephyr/logging/log.h              → esp_log.h
 *   - LOG_MODULE_REGISTER / LOG_*       → static const char *TAG / ESP_LOG*
 *   - __ASSERT / __ASSERT_NO_MSG        → assert
 *   - SYS_INIT(..., POST_KERNEL, ...)   → explicit app_manager_init() call
 *   - All app-management logic unchanged
 */

#include <assert.h>
#include <string.h>
#include <stdint.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"
#include "esp_log.h"
#include "app_manager.h"

static const char *TAG = "app_mgr";

#define MAX_APPS        25
#define INVALID_APP_ID  0xFF

typedef struct {
    SemaphoreHandle_t mutex;
    application_t *apps[MAX_APPS];
    uint8_t num_apps, num_visible_apps, current_app;
    lv_obj_t *root_obj;
    lv_group_t *group_obj;
    on_app_manager_close_fn close_cb_func;
    lv_timer_t *async_app_start_timer, *async_app_close_timer;
    bool screen_is_on;
    bool force_close;
    lv_obj_t *close_overlay;
} app_manager_ctx_t;

static app_manager_ctx_t s_app_manager_ctx = {
    .current_app = INVALID_APP_ID,
    .screen_is_on = true,
};

static void async_app_start(lv_timer_t *timer);
static void async_app_close(lv_timer_t *timer);
static __attribute__((unused)) void transition_app_to_ui_hidden(application_t *app);
static __attribute__((unused)) void transition_app_to_ui_visible(application_t *app);


/* ========================================================================
 * Async start/close (LVGL timers, platform-agnostic)
 * ======================================================================== */

static void async_app_start(lv_timer_t *timer)
{
    xSemaphoreTake(s_app_manager_ctx.mutex, portMAX_DELAY);
    s_app_manager_ctx.async_app_start_timer = NULL;
    ESP_LOGI(TAG, "Start app id=%d", s_app_manager_ctx.current_app);

    application_t *app = s_app_manager_ctx.apps[s_app_manager_ctx.current_app];
    assert(s_app_manager_ctx.screen_is_on);
    app->current_state = APP_STATE_STARTING;

    /* Release lock before calling app code to avoid deadlock */
    xSemaphoreGive(s_app_manager_ctx.mutex);
    if (app->start_func(s_app_manager_ctx.root_obj, s_app_manager_ctx.group_obj)) {
        app->current_state = APP_STATE_UI_VISIBLE;
    } else {
        ESP_LOGE(TAG, "App '%s' failed to start; unwinding", app->name);
        app_manager_delete();
    }
}

static void async_app_close(lv_timer_t *timer)
{
    uint8_t id = s_app_manager_ctx.current_app;
    if (id >= s_app_manager_ctx.num_apps) {
        s_app_manager_ctx.async_app_close_timer = NULL;
        lv_timer_delete(timer);
        return;
    }
    application_t *app = s_app_manager_ctx.apps[id];
    if (app->current_state != APP_STATE_STOPPING) {
        if (!s_app_manager_ctx.force_close && app->back_func && app->back_func()) {
            s_app_manager_ctx.async_app_close_timer = NULL;
            lv_timer_delete(timer);
            return;
        }
        app->current_state = APP_STATE_STOPPING;
        /* Keep the owner loop alive while workers drain, block new page input. */
        s_app_manager_ctx.close_overlay = lv_obj_create(lv_layer_top());
        lv_obj_set_size(s_app_manager_ctx.close_overlay, LV_PCT(100), LV_PCT(100));
        lv_obj_set_style_bg_opa(s_app_manager_ctx.close_overlay, LV_OPA_50, 0);
        lv_obj_remove_flag(s_app_manager_ctx.close_overlay, LV_OBJ_FLAG_SCROLLABLE);
        lv_obj_t *label = lv_label_create(s_app_manager_ctx.close_overlay);
        lv_label_set_text(label, "Closing...");
        lv_obj_center(label);
    }
    if (app->stop_func && !app->stop_func()) return;

    app->current_state = APP_STATE_STOPPED;
    s_app_manager_ctx.current_app = INVALID_APP_ID;
    s_app_manager_ctx.force_close = false;
    s_app_manager_ctx.async_app_close_timer = NULL;
    if (s_app_manager_ctx.close_overlay) {
        lv_obj_delete(s_app_manager_ctx.close_overlay);
        s_app_manager_ctx.close_overlay = NULL;
    }
    lv_timer_delete(timer);
    if (s_app_manager_ctx.close_cb_func) s_app_manager_ctx.close_cb_func();
}

/* ========================================================================
 * UI visibility transitions
 * ======================================================================== */

static __attribute__((unused)) void transition_app_to_ui_hidden(application_t *app)
{
    if (app && app->current_state == APP_STATE_UI_VISIBLE) {
        app->current_state = APP_STATE_UI_HIDDEN;
        ESP_LOGD(TAG, "App '%s' UI now hidden", app->name);

        if (app->ui_unavailable_func) {
            app->ui_unavailable_func();
        }
    }
}

static __attribute__((unused)) void transition_app_to_ui_visible(application_t *app)
{
    if (app && app->current_state == APP_STATE_UI_HIDDEN) {
        app->current_state = APP_STATE_UI_VISIBLE;
        ESP_LOGD(TAG, "App '%s' UI now visible", app->name);

        if (app->ui_available_func) {
            app->ui_available_func();
        }
    }
}

/* ========================================================================
 * Public API
 * ======================================================================== */

int app_manager_show(on_app_manager_close_fn close_cb, lv_obj_t *root,
                     lv_group_t *group, const char *app_name)
{
    xSemaphoreTake(s_app_manager_ctx.mutex, portMAX_DELAY);
    if (s_app_manager_ctx.current_app < s_app_manager_ctx.num_apps || s_app_manager_ctx.async_app_close_timer) {
        xSemaphoreGive(s_app_manager_ctx.mutex);
        return -1;
    }
    bool app_found = false;
    s_app_manager_ctx.close_cb_func = close_cb;
    s_app_manager_ctx.root_obj = root;
    s_app_manager_ctx.group_obj = group;

    if (app_name != NULL) {
        for (int i = 0; i < s_app_manager_ctx.num_apps; i++) {
            if (strcmp(s_app_manager_ctx.apps[i]->name, app_name) == 0) {
                s_app_manager_ctx.current_app = i;
                app_found = true;
                if (s_app_manager_ctx.async_app_start_timer == NULL) {
                    s_app_manager_ctx.async_app_start_timer = lv_timer_create(async_app_start, 1, NULL);
                    lv_timer_set_repeat_count(s_app_manager_ctx.async_app_start_timer, 1);
                }
                break;
            }
        }
    }
    xSemaphoreGive(s_app_manager_ctx.mutex);

    ESP_LOGI(TAG, "show: %s → %s", app_name ? app_name : "(null)", app_found ? "found" : "not found");
    return app_found ? 0 : -1;
}

void app_manager_delete(void)
{
    if (s_app_manager_ctx.current_app >= s_app_manager_ctx.num_apps) return;
    s_app_manager_ctx.force_close = true;
    if (s_app_manager_ctx.async_app_start_timer) {
        lv_timer_delete(s_app_manager_ctx.async_app_start_timer);
        s_app_manager_ctx.async_app_start_timer = NULL;
    }
    app_manager_exit_app();
}

void app_manager_add_application(application_t *app)
{
    xSemaphoreTake(s_app_manager_ctx.mutex, portMAX_DELAY);
    assert(s_app_manager_ctx.num_apps < MAX_APPS);

    app->current_state = APP_STATE_STOPPED;
    s_app_manager_ctx.apps[s_app_manager_ctx.num_apps] = app;
    s_app_manager_ctx.num_apps++;

    if (!app->hidden) {
        app->private_list_index = s_app_manager_ctx.num_visible_apps;
        s_app_manager_ctx.num_visible_apps++;
    }
    xSemaphoreGive(s_app_manager_ctx.mutex);
}

bool app_manager_factory_reset_all(void)
{
    bool ok = true;
    xSemaphoreTake(s_app_manager_ctx.mutex, portMAX_DELAY);
    uint8_t count = s_app_manager_ctx.num_apps;
    application_t *snapshot[MAX_APPS];
    memcpy(snapshot, s_app_manager_ctx.apps, sizeof(snapshot));
    xSemaphoreGive(s_app_manager_ctx.mutex);

    for (uint8_t i = 0; i < count; ++i) {
        if (!snapshot[i] || !snapshot[i]->factory_reset_func) continue;
        if (!snapshot[i]->factory_reset_func()) ok = false;
    }
    return ok;
}

void app_manager_exit_app(void)
{
    xSemaphoreTake(s_app_manager_ctx.mutex, portMAX_DELAY);
    if (s_app_manager_ctx.async_app_close_timer == NULL) {
        s_app_manager_ctx.async_app_close_timer = lv_timer_create(async_app_close, 20, NULL);
        lv_timer_set_repeat_count(s_app_manager_ctx.async_app_close_timer, -1);
    }
    xSemaphoreGive(s_app_manager_ctx.mutex);
}

void app_manager_app_close_request(application_t *app)
{
    (void)app;
    app_manager_exit_app();
}

int app_manager_get_num_apps(void)
{
    xSemaphoreTake(s_app_manager_ctx.mutex, portMAX_DELAY);
    int n = s_app_manager_ctx.num_apps;
    xSemaphoreGive(s_app_manager_ctx.mutex);
    return n;
}

application_t *app_manager_get_app(int index)
{
    xSemaphoreTake(s_app_manager_ctx.mutex, portMAX_DELAY);
    application_t *app = (index >= 0 && index < s_app_manager_ctx.num_apps) ? s_app_manager_ctx.apps[index] : NULL;
    xSemaphoreGive(s_app_manager_ctx.mutex);
    return app;
}

app_state_t app_manager_get_app_state(application_t *app)
{
    assert(app != NULL);
    xSemaphoreTake(s_app_manager_ctx.mutex, portMAX_DELAY);
    app_state_t s = app->current_state;
    xSemaphoreGive(s_app_manager_ctx.mutex);
    return s;
}

bool app_manager_is_app_running(void)
{
    xSemaphoreTake(s_app_manager_ctx.mutex, portMAX_DELAY);
    bool running = s_app_manager_ctx.current_app < s_app_manager_ctx.num_apps;
    xSemaphoreGive(s_app_manager_ctx.mutex);
    return running;
}

const char *app_manager_get_current_app_name(void)
{
    xSemaphoreTake(s_app_manager_ctx.mutex, portMAX_DELAY);
    const char *name = NULL;
    if (s_app_manager_ctx.current_app < s_app_manager_ctx.num_apps && s_app_manager_ctx.apps[s_app_manager_ctx.current_app] != NULL) {
        name = s_app_manager_ctx.apps[s_app_manager_ctx.current_app]->name;
    }
    xSemaphoreGive(s_app_manager_ctx.mutex);
    return name;
}

void app_manager_init(void)
{
    s_app_manager_ctx.mutex = xSemaphoreCreateMutex();
    memset(s_app_manager_ctx.apps, 0, sizeof(s_app_manager_ctx.apps));
    assert(s_app_manager_ctx.mutex);
    s_app_manager_ctx.num_apps = 0;
    s_app_manager_ctx.num_visible_apps = 0;
    s_app_manager_ctx.current_app = INVALID_APP_ID;
    s_app_manager_ctx.async_app_start_timer = NULL;
    s_app_manager_ctx.screen_is_on = true;

    ESP_LOGI(TAG, "Initialized (max %d s_app_manager_ctx.apps)", MAX_APPS);
}
