/*
 * NomadCast — Key Input (espressif/button v4.x)
 */

#include <string.h>

#include "esp_log.h"
#include "esp_timer.h"
#include "iot_button.h"
#include "button_gpio.h"
#include "driver/gpio.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/queue.h"
#include "input.h"
#include "nomadcast.h"

static const char *TAG = "input";

#define LONG_PRESS_MS        800
/* Boot immunity window: during this time after boot, ignore the short-press
 * screen toggle to swallow the stray press from releasing the long power press. */
#define BOOT_SCREEN_TOGGLE_IMMUNITY_MS  10000
/* Throttle interval for continuous volume-key repeat: BUTTON_LONG_PRESS_HOLD
 * fires every 20ms, and passing it straight through would slam the volume to
 * max instantly; rate-limit to roughly one step per 200ms. */
#define VOL_HOLD_REPEAT_MS   200
static int64_t s_last_vol_us = 0;

typedef struct {
    SemaphoreHandle_t mutex;
    input_callback_t callback;
    void *user_data;
    input_callback_t subscribers[INPUT_MAX_CALLBACKS];
    void *subscriber_data[INPUT_MAX_CALLBACKS];
    int subscriber_count;
    QueueHandle_t events;
    uint32_t dropped_events;
} input_ctx_t;

static input_ctx_t s_input_ctx;

/* Button handler: gpio passed via usr_data (called from button task) */
static void btn_handler(void *handle, void *gpio_ptr)
{
    int gpio = (int)(intptr_t)gpio_ptr;
    button_event_t evt = iot_button_get_event(handle);
    input_event_t event;
    bool is_vol = false;

    switch (gpio) {
    case NOMADCAST_PIN_KEY_VOL_DOWN:
        if (evt == BUTTON_SINGLE_CLICK)      event = INPUT_EVENT_PREV_TRACK;
        else if (evt == BUTTON_LONG_PRESS_START) { event = INPUT_EVENT_VOL_DOWN; is_vol = true; }
        else if (evt == BUTTON_LONG_PRESS_HOLD) {
            if (esp_timer_get_time() - s_last_vol_us < VOL_HOLD_REPEAT_MS * 1000) return;
            event = INPUT_EVENT_VOL_DOWN; is_vol = true;
        }
        else return;
        break;
    case NOMADCAST_PIN_KEY_VOL_UP:
        if (evt == BUTTON_SINGLE_CLICK)      event = INPUT_EVENT_NEXT_TRACK;
        else if (evt == BUTTON_LONG_PRESS_START) { event = INPUT_EVENT_VOL_UP; is_vol = true; }
        else if (evt == BUTTON_LONG_PRESS_HOLD) {
            if (esp_timer_get_time() - s_last_vol_us < VOL_HOLD_REPEAT_MS * 1000) return;
            event = INPUT_EVENT_VOL_UP; is_vol = true;
        }
        else return;
        break;
    case NOMADCAST_PIN_KEY_STOP:
        if (evt == BUTTON_SINGLE_CLICK)      event = INPUT_EVENT_PLAY_PAUSE;
        else return;
        break;
    case NOMADCAST_PIN_KEY_POWER:
        {
            /* Boot double-press / sticky-release protection: the residual high
             * level left by the long power press at boot is misread by iot_button
             * as a fresh long/short press. Wait for the first release after boot
             * before resuming normal key handling. */
            static bool s_waiting_for_first_release = true;
            uint32_t uptime_ms = (uint32_t)(esp_timer_get_time() / 1000);

            if (uptime_ms < BOOT_SCREEN_TOGGLE_IMMUNITY_MS) {
                if (s_waiting_for_first_release) {
                    /* Immunity window and not yet released: swallow every event until a release is seen */
                    if (evt == BUTTON_PRESS_UP || evt == BUTTON_LONG_PRESS_UP) {
                        s_waiting_for_first_release = false;
                    }
                    return;
                }
                /* Released, but short presses are still ignored within the immunity window (prevents the release from toggling the screen) */
                if (evt == BUTTON_SINGLE_CLICK) {
                    return;
                }
            } else {
                /* Immunity window expired, clear the lock */
                s_waiting_for_first_release = false;
            }

            /* Normal power-key handling */
            if (evt == BUTTON_LONG_PRESS_START) {
                event = INPUT_EVENT_POWER_OFF;
            } else if (evt == BUTTON_SINGLE_CLICK) {
                event = INPUT_EVENT_SCREEN_TOGGLE;
            } else {
                return;
            }
        }
        break;
    default: return;
    }

    if (is_vol) s_last_vol_us = esp_timer_get_time();

    if (xQueueSend(s_input_ctx.events, &event, 0) != pdTRUE) {
        __atomic_add_fetch(&s_input_ctx.dropped_events, 1, __ATOMIC_RELAXED);
    }
}

/* The main/LVGL task owns every subscriber callback. */
void input_discard_pending(void)
{
    input_event_t event;
    unsigned budget = 16;
    while (s_input_ctx.events && budget-- && xQueueReceive(s_input_ctx.events, &event, 0) == pdTRUE) {}
}

void input_process(void)
{
    input_event_t event;
    unsigned budget = 16;
    while (s_input_ctx.events && budget-- && xQueueReceive(s_input_ctx.events, &event, 0) == pdTRUE) {
    /* Snapshot subscriber list under lock, then dispatch outside lock
     * to avoid deadlock if a callback calls input_subscribe/unsubscribe. */
    input_callback_t cb_snap[INPUT_MAX_CALLBACKS];
    void            *data_snap[INPUT_MAX_CALLBACKS];
    int              count;

    xSemaphoreTake(s_input_ctx.mutex, portMAX_DELAY);
    count = s_input_ctx.subscriber_count;
    memcpy(cb_snap,   s_input_ctx.subscribers,      count * sizeof(input_callback_t));
    memcpy(data_snap, s_input_ctx.subscriber_data, count * sizeof(void *));
    xSemaphoreGive(s_input_ctx.mutex);

    /* Dispatch to legacy single callback (backward compat) */
    if (s_input_ctx.callback) s_input_ctx.callback(event, s_input_ctx.user_data);

    for (int i = 0; i < count; i++) {
        if (cb_snap[i]) cb_snap[i](event, data_snap[i]);
    }
    }
}

static void create_button(int gpio, uint16_t long_press_ms)
{
    button_config_t btn_cfg = { .long_press_time = long_press_ms };
    button_gpio_config_t gpio_cfg = {
        .gpio_num = gpio,
        .active_level = 1,
    };
    button_handle_t handle;
    esp_err_t err = iot_button_new_gpio_device(&btn_cfg, &gpio_cfg, &handle);
    if (err != ESP_OK) { ESP_LOGE(TAG, "GPIO%d fail", gpio); return; }
    iot_button_register_cb(handle, BUTTON_SINGLE_CLICK,     NULL, btn_handler, (void *)(intptr_t)gpio);
    iot_button_register_cb(handle, BUTTON_LONG_PRESS_START, NULL, btn_handler, (void *)(intptr_t)gpio);
    iot_button_register_cb(handle, BUTTON_LONG_PRESS_HOLD,  NULL, btn_handler, (void *)(intptr_t)gpio);
    ESP_LOGI(TAG, "Btn GPIO%d", gpio);
}

void input_init(input_callback_t cb, void *user_data)
{
    if (s_input_ctx.events) return;
    s_input_ctx.mutex = xSemaphoreCreateMutex();
    s_input_ctx.events = xQueueCreate(16, sizeof(input_event_t));
    if (!s_input_ctx.mutex || !s_input_ctx.events) {
        if (s_input_ctx.mutex) vSemaphoreDelete(s_input_ctx.mutex);
        if (s_input_ctx.events) vQueueDelete(s_input_ctx.events);
        s_input_ctx.mutex = NULL;
        s_input_ctx.events = NULL;
        ESP_LOGE(TAG, "input queue/mutex allocation failed");
        return;
    }
    s_input_ctx.callback  = cb;
    s_input_ctx.user_data = user_data;
    s_input_ctx.subscriber_count = 0;
    create_button(NOMADCAST_PIN_KEY_VOL_DOWN, LONG_PRESS_MS);
    create_button(NOMADCAST_PIN_KEY_VOL_UP,   LONG_PRESS_MS);
    create_button(NOMADCAST_PIN_KEY_STOP,     LONG_PRESS_MS);
    create_button(NOMADCAST_PIN_KEY_POWER,    POWER_OFF_LONG_PRESS_MS);
    ESP_LOGI(TAG, "All keys ready");
}

void input_subscribe(input_callback_t cb, void *user_data)
{
    if (!cb || !s_input_ctx.mutex) return;
    xSemaphoreTake(s_input_ctx.mutex, portMAX_DELAY);
    if (s_input_ctx.subscriber_count >= INPUT_MAX_CALLBACKS) { xSemaphoreGive(s_input_ctx.mutex); return; }
    /* Avoid duplicate */
    for (int i = 0; i < s_input_ctx.subscriber_count; i++) {
        if (s_input_ctx.subscribers[i] == cb) { xSemaphoreGive(s_input_ctx.mutex); return; }
    }
    s_input_ctx.subscribers[s_input_ctx.subscriber_count]      = cb;
    s_input_ctx.subscriber_data[s_input_ctx.subscriber_count] = user_data;
    s_input_ctx.subscriber_count++;
    xSemaphoreGive(s_input_ctx.mutex);
}

void input_unsubscribe(input_callback_t cb)
{
    if (!s_input_ctx.mutex) return;
    xSemaphoreTake(s_input_ctx.mutex, portMAX_DELAY);
    for (int i = 0; i < s_input_ctx.subscriber_count; i++) {
        if (s_input_ctx.subscribers[i] == cb) {
            /* Shift remaining entries down */
            for (int j = i; j < s_input_ctx.subscriber_count - 1; j++) {
                s_input_ctx.subscribers[j]      = s_input_ctx.subscribers[j + 1];
                s_input_ctx.subscriber_data[j] = s_input_ctx.subscriber_data[j + 1];
            }
            s_input_ctx.subscriber_count--;
            s_input_ctx.subscribers[s_input_ctx.subscriber_count]      = NULL;
            s_input_ctx.subscriber_data[s_input_ctx.subscriber_count] = NULL;
            break;
        }
    }
    xSemaphoreGive(s_input_ctx.mutex);
}
