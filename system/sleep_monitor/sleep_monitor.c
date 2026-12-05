/*
 * NomadCast — Sleep / Idle Monitor
 */

#include "sleep_monitor.h"
#include "display_controller.h"
#include "touch_controller.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "esp_sleep.h"
#include "input.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

static const char *TAG = "sleep";

/* ── State ────────────────────────────────────────────────────────────────── */

typedef struct {
    lv_indev_t *touch_indev;
    lv_timer_t *idle_timer;
    int timeout_min;
    int power_off_min;
    bool is_sleeping;
    bool inhibited;
    uint64_t last_activity_ms;
    gpio_num_t power_pin;
    sleep_monitor_wake_cb_t wake_cb;
    sleep_monitor_pre_sleep_cb_t pre_sleep_cb;
    sleep_monitor_power_off_check_t power_off_check;
    sleep_monitor_power_off_action_t power_off_action;
} sleep_monitor_ctx_t;

static sleep_monitor_ctx_t s_sleep_monitor_ctx = {
    .power_pin = GPIO_NUM_NC,
};

/* ── Forward declarations ─────────────────────────────────────────────────── */

static void wake_from_sleep(void);
static void enter_sleep(void);

/* ── Activity tracking ────────────────────────────────────────────────────── */

static void on_touch_activity(lv_event_t *e)
{
    (void)e;
    sleep_monitor_notify_activity();
}

static void on_button_event(input_event_t event, void *user_data)
{
    (void)user_data;

    if (s_sleep_monitor_ctx.is_sleeping) {
        /* Only Power short-press wakes. Long-press (POWER_OFF) also wakes
         * so the user sees the shutdown happen. */
        if (event == INPUT_EVENT_SCREEN_TOGGLE || event == INPUT_EVENT_POWER_OFF) {
            wake_from_sleep();
        }
        return;
    }

    /* When awake: Power short-press → manual sleep; any button resets idle */
    if (event == INPUT_EVENT_SCREEN_TOGGLE) {
        enter_sleep();
        return;
    }
    sleep_monitor_notify_activity();
}

/* ── Sleep / Wake helpers ─────────────────────────────────────────────────── */

static void enter_sleep(void)
{
    if (s_sleep_monitor_ctx.inhibited) return;
    if (s_sleep_monitor_ctx.is_sleeping) return;

    /* Notify subsystems before blanking display */
    if (s_sleep_monitor_ctx.pre_sleep_cb) s_sleep_monitor_ctx.pre_sleep_cb();

    ESP_LOGI(TAG, "Entering screen-off sleep");

    /* 1. Blank the display */
    esp_err_t err = display_controller_sleep();
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "Display sleep failed: %s", esp_err_to_name(err));
        return;
    }

    /* 2. Disable touch */
    if (s_sleep_monitor_ctx.touch_indev) {
        lv_indev_enable(s_sleep_monitor_ctx.touch_indev, false);
        lv_indev_reset(s_sleep_monitor_ctx.touch_indev, NULL);
        err = touch_controller_sleep();
        if (err != ESP_OK)
            ESP_LOGW(TAG, "Touch deep sleep failed: %s; input remains disabled", esp_err_to_name(err));
    }

    s_sleep_monitor_ctx.is_sleeping = true;
}

static void idle_timer_cb(lv_timer_t *timer)
{
    (void)timer;
    if (s_sleep_monitor_ctx.inhibited) {
        sleep_monitor_notify_activity();
        return;
    }

    uint64_t now_ms = esp_timer_get_time() / 1000;
    uint64_t elapsed_ms = now_ms - s_sleep_monitor_ctx.last_activity_ms;

    /* Auto power-off — independent of the screen-off sleep state, so a device
     * that already slept at the sleep-timeout still shuts down at the power-off
     * deadline (unless downloads/playback are active). */
    if (s_sleep_monitor_ctx.power_off_min > 0 &&
        elapsed_ms >= (uint64_t)s_sleep_monitor_ctx.power_off_min * 60 * 1000 &&
        (!s_sleep_monitor_ctx.power_off_check || s_sleep_monitor_ctx.power_off_check())) {
        ESP_LOGI(TAG, "Auto power off after %d min idle", s_sleep_monitor_ctx.power_off_min);
        if (s_sleep_monitor_ctx.power_off_action) s_sleep_monitor_ctx.power_off_action();
        else esp_deep_sleep_start();   /* fallback */
        return;
    }

    /* Screen-off sleep — only when awake */
    if (s_sleep_monitor_ctx.is_sleeping) return;
    if (s_sleep_monitor_ctx.timeout_min <= 0) return;

    uint64_t timeout_ms = (uint64_t)s_sleep_monitor_ctx.timeout_min * 60 * 1000;
    if (elapsed_ms >= timeout_ms) {
        enter_sleep();
    }
}

/* ── Sleep / Wake ─────────────────────────────────────────────────────────── */

static void wake_from_sleep(void)
{
    if (!s_sleep_monitor_ctx.is_sleeping) return;
    esp_err_t touch_err = ESP_OK;
    if (s_sleep_monitor_ctx.touch_indev) {
        /* CST836U deep sleep requires RST. RST also resets the ST7789, so
         * restore and repaint the LCD while its backlight is still off. */
        touch_err = touch_controller_wake();
        if (touch_err != ESP_OK)
            ESP_LOGW(TAG, "Touch wake failed: %s; input remains disabled", esp_err_to_name(touch_err));
        esp_err_t restore_err = display_controller_restore_after_reset();
        if (restore_err != ESP_OK) {
            ESP_LOGW(TAG, "Display restore failed: %s", esp_err_to_name(restore_err));
            return; /* Keep the screen asleep; a later power press can retry. */
        }
        lv_obj_invalidate(lv_screen_active());
        lv_obj_invalidate(lv_layer_top());
        lv_obj_invalidate(lv_layer_sys());
        lv_refr_now(NULL);
    }
    esp_err_t err = display_controller_wake();
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "Display wake failed: %s", esp_err_to_name(err));
        return;
    }
    s_sleep_monitor_ctx.is_sleeping = false;
    ESP_LOGI(TAG, "Waking from sleep");

    if (s_sleep_monitor_ctx.touch_indev && touch_err == ESP_OK) {
        lv_indev_reset(s_sleep_monitor_ctx.touch_indev, NULL);
        lv_indev_wait_release(s_sleep_monitor_ctx.touch_indev);
        lv_indev_enable(s_sleep_monitor_ctx.touch_indev, true);
    }

    s_sleep_monitor_ctx.last_activity_ms = esp_timer_get_time() / 1000;
}

/* ── Public API ───────────────────────────────────────────────────────────── */

void sleep_monitor_init(esp_lcd_panel_handle_t panel,
                        lv_indev_t             *touch_indev,
                        int                     timeout_min)
{
    (void)panel; /* Display lifecycle belongs to display_controller. */
    s_sleep_monitor_ctx.touch_indev = touch_indev;
    s_sleep_monitor_ctx.timeout_min = timeout_min;
    s_sleep_monitor_ctx.is_sleeping = false;
    s_sleep_monitor_ctx.last_activity_ms = esp_timer_get_time() / 1000;

    /* Hook touch indev for activity detection */
    if (touch_indev) {
        lv_indev_add_event_cb(touch_indev, on_touch_activity,
                              LV_EVENT_PRESSED, NULL);
    }

    /* Subscribe to physical keys */
    input_subscribe(on_button_event, NULL);

    /* Start the 1-second polling timer */
    s_sleep_monitor_ctx.idle_timer = lv_timer_create(idle_timer_cb, 1000, NULL);
    lv_timer_set_repeat_count(s_sleep_monitor_ctx.idle_timer, -1); /* infinite */

    ESP_LOGI(TAG, "Initialized (timeout=%d min)", timeout_min);
}

void sleep_monitor_set_timeout(int timeout_min)
{
    s_sleep_monitor_ctx.timeout_min = timeout_min;
    s_sleep_monitor_ctx.last_activity_ms = esp_timer_get_time() / 1000;

    /* If we were asleep but timeout is now set, wake up */
    if (s_sleep_monitor_ctx.is_sleeping && timeout_min > 0) {
        wake_from_sleep();
    }

    ESP_LOGI(TAG, "Timeout set to %d min", timeout_min);
}

int sleep_monitor_get_timeout(void)
{
    return s_sleep_monitor_ctx.timeout_min;
}

void sleep_monitor_set_auto_power_off_timeout(int min)
{
    s_sleep_monitor_ctx.power_off_min = min;
    ESP_LOGI(TAG, "Auto power-off timeout set to %d min", min);
}

int sleep_monitor_get_auto_power_off_timeout(void)
{
    return s_sleep_monitor_ctx.power_off_min;
}

void sleep_monitor_set_power_off_check(sleep_monitor_power_off_check_t cb)
{
    s_sleep_monitor_ctx.power_off_check = cb;
}

void sleep_monitor_set_power_off_action(sleep_monitor_power_off_action_t cb)
{
    s_sleep_monitor_ctx.power_off_action = cb;
}

void sleep_monitor_notify_activity(void)
{
    s_sleep_monitor_ctx.last_activity_ms = esp_timer_get_time() / 1000;
}

void sleep_monitor_set_inhibited(bool inhibited)
{
    s_sleep_monitor_ctx.inhibited = inhibited;
    if (inhibited) sleep_monitor_notify_activity();
}

bool sleep_monitor_is_sleeping(void)
{
    return s_sleep_monitor_ctx.is_sleeping;
}

void sleep_monitor_wake(void)
{
    wake_from_sleep();
}

void sleep_monitor_set_power_pin(gpio_num_t pin)
{
    s_sleep_monitor_ctx.power_pin = pin;
    gpio_config_t cfg = {
        .pin_bit_mask = BIT64(pin),
        .mode = GPIO_MODE_OUTPUT,
    };
    gpio_config(&cfg);
    gpio_set_level(pin, 1);  /* default: power ON */
    ESP_LOGI(TAG, "Power pin GPIO%d configured", pin);
}

void sleep_monitor_set_backlight_pin(gpio_num_t pin)
{
    esp_err_t err = display_controller_set_backlight_pin(pin);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "Backlight configuration failed: %s", esp_err_to_name(err));
    }
}

void sleep_monitor_set_wake_callback(sleep_monitor_wake_cb_t cb)
{
    s_sleep_monitor_ctx.wake_cb = cb;
}

void sleep_monitor_set_pre_sleep_callback(sleep_monitor_pre_sleep_cb_t cb)
{
    s_sleep_monitor_ctx.pre_sleep_cb = cb;
}
