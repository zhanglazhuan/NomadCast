/** Owner-task dispatch with bounded key queue and coalesced state notifications. */
#include "app_event.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include <string.h>

#define MAX_LISTENERS 16
#define KEY_QUEUE_SIZE 16

_Static_assert(APP_EVENT_COUNT <= 32, "Event pending mask capacity exceeded");

static bool is_battery_event(app_event_t event)
{
    return event == APP_EVENT_BATTERY_CHANGED || event == APP_EVENT_BATTERY_LOW ||
           event == APP_EVENT_BATTERY_CRITICAL;
}

typedef struct {
    app_event_t event;
    union {
        app_event_clock_tick_t clock;
        app_event_battery_t battery;
    } payload;
    bool has_data;
} event_msg_t;

typedef struct {
    app_event_cb_t listeners[MAX_LISTENERS];
    int listener_count;
    QueueHandle_t keys;
    event_msg_t latest[APP_EVENT_COUNT];
    uint32_t pending;
    uint32_t dropped_keys;
} app_event_ctx_t;

static app_event_ctx_t s_app_event_ctx;
static portMUX_TYPE s_lock = portMUX_INITIALIZER_UNLOCKED;
static const char *TAG = "events";

bool app_event_init(void)
{
    /* Startup only, before producers are enabled. */
    if (!s_app_event_ctx.keys) s_app_event_ctx.keys = xQueueCreate(KEY_QUEUE_SIZE, sizeof(event_msg_t));
    return s_app_event_ctx.keys != NULL;
}

bool app_event_register(app_event_cb_t cb)
{
    if (!cb) return false;
    for (int i = 0; i < s_app_event_ctx.listener_count; ++i)
        if (s_app_event_ctx.listeners[i] == cb) return true;
    if (s_app_event_ctx.listener_count == MAX_LISTENERS) {
        ESP_LOGE(TAG, "listener capacity exhausted");
        return false;
    }
    s_app_event_ctx.listeners[s_app_event_ctx.listener_count++] = cb;
    return true;
}

void app_event_unregister(app_event_cb_t cb)
{
    for (int i = 0; i < s_app_event_ctx.listener_count; ++i) {
        if (s_app_event_ctx.listeners[i] == cb) {
            memmove(&s_app_event_ctx.listeners[i], &s_app_event_ctx.listeners[i + 1],
                    (--s_app_event_ctx.listener_count - i) * sizeof(cb));
            return;
        }
    }
}

bool app_event_fire(app_event_t event, const void *data)
{
    if (event < 0 || event >= APP_EVENT_COUNT || !s_app_event_ctx.keys) return false;
    event_msg_t msg = { .event = event, .has_data = data != NULL };
    if (data) {
        if (event == APP_EVENT_CLOCK_TICK) msg.payload.clock = *(const app_event_clock_tick_t *)data;
        else if (is_battery_event(event)) msg.payload.battery = *(const app_event_battery_t *)data;
        else return false;
    }
    if (event == APP_EVENT_KEY_PLAY_PAUSE || event == APP_EVENT_KEY_VOL_UP ||
        event == APP_EVENT_KEY_VOL_DOWN) {
        if (xQueueSend(s_app_event_ctx.keys, &msg, 0) == pdTRUE) return true;
        __atomic_add_fetch(&s_app_event_ctx.dropped_keys, 1, __ATOMIC_RELAXED);
        return false;
    }
    /* State notifications are idempotent: retain the latest value until read.
     * A burst cannot lose completion/refresh signals or replay stale WiFi state. */
    portENTER_CRITICAL(&s_lock);
    if (event == APP_EVENT_WIFI_CONNECTED) s_app_event_ctx.pending &= ~(1u << APP_EVENT_WIFI_DISCONNECTED);
    if (event == APP_EVENT_WIFI_DISCONNECTED) s_app_event_ctx.pending &= ~(1u << APP_EVENT_WIFI_CONNECTED);
    s_app_event_ctx.latest[event] = msg;
    s_app_event_ctx.pending |= 1u << event;
    portEXIT_CRITICAL(&s_lock);
    return true;
}

static void dispatch(const event_msg_t *msg)
{
    const void *data = NULL;
    if (msg->has_data && msg->event == APP_EVENT_CLOCK_TICK) data = &msg->payload.clock;
    if (msg->has_data && is_battery_event(msg->event)) data = &msg->payload.battery;
    /* Callbacks may register/unregister while rebuilding a page. */
    app_event_cb_t snapshot[MAX_LISTENERS];
    int count = s_app_event_ctx.listener_count;
    memcpy(snapshot, s_app_event_ctx.listeners, count * sizeof(snapshot[0]));
    for (int i = 0; i < count; ++i) {
        for (int j = 0; j < s_app_event_ctx.listener_count; ++j) {
            if (snapshot[i] == s_app_event_ctx.listeners[j]) { snapshot[i](msg->event, data); break; }
        }
    }
}

uint32_t app_event_dropped_keys(void)
{
    return __atomic_load_n(&s_app_event_ctx.dropped_keys, __ATOMIC_RELAXED);
}

void app_event_process(void)
{
    event_msg_t msg;
    for (int i = 0; i < APP_EVENT_COUNT; ++i) {
        portENTER_CRITICAL(&s_lock);
        bool pending = (s_app_event_ctx.pending & (1u << i)) != 0;
        if (pending) { msg = s_app_event_ctx.latest[i]; s_app_event_ctx.pending &= ~(1u << i); }
        portEXIT_CRITICAL(&s_lock);
        if (pending) dispatch(&msg);
    }
    unsigned budget = KEY_QUEUE_SIZE;
    while (s_app_event_ctx.keys && budget-- && xQueueReceive(s_app_event_ctx.keys, &msg, 0) == pdTRUE)
        dispatch(&msg);
}
