"""Exercise production sampling and shutdown control with fake ADC/time/storage.

Run: python tests/battery_monitor/test_battery.py (requires gcc, no ESP hardware).
"""
from pathlib import Path
import shutil
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[2]
BATTERY = ROOT / "system/battery_monitor/battery.c"
MAIN = ROOT / "main/NomadCast.cpp"

with tempfile.TemporaryDirectory(prefix="nomadcast-battery-") as temp:
    work = Path(temp)
    headers = {
        "esp_err.h": "#pragma once\n#include <assert.h>\n#define ESP_OK 0\n#define ESP_ERR_NO_MEM 1\n#define ESP_ERROR_CHECK(x) assert((x) == ESP_OK)\n",
        "esp_log.h": "#pragma once\n#define ESP_LOGI(...) ((void)0)\n#define ESP_LOGW(...) ((void)0)\n#define ESP_LOGE(...) ((void)0)\n",
        "nomadcast.h": "#pragma once\n#define NOMADCAST_BAT_CHG_PIN 8\n#define NOMADCAST_BAT_ADC_UNIT 1\n#define NOMADCAST_BAT_ADC_CHANNEL 2\n#define NOMADCAST_BAT_DIVIDER 2\n",
        "driver/gpio.h": r"""
#pragma once
#include <stdint.h>
#define BIT64(n) (1ULL << (n))
#define GPIO_INTR_DISABLE 0
#define GPIO_MODE_INPUT 0
#define GPIO_PULLUP_ENABLE 1
#define GPIO_PULLDOWN_DISABLE 0
typedef struct { uint64_t pin_bit_mask; int intr_type, mode, pull_up_en, pull_down_en; } gpio_config_t;
int gpio_config(const gpio_config_t *cfg);
int gpio_get_level(int pin);
""",
        "esp_adc/adc_oneshot.h": r"""
#pragma once
typedef void *adc_oneshot_unit_handle_t;
typedef struct { int unit_id; } adc_oneshot_unit_init_cfg_t;
typedef struct { int atten, bitwidth; } adc_oneshot_chan_cfg_t;
#define ADC_ATTEN_DB_12 12
#define ADC_BITWIDTH_12 12
int adc_oneshot_new_unit(const adc_oneshot_unit_init_cfg_t *, void **);
int adc_oneshot_config_channel(void *, int, const adc_oneshot_chan_cfg_t *);
int adc_oneshot_read(void *, int, int *);
""",
        "esp_adc/adc_cali.h": "#pragma once\ntypedef void *adc_cali_handle_t;\nint adc_cali_raw_to_voltage(void *, int, int *);\n",
        "esp_adc/adc_cali_scheme.h": "#pragma once\ntypedef struct { int unit_id, atten, bitwidth; } adc_cali_curve_fitting_config_t;\nint adc_cali_create_scheme_curve_fitting(const adc_cali_curve_fitting_config_t *, void **);\n",
        "lvgl.h": r"""
#pragma once
#include <stddef.h>
#include <stdbool.h>
typedef struct lv_timer_t { void (*callback)(struct lv_timer_t *); unsigned period; bool paused; } lv_timer_t;
typedef struct { int unused; } lv_bottom_sheet_t;
lv_timer_t *lv_timer_create(void (*cb)(lv_timer_t *), unsigned period, void *);
void lv_timer_set_repeat_count(lv_timer_t *, int);
void lv_timer_pause(lv_timer_t *);
void lv_timer_resume(lv_timer_t *);
void lv_timer_reset(lv_timer_t *);
""",
        "freertos/FreeRTOS.h": r"""
#pragma once
#include <stdint.h>
#include <stdbool.h>
#define pdTRUE 1
#define pdFALSE 0
typedef int portMUX_TYPE;
#define portMUX_INITIALIZER_UNLOCKED 0
#define portENTER_CRITICAL(lock) ((void)(lock))
#define portEXIT_CRITICAL(lock) ((void)(lock))
""",
        "freertos/queue.h": r"""
#pragma once
#include "FreeRTOS.h"
#include <stdlib.h>
#include <string.h>
typedef struct { unsigned item, capacity, count, head, tail; unsigned char *data; } *QueueHandle_t;
static inline QueueHandle_t xQueueCreate(unsigned capacity, unsigned item) {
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
    }
    for name, content in headers.items():
        path = work / name
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_text(content, encoding="utf-8")

    source = '#include "' + BATTERY.as_posix() + '"\n'
    source += r"""
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include "lang_strings.h"
extern const char *const strings_zh_cn[], *const strings_en[];
static int input_mv = 1850, confirm_mv = -1, reads, failures, cal_failures;
static int gpio_level = 1, hardware_inits, timer_count;
static int events[APP_EVENT_COUNT];
static app_event_battery_t delivered[APP_EVENT_COUNT];
static lv_timer_t timers[4];
int gpio_config(const gpio_config_t *c) { assert(c->pin_bit_mask == BIT64(8)); return 0; }
int gpio_get_level(int pin) { assert(pin == 8); return gpio_level; }
int adc_oneshot_new_unit(const adc_oneshot_unit_init_cfg_t *c, void **out) {
    assert(c->unit_id == 1); *out = timers; ++hardware_inits; return 0;
}
int adc_oneshot_config_channel(void *a, int ch, const adc_oneshot_chan_cfg_t *c) {
    assert(a && ch == 2 && c->atten == 12 && c->bitwidth == 12); return 0;
}
int adc_cali_create_scheme_curve_fitting(const adc_cali_curve_fitting_config_t *c, void **out) {
    (void)c; *out = timers; return 0;
}
int adc_oneshot_read(void *a, int ch, int *raw) {
    (void)a; (void)ch;
    *raw = reads >= 16 && confirm_mv >= 0 ? confirm_mv : input_mv;
    return ++reads <= failures ? -1 : 0;
}
int adc_cali_raw_to_voltage(void *c, int raw, int *mv) {
    (void)c; *mv = raw; return reads <= cal_failures ? -1 : 0;
}
static void capture_event(app_event_t event, const void *data) {
    ++events[event];
    if (event == APP_EVENT_BATTERY_CHANGED || event == APP_EVENT_BATTERY_LOW ||
        event == APP_EVENT_BATTERY_CRITICAL) {
        assert(data); delivered[event] = *(const app_event_battery_t *)data;
    }
}
lv_timer_t *lv_timer_create(void (*cb)(lv_timer_t *), unsigned p, void *u) {
    (void)u; assert(timer_count < 4);
    lv_timer_t *timer = &timers[timer_count++]; timer->callback = cb; timer->period = p; return timer;
}
void lv_timer_set_repeat_count(lv_timer_t *t, int count) { assert(t && count == -1); }
void lv_timer_pause(lv_timer_t *t) { t->paused = true; }
void lv_timer_resume(lv_timer_t *t) { t->paused = false; }
void lv_timer_reset(lv_timer_t *t) { assert(t); }
static void voltage(int mv) { input_mv = mv / 2; confirm_mv = -1; reads = failures = cal_failures = 0; }

/* Side effects used by the production protection event handler and timer. */
static int64_t now;
static bool app_running, handles_idle = true, usb_enabled, usb_busy;
static int warnings, critical_notices, stop_requests, stops, flushes, sleeps, blocked;
static int64_t esp_timer_get_time(void) { return now; }
static void sleep_monitor_wake(void) {}
static void ota_cancel(void) {}
static void display_controller_wake(void) {}
static void sleep_monitor_set_auto_power_off_timeout(int m) { assert(m == 0); }
static void sleep_monitor_set_timeout(int m) { assert(m == 0); }
static void battery_notice_show(bool critical) { if (critical) ++critical_notices; else ++warnings; }
static void log_uploader_pause(bool p) { assert(p); }
static void app_manager_delete(void) { ++stop_requests; }
static bool app_manager_is_app_running(void) { return app_running; }
static void usb_storage_set_callbacks(void *a, void *b) { assert(!a && !b); }
static bool usb_storage_enabled(void) { return usb_enabled; }
static bool usb_storage_busy(void) { return usb_busy; }
static void usb_storage_set_enabled(bool on) { assert(!on); usb_enabled = false; }
static void usb_storage_process(void) {}
static void audio_player_stop(void) { ++stops; }
static void log_system_shutdown(void) { assert(stops); ++flushes; }
static void lv_image_cache_drop(void *p) { assert(!p); }
static void lv_image_header_cache_drop(void *p) { assert(!p); }
static void sd_access_guard_block(bool b) { assert(flushes && b); ++blocked; }
static bool sd_access_guard_idle(void) { return handles_idle; }
static void display_controller_sleep(void) {}
static void enter_power_off_sleep(bool low) { assert(low && blocked); ++sleeps; }
"""
    # Compile the production context, event handler and timer. The real event bus
    # is linked separately, so payload copying/coalescing is exercised as well.
    main_text = MAIN.read_text(encoding="utf-8")
    start = main_text.index("typedef enum {\n    BATTERY_SHUTDOWN_IDLE,")
    end = main_text.index("static void enter_power_off_sleep(bool low_battery)", start)
    source += main_text[start:end]
    start = main_text.index("/* Paused during normal operation.")
    end = main_text.index("/* ---- Key event callback ---- */", start)
    source += main_text[start:end]
    source += r"""
int main(int argc, char **argv) {
    if (argc > 1) {
        bool critical = strcmp(argv[1], "critical") == 0;
        voltage(critical ? 3380 : 3540);
        assert(battery_probe());
        if (!critical) {
            battery_sample(); /* publishing before event-bus init fails */
            assert(s_battery_ctx.level == BATTERY_LEVEL_NORMAL);
        }
        assert(app_event_init()); assert(app_event_register(capture_event));
        battery_protection_init(); battery_init();
        assert(warnings == 0 && critical_notices == 0); /* no inline UI callback */
        app_event_process();
        if (critical) {
            assert(battery_shutdown_active() && critical_notices == 1 && warnings == 0);
            assert(events[APP_EVENT_BATTERY_CRITICAL] == 1 && !timers[0].paused);
        } else {
            assert(warnings == 1 && events[APP_EVENT_BATTERY_LOW] == 1 && timers[0].paused);
        }
        puts(critical ? "Initial critical sample publishes protection event: PASS"
                      : "Failed protection publish retries after event-bus initialization: PASS");
        return 0;
    }
    assert(battery_get_percent() == -1 && !battery_is_critical());
    voltage(3700); failures = 16;
    assert(!battery_probe() && battery_get_percent() == -1 && !battery_is_critical());
    voltage(3700); assert(battery_probe() && battery_get_percent() == 40);
    assert(hardware_inits == 1 && events[APP_EVENT_BATTERY_CHANGED] == 0); /* probe needs no UI/events */
    assert(app_event_init()); assert(app_event_register(capture_event));
    battery_protection_init(); assert(timer_count == 1 && timers[0].paused);
    battery_protection_init(); assert(timer_count == 1); /* idempotent */
    battery_init(); app_event_process();
    assert(timers[1].period == 10000 && events[APP_EVENT_BATTERY_CHANGED] == 1 && hardware_inits == 1);
    battery_init(); app_event_process(); assert(timer_count == 2);
    voltage(3550); battery_sample(); assert(battery_get_percent() == 15);
    app_event_process(); assert(warnings == 0 && !battery_shutdown_active());
    voltage(3540); battery_sample(); assert(battery_get_percent() == 14);
    assert(warnings == 0); /* sampling publishes, UI only runs on dispatch */
    app_event_process(); app_event_process(); assert(warnings == 1 && timers[0].paused);
    assert(delivered[APP_EVENT_BATTERY_LOW].percent == 14);
    voltage(3550); battery_sample(); app_event_process();
    voltage(3540); battery_sample(); app_event_process(); assert(warnings == 1);
    voltage(3580); battery_sample(); app_event_process();
    voltage(3540); battery_sample(); app_event_process(); assert(warnings == 2);
    voltage(3400); battery_sample(); assert(battery_get_percent() == 5 && !battery_is_critical());
    app_event_process(); assert(!battery_shutdown_active());
    voltage(3380); confirm_mv = 1750; assert(battery_probe()); /* transient sag */
    assert(battery_get_percent() == 10 && !battery_is_critical());
    voltage(3380); failures = 24; assert(!battery_probe()); /* too few valid samples */
    assert(battery_get_percent() == 10 && !battery_is_critical());
    voltage(3380); cal_failures = 16; assert(!battery_probe());
    voltage(3380); assert(battery_probe() && reads == 32 && battery_is_critical());
    app_event_process(); assert(!battery_shutdown_active()); /* early probe emits no event */
    voltage(3700); gpio_level = 0; battery_sample(); assert(battery_is_charging());
    voltage(3400); battery_sample(); app_event_process();
    int old_events = events[APP_EVENT_BATTERY_CHANGED];
    /* A full key queue must not drop the critical event. */
    for (int i = 0; i < 16; ++i) assert(app_event_fire(APP_EVENT_KEY_VOL_UP, NULL));
    assert(!app_event_fire(APP_EVENT_KEY_VOL_UP, NULL));
    voltage(3380); battery_sample(); /* 5% -> 4% stays in the same icon bucket */
    assert(events[APP_EVENT_BATTERY_CHANGED] == old_events && !battery_shutdown_active());
    assert(battery_is_critical() && battery_is_charging()); /* charging is no bypass */
    /* Recovery before dispatch may replace CHANGED, but not CRITICAL. */
    voltage(3700); battery_sample();
    app_running = true; now = 1000000; app_event_process();
    assert(battery_shutdown_active() && critical_notices == 1 && !stop_requests);
    assert(!timers[0].paused && delivered[APP_EVENT_BATTERY_CRITICAL].percent == 4);
    assert(delivered[APP_EVENT_BATTERY_CRITICAL].charging);
    now += 100000; timers[0].callback(&timers[0]);
    assert(stop_requests == 1 && !stops && !sleeps); /* wait for app workers */
    app_running = false; handles_idle = false; now += 500000;
    timers[0].callback(&timers[0]); assert(stops == 1 && flushes == 1 && blocked == 1 && !sleeps);
    now = s_battery_protection_ctx.started_us + 3000000;
    timers[0].callback(&timers[0]); assert(!sleeps); /* wait for open SD handles */
    handles_idle = true; timers[0].callback(&timers[0]); assert(sleeps == 1 && timers[0].paused);
    /* A blocked worker cannot prevent the mandatory shutdown indefinitely. */
    sleeps = 0; app_running = true; handles_idle = false;
    now = s_battery_protection_ctx.started_us + 12000000;
    timers[0].callback(&timers[0]); assert(sleeps == 1 && stop_requests == 1);
    app_event_battery_t duplicate = { .percent = 4 };
    assert(app_event_fire(APP_EVENT_BATTERY_CRITICAL, &duplicate)); app_event_process();
    assert(critical_notices == 1); /* repeated events never restart the deadline */
    for (int i = 0; i < STR_COUNT; ++i) assert(strings_zh_cn[i] && strings_en[i]);
    assert(strcmp(strings_zh_cn[STR_BATTERY_LOW], "电量低") == 0);
    assert(strstr(strings_zh_cn[STR_BATTERY_BOOT_BLOCKED], "请充电后开机"));
    assert(strstr(strings_en[STR_BATTERY_BOOT_BLOCKED], "charge before turning on"));
    assert(strcmp(strings_zh_cn[STR_DOWNLOAD_QUALITY], "下载音质") == 0);
    puts("Battery events, thresholds, queue retention, shutdown timer/order/deadline and translations: PASS");
}
"""
    test = work / "test.c"
    test.write_text(source, encoding="utf-8")
    executable = work / "test.exe"
    subprocess.run([
        shutil.which("gcc") or "gcc", "-std=c11", "-Wall", "-Wextra", "-Wno-unused-variable",
        "-I", str(work), "-I", str(ROOT / "system/events"), "-I", str(ROOT / "system/lang"), str(test),
        str(ROOT / "system/events/app_event.c"),
        str(ROOT / "system/lang/strings_en.c"), str(ROOT / "system/lang/strings_zh_cn.c"),
        "-o", str(executable),
    ], check=True)
    subprocess.run([str(executable)], check=True)
    subprocess.run([str(executable), "critical"], check=True)
    subprocess.run([str(executable), "publish-retry"], check=True)

    # Also exercise the real deep-sleep wake configuration, including a key
    # held through forced shutdown and the silent release/re-arm cycle.
    sleep_source = r"""
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#define ESP_LOGI(...) ((void)0)
#define BIT64(n) (1ULL << (n))
#define NOMADCAST_PIN_KEY_POWER 5
#define NOMADCAST_PIN_USB_WAKEUP 9
#define GPIO_MODE_INPUT 0
#define GPIO_PULLUP_DISABLE 0
#define GPIO_PULLDOWN_ENABLE 1
#define GPIO_INTR_DISABLE 0
#define ESP_SLEEP_WAKEUP_ALL 0
#define ESP_EXT1_WAKEUP_ANY_LOW 0
#define ESP_EXT1_WAKEUP_ANY_HIGH 1
typedef struct { uint64_t pin_bit_mask; int mode, pull_up_en, pull_down_en, intr_type; } gpio_config_t;
static bool s_low_battery_wait_release;
static int key_held, usb_plugged, alarms, sleep_calls, disabled_sources, wake_mode;
static uint64_t wake_mask;
static void esp_sleep_disable_wakeup_source(int s) { (void)s; ++disabled_sources; }
static void gpio_config(const gpio_config_t *cfg) { (void)cfg; }
static int gpio_get_level(int pin) { return pin == 5 ? key_held : usb_plugged; }
static void rtc_gpio_deinit(int pin) { (void)pin; }
static void rtc_gpio_pulldown_en(int pin) { (void)pin; }
static void rtc_gpio_pullup_dis(int pin) { (void)pin; }
static void esp_sleep_enable_ext1_wakeup(uint64_t mask, int mode) { wake_mask = mask; wake_mode = mode; }
static void alarm_service_prepare_sleep(void) { ++alarms; }
static void esp_deep_sleep_start(void) { ++sleep_calls; }
"""
    start = main_text.index("static void enter_power_off_sleep(bool low_battery)")
    end = main_text.index("/* ---- Long-press / idle shutdown ---- */", start)
    sleep_source += main_text[start:end]
    sleep_source += r"""
int main(void) {
    enter_power_off_sleep(true);
    assert(!s_low_battery_wait_release && wake_mask == (BIT64(5) | BIT64(9)));
    assert(wake_mode == ESP_EXT1_WAKEUP_ANY_HIGH && alarms == 0);
    usb_plugged = 1; enter_power_off_sleep(true);
    assert(wake_mask == BIT64(5) && wake_mode == ESP_EXT1_WAKEUP_ANY_HIGH);
    key_held = 1; enter_power_off_sleep(true);
    assert(s_low_battery_wait_release && wake_mask == BIT64(5));
    assert(wake_mode == ESP_EXT1_WAKEUP_ANY_LOW && alarms == 0);
    key_held = 0; enter_power_off_sleep(true); /* release wake silently re-arms */
    assert(!s_low_battery_wait_release && wake_mode == ESP_EXT1_WAKEUP_ANY_HIGH);
    enter_power_off_sleep(false); assert(alarms == 1);
    assert(sleep_calls == 5 && disabled_sources == 5);
    puts("Low-battery sleep, held-key release and USB/alarm wake protection: PASS");
}
"""
    test.write_text(sleep_source, encoding="utf-8")
    subprocess.run([
        shutil.which("gcc") or "gcc", "-std=c11", "-Wall", "-Wextra", "-Werror",
        str(test), "-o", str(executable),
    ], check=True)
    subprocess.run([str(executable)], check=True)
