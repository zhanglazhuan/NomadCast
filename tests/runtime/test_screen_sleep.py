"""Exercise real sleep/touch/display controllers with fake CST836U and LCD.
Run: python tests/runtime/test_screen_sleep.py (requires gcc; no ESP hardware).
"""
from pathlib import Path
import shutil
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[2]
with tempfile.TemporaryDirectory(prefix="nomadcast-screen-sleep-") as directory:
    work = Path(directory)
    headers = {
        "esp_err.h": "#pragma once\ntypedef int esp_err_t;\n#define ESP_OK 0\n#define ESP_FAIL -1\n#define ESP_ERR_INVALID_STATE -2\n#define ESP_ERR_INVALID_ARG -3\n#define ESP_ERR_NO_MEM -4\nstatic inline const char *esp_err_to_name(int e) { (void)e; return \"mock\"; }\n",
        "esp_log.h": "#pragma once\n#define ESP_LOGI(...) ((void)0)\n#define ESP_LOGW(...) ((void)0)\n",
        "esp_timer.h": "#pragma once\n#include <stdint.h>\nint64_t esp_timer_get_time(void);\n",
        "esp_sleep.h": "#pragma once\nvoid esp_deep_sleep_start(void);\n",
        "freertos/FreeRTOS.h": "#pragma once\n#define pdMS_TO_TICKS(ms) (ms)\n",
        "freertos/task.h": "#pragma once\n",
        "driver/i2c_master.h": "#pragma once\ntypedef void *i2c_master_bus_handle_t;\n",
        "driver/gpio.h": r"""
#pragma once
#include <stdint.h>
#include <stdbool.h>
#include "esp_err.h"
typedef int gpio_num_t;
#define GPIO_NUM_NC -1
#define GPIO_MODE_OUTPUT 1
#define BIT64(n) (1ULL << (n))
#define GPIO_IS_VALID_OUTPUT_GPIO(pin) ((pin) >= 0 && (pin) < 49)
typedef struct { uint64_t pin_bit_mask; int mode; } gpio_config_t;
esp_err_t gpio_config(const gpio_config_t *);
esp_err_t gpio_set_level(gpio_num_t, int);
""",
        "esp_lcd_types.h": "#pragma once\ntypedef void *esp_lcd_panel_handle_t;\n",
        "esp_lcd_panel_ops.h": "#pragma once\n#include <stdbool.h>\n#include \"esp_lcd_types.h\"\n#include \"esp_err.h\"\nesp_err_t esp_lcd_panel_init(void *);\nesp_err_t esp_lcd_panel_invert_color(void *, bool);\nesp_err_t esp_lcd_panel_disp_on_off(void *, bool);\n",
        "nomadcast.h": "#pragma once\n#define NOMADCAST_PIN_TP_RST 40\n#define NOMADCAST_PIN_TP_INT 21\n",
        "cst836u.h": r"""
#pragma once
#include "driver/i2c_master.h"
#include "driver/gpio.h"
#define CST836U_MAX_POINTS 2
typedef void *cst836u_handle_t;
typedef enum { CST836U_MODE_NORMAL, CST836U_MODE_DEEPSLEEP } cst836u_mode_t;
typedef struct { bool active; int x, y; } cst836u_point_t;
typedef struct { unsigned count; cst836u_point_t points[2]; } cst836u_touch_t;
typedef struct { int int_gpio, rst_gpio; } cst836u_config_t;
#define CST836U_CONFIG_DEFAULT() { .int_gpio = -1, .rst_gpio = -1 }
esp_err_t cst836u_init(void *, const cst836u_config_t *, void **);
esp_err_t cst836u_deinit(void *);
esp_err_t cst836u_read(void *, cst836u_touch_t *);
esp_err_t cst836u_set_mode(void *, cst836u_mode_t);
esp_err_t cst836u_wake(void *);
""",
        "lvgl.h": r"""
#pragma once
#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>
typedef struct { int x, y; } lv_point_t;
typedef enum { LV_INDEV_STATE_RELEASED, LV_INDEV_STATE_PRESSED } lv_indev_state_t;
typedef struct { lv_point_t point; lv_indev_state_t state; } lv_indev_data_t;
typedef struct { int unused; } lv_display_t;
typedef struct { int unused; } lv_obj_t;
typedef struct { int unused; } lv_event_t;
typedef struct lv_timer_t { void (*callback)(struct lv_timer_t *); int period; } lv_timer_t;
typedef struct lv_indev_t {
    bool enabled, waiting_release;
    void (*read_cb)(struct lv_indev_t *, lv_indev_data_t *);
    lv_timer_t read_timer;
} lv_indev_t;
#define LV_INDEV_TYPE_POINTER 0
#define LV_EVENT_PRESSED 0
lv_indev_t *lv_indev_create(void);
void lv_indev_enable(lv_indev_t *, bool);
void lv_indev_reset(lv_indev_t *, lv_obj_t *);
void lv_indev_wait_release(lv_indev_t *);
void lv_indev_set_type(lv_indev_t *, int);
void lv_indev_set_display(lv_indev_t *, lv_display_t *);
void lv_indev_set_read_cb(lv_indev_t *, void (*)(lv_indev_t *, lv_indev_data_t *));
void lv_indev_set_scroll_limit(lv_indev_t *, int);
lv_timer_t *lv_indev_get_read_timer(lv_indev_t *);
lv_display_t *lv_indev_get_display(lv_indev_t *);
int lv_display_get_horizontal_resolution(lv_display_t *);
int lv_display_get_vertical_resolution(lv_display_t *);
void lv_indev_add_event_cb(lv_indev_t *, void (*)(lv_event_t *), int, void *);
lv_timer_t *lv_timer_create(void (*)(lv_timer_t *), int, void *);
void lv_timer_set_period(lv_timer_t *, int);
void lv_timer_set_repeat_count(lv_timer_t *, int);
lv_obj_t *lv_screen_active(void);
lv_obj_t *lv_layer_top(void);
lv_obj_t *lv_layer_sys(void);
void lv_obj_invalidate(lv_obj_t *);
void lv_refr_now(lv_display_t *);
""",
    }
    for name, content in headers.items():
        path = work / name
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_text(content, encoding="utf-8")
    source = r"""
#include <assert.h>
#include <stdio.h>
#include <string.h>
"""
    for module, name, tag in (
        ("controller", "touch_controller", "touch_tag"),
        ("controller", "display_controller", "display_tag"),
        ("sleep_monitor", "sleep_monitor", "sleep_tag"),
    ):
        source += f'#define TAG {tag}\n#include "{(ROOT / "system" / module / (name + ".c")).as_posix()}"\n#undef TAG\n'
    source += r"""
static lv_indev_t indev;
static lv_display_t display;
static lv_obj_t screen;
static lv_timer_t idle_timer;
static bool backlight, lcd_on, lcd_valid = true, painted = true, chip_sleep;
static int sleep_error, wake_error, restore_error, reads, resets;
static int64_t now_us;
static char operations[1024];
static int op_count;
static void op(char c) { assert(op_count < 1023); operations[op_count++] = c; operations[op_count] = 0; }
static void clear_ops(void) { op_count = 0; operations[0] = 0; }
int64_t esp_timer_get_time(void) { return now_us; }
void esp_deep_sleep_start(void) { assert(!"screen sleep must not deep-sleep the MCU"); }
esp_err_t gpio_config(const gpio_config_t *c) { (void)c; return ESP_OK; }
esp_err_t gpio_set_level(gpio_num_t p, int value) {
    assert(p == 12); if (value) assert(lcd_on && lcd_valid && painted);
    backlight = value; op(value ? 'B' : 'b'); return ESP_OK;
}
esp_err_t esp_lcd_panel_init(void *p) {
    assert(p && !backlight); op('i'); if (restore_error) return restore_error;
    lcd_valid = true; return ESP_OK;
}
esp_err_t esp_lcd_panel_invert_color(void *p, bool invert) { assert(p && invert); op('v'); return ESP_OK; }
esp_err_t esp_lcd_panel_disp_on_off(void *p, bool on) {
    assert(p && !backlight); if (on) assert(lcd_valid && painted);
    lcd_on = on; op(on ? 'o' : 'd'); return ESP_OK;
}
esp_err_t cst836u_init(void *b, const cst836u_config_t *c, void **out) {
    assert(b && c->rst_gpio == 40 && c->int_gpio == 21); *out = &indev; return ESP_OK;
}
esp_err_t cst836u_deinit(void *h) { assert(h); return ESP_OK; }
esp_err_t cst836u_read(void *h, cst836u_touch_t *r) {
    assert(h && !chip_sleep); ++reads;
    *r = (cst836u_touch_t){ .count = 1, .points = {{ .active = true, .x = 30, .y = 40 }} };
    return ESP_OK;
}
esp_err_t cst836u_set_mode(void *h, cst836u_mode_t mode) {
    assert(h && mode == CST836U_MODE_DEEPSLEEP && !backlight && !indev.enabled);
    op('s'); if (sleep_error) return sleep_error; chip_sleep = true; return ESP_OK;
}
esp_err_t cst836u_wake(void *h) {
    assert(h && !backlight && !indev.enabled); op('r'); ++resets;
    lcd_valid = painted = false;
    if (wake_error) return wake_error;
    chip_sleep = false; return ESP_OK;
}
lv_indev_t *lv_indev_create(void) { indev.enabled = true; return &indev; }
void lv_indev_enable(lv_indev_t *i, bool enable) { i->enabled = enable; }
void lv_indev_reset(lv_indev_t *i, lv_obj_t *o) { assert(i && !o); }
void lv_indev_wait_release(lv_indev_t *i) { i->waiting_release = true; }
void lv_indev_set_type(lv_indev_t *i, int t) { (void)i; (void)t; }
void lv_indev_set_display(lv_indev_t *i, lv_display_t *d) { assert(i && d); }
void lv_indev_set_read_cb(lv_indev_t *i, void (*cb)(lv_indev_t *, lv_indev_data_t *)) { i->read_cb = cb; }
void lv_indev_set_scroll_limit(lv_indev_t *i, int n) { (void)i; (void)n; }
lv_timer_t *lv_indev_get_read_timer(lv_indev_t *i) { return &i->read_timer; }
lv_display_t *lv_indev_get_display(lv_indev_t *i) { assert(i); return &display; }
int lv_display_get_horizontal_resolution(lv_display_t *d) { (void)d; return 240; }
int lv_display_get_vertical_resolution(lv_display_t *d) { (void)d; return 320; }
void lv_indev_add_event_cb(lv_indev_t *i, void (*cb)(lv_event_t *), int e, void *u) { (void)i; (void)cb; (void)e; (void)u; }
lv_timer_t *lv_timer_create(void (*cb)(lv_timer_t *), int p, void *u) { (void)u; idle_timer.callback = cb; idle_timer.period = p; return &idle_timer; }
void lv_timer_set_period(lv_timer_t *t, int p) { t->period = p; }
void lv_timer_set_repeat_count(lv_timer_t *t, int n) { assert(t && n == -1); }
lv_obj_t *lv_screen_active(void) { return &screen; }
lv_obj_t *lv_layer_top(void) { return &screen; }
lv_obj_t *lv_layer_sys(void) { return &screen; }
void lv_obj_invalidate(lv_obj_t *o) { assert(o); }
void lv_refr_now(lv_display_t *d) { assert(!d && !backlight && lcd_valid); painted = true; op('f'); }
void input_subscribe(input_callback_t cb, void *u) { assert(cb && !u); }

int main(void) {
    void *panel = &display;
    assert(display_controller_init(panel, 12) == ESP_OK);
    assert(display_controller_wake() == ESP_OK);
    lv_indev_t *touch;
    assert(touch_controller_init(&display, &display, &touch) == ESP_OK);
    sleep_monitor_init(panel, touch, 1);
    lv_indev_data_t data;
    read_touch(touch, &data); assert(data.state == LV_INDEV_STATE_PRESSED && reads == 1);
    clear_ops();
    on_button_event(INPUT_EVENT_SCREEN_TOGGLE, NULL);
    assert(sleep_monitor_is_sleeping() && !backlight && !lcd_on && !touch->enabled && chip_sleep);
    assert(strcmp(operations, "bds") == 0);
    int old_reads = reads;
    for (int i = 0; i < 10; ++i) { read_touch(touch, &data); assert(data.state == LV_INDEV_STATE_RELEASED); }
    assert(reads == old_reads && sleep_monitor_is_sleeping()); /* no I2C/tap wake */
    on_button_event(INPUT_EVENT_VOL_UP, NULL); on_button_event(INPUT_EVENT_PLAY_PAUSE, NULL);
    assert(sleep_monitor_is_sleeping() && !backlight);
    on_button_event(INPUT_EVENT_SCREEN_TOGGLE, NULL);
    assert(!sleep_monitor_is_sleeping() && backlight && lcd_on && touch->enabled && !chip_sleep);
    assert(touch->waiting_release && strcmp(operations, "bdsrbivdfoB") == 0);
    assert(resets == 1); sleep_monitor_wake(); assert(resets == 1); /* idempotent */
    now_us = 60000000; idle_timer.callback(&idle_timer);
    assert(sleep_monitor_is_sleeping() && chip_sleep && !touch->enabled); /* automatic sleep */
    sleep_monitor_wake(); assert(backlight && touch->enabled);
    /* A failed deep-sleep command still blocks all dark-screen touch reads. */
    sleep_error = ESP_FAIL; on_button_event(INPUT_EVENT_SCREEN_TOGGLE, NULL);
    old_reads = reads; read_touch(touch, &data); assert(reads == old_reads && !touch->enabled);
    sleep_error = 0; on_button_event(INPUT_EVENT_SCREEN_TOGGLE, NULL); assert(backlight && touch->enabled);
    /* Shared-reset recovery failure leaves the screen off, and can be retried. */
    on_button_event(INPUT_EVENT_SCREEN_TOGGLE, NULL); restore_error = ESP_FAIL;
    on_button_event(INPUT_EVENT_SCREEN_TOGGLE, NULL);
    assert(sleep_monitor_is_sleeping() && !backlight && !touch->enabled);
    restore_error = 0; on_button_event(INPUT_EVENT_SCREEN_TOGGLE, NULL);
    assert(!sleep_monitor_is_sleeping() && backlight && touch->enabled);
    /* Touch wake failure does not prevent restoring the LCD for physical keys. */
    on_button_event(INPUT_EVENT_SCREEN_TOGGLE, NULL); wake_error = ESP_FAIL;
    on_button_event(INPUT_EVENT_SCREEN_TOGGLE, NULL); assert(backlight && !touch->enabled);
    wake_error = 0; on_button_event(INPUT_EVENT_SCREEN_TOGGLE, NULL);
    on_button_event(INPUT_EVENT_SCREEN_TOGGLE, NULL); assert(backlight && touch->enabled);
    /* Boards without an initialized touch device still support screen sleep. */
    sleep_monitor_init(panel, NULL, 1); int old_resets = resets;
    on_button_event(INPUT_EVENT_SCREEN_TOGGLE, NULL); assert(!backlight);
    on_button_event(INPUT_EVENT_SCREEN_TOGGLE, NULL); assert(backlight && resets == old_resets);
    puts("Screen/touch deep sleep passed: key-only input wake, no I2C while asleep, shared-reset redraw, failure recovery");
}
"""
    test = work / "test.c"
    test.write_text(source, encoding="utf-8")
    executable = work / "test.exe"
    subprocess.run([
        shutil.which("gcc") or "gcc", "-std=c11", "-Wall", "-Wextra", "-Werror",
        "-Wno-unused-variable", "-Wno-misleading-indentation", "-I", str(work),
        "-I", str(ROOT / "system/controller"), "-I", str(ROOT / "system/sleep_monitor"),
        "-I", str(ROOT / "system/input"), str(test), "-o", str(executable),
    ], check=True)
    subprocess.run([str(executable)], check=True)
