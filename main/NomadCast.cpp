/*
 * NomadCast — Main Entry Point
 *
 * ESP32-S3 PCB V1.2 (V2 profile). Display settings verified in t_display:
 *   1. Power ON → HW reset → Display (ST7789) → Touch (CST836U) → LVGL
 *   2. App manager + Settings app → Launcher home UI → Gesture hooks
 */

#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_log.h"
#include "esp_err.h"
#include "esp_lcd_panel_io.h"
#include "esp_lcd_panel_vendor.h"
#include "esp_lcd_panel_ops.h"
#include "nomadcast_display.h"
#include "driver/spi_master.h"
#include "driver/i2c_master.h"
#include "driver/gpio.h"
#include "esp_timer.h"
#include "esp_sleep.h"
#include "driver/rtc_io.h"
#include "lvgl.h"
#include "src/misc/cache/instance/lv_image_cache.h"
#include "src/misc/cache/instance/lv_image_header_cache.h"

extern "C" {
#include "app_manager.h"
#include "launcher.h"
#include "app.h"
#include "view.h"       /* SETTINGS_PAGE_* + PAGE_NAVIGATE_TO */
#include "lv_page.h"    /* Page, lv_page_create */
#include "lv_bottom_sheet.h"
#include "page_navigator.h"
#include "input.h"      /* input_init, input_event_t */
#include "app_event.h"  /* app_event_fire, APP_EVENT_KEY_PLAY_PAUSE */
#include "sleep_monitor.h"
#include "alarm_service.h"
#include "alarm_tone.h"
#include "flash_store.h"
#include "clock.h"
#include "lang.h"
#include "battery.h"
#include "audio_player.h"
#include "ota.h"
#include "touch_controller.h"
#include "display_controller.h"
#include "usb_storage.h"
#include "sd_access_guard.h"
#include "nomadcast.h"
#include "hal.h"
#include "wifi_cred.h"
#include "log_system.h"
#include "log_uploader.h"
#include "monitor.h"
#include "font_resource.h"
#include "media_db.h"
#include "lv_toast.h"

/* SD card */
#include "esp_vfs_fat.h"
#include "driver/sdmmc_host.h"
#include "sdmmc_cmd.h"
void settings_app_register(void);
	void podcast_app_register(void);
	void radio_app_register(void);
	void player_app_register(void);
	void alarm_app_register(void);
	void weather_app_register(void);
	void controller_process_rss(void);
	void controller_process_download(void);
    void podcast_controller_suspend_storage(void);
    void podcast_controller_restore_storage(void);
}

#include "esp_check.h"  /* ESP_RETURN_ON_ERROR */

static const char *TAG = "NomadCast";
static bool s_font_resource_compatible;
static bool s_ota_auto_check_pending;

/* CJK font with Montserrat fallback for LV_SYMBOL_* glyphs */
static lv_font_t s_font_harmony_with_fb;  /* mutable copy — allows fallback chaining */
/* g_cjk_font defined with C linkage (used by lv_page.c etc.) */
extern "C" { const lv_font_t *g_cjk_font = &s_font_harmony_with_fb; }

/* ---- Pin map (PCB V1.2 — from nomadcast.h) ---- */
#define PIN_EN_POWER    NOMADCAST_PIN_AP_POWER
#define PIN_BACKLIGHT   NOMADCAST_PIN_LCD_BL
#define PIN_I2C_SDA     NOMADCAST_PIN_I2C_SDA
#define PIN_I2C_SCL     NOMADCAST_PIN_I2C_SCL
#define PIN_TP_INT      NOMADCAST_PIN_TP_INT
#define PIN_TP_RST      NOMADCAST_PIN_TP_RST
#define PIN_SPI_MOSI    NOMADCAST_PIN_SPI_MOSI
#define PIN_SPI_MISO    NOMADCAST_PIN_SPI_MISO
#define PIN_SPI_SCK     NOMADCAST_PIN_SPI_SCK
#define PIN_LCD_CS      NOMADCAST_PIN_LCD_CS
#define PIN_LCD_DC      NOMADCAST_PIN_LCD_DC
#define LCD_W           240
#define LCD_H           320
#define SPI_HOST_ID     SPI2_HOST

/* ---- HW reset (shared GPIO40 for LCD + GT911) ---- */
static void hw_reset(void)
{
    gpio_config_t cfg = { .pin_bit_mask = BIT64(PIN_TP_RST), .mode = GPIO_MODE_OUTPUT, .pull_up_en = GPIO_PULLUP_DISABLE, .pull_down_en = GPIO_PULLDOWN_DISABLE, .intr_type = GPIO_INTR_DISABLE };
    ESP_ERROR_CHECK(gpio_config(&cfg));
    /* INT is input only; CST836U needs no address-selection sequence. */
    gpio_config_t in_cfg = { .pin_bit_mask = BIT64(PIN_TP_INT), .mode = GPIO_MODE_INPUT, .pull_up_en = GPIO_PULLUP_ENABLE, .pull_down_en = GPIO_PULLDOWN_DISABLE, .intr_type = GPIO_INTR_DISABLE };
    ESP_ERROR_CHECK(gpio_config(&in_cfg));
    ESP_ERROR_CHECK(gpio_set_level(PIN_TP_RST, 0));
    vTaskDelay(pdMS_TO_TICKS(100));
    ESP_ERROR_CHECK(gpio_set_level(PIN_TP_RST, 1));
    vTaskDelay(pdMS_TO_TICKS(50));
}

/* ---- LVGL display flush callback (async) ---- */
static void lvgl_flush_cb(lv_display_t *disp, const lv_area_t *area, uint8_t *px)
{
    esp_lcd_panel_handle_t panel = (esp_lcd_panel_handle_t)lv_display_get_user_data(disp);
    int w = area->x2 - area->x1 + 1, h = area->y2 - area->y1 + 1;

    /* Queue the DMA transfer and return immediately. The panel's SPI driver
     * calls lvgl_flush_ready_cb when the transfer completes, so the CPU renders
     * the next band while this one is still on the wire. The display renders
     * natively in RGB565 swapped byte order, so no per-pixel swap is needed. */
    esp_lcd_panel_draw_bitmap(panel, area->x1, area->y1, area->x1 + w, area->y1 + h, px);
}

/* Invoked by the ST7789 driver when a color transfer finishes (see
 * nomadcast_display_set_flush_done_cb). Signals LVGL the buffer is free. */
static void lvgl_flush_ready_cb(void *user_ctx)
{
    lv_display_flush_ready((lv_display_t *)user_ctx);
}
static void lvgl_tick_cb(void *arg) { lv_tick_inc(1); }

/* A held power key must not repeatedly wake a critically depleted device.
 * Sleep until release once, then silently re-arm the normal press/USB wake. */
static RTC_DATA_ATTR bool s_low_battery_wait_release;

typedef enum {
    BATTERY_SHUTDOWN_IDLE,
    BATTERY_SHUTDOWN_ANNOUNCING,
    BATTERY_SHUTDOWN_STOPPING,
    BATTERY_SHUTDOWN_DRAINING,
} battery_shutdown_state_t;

typedef struct {
    battery_shutdown_state_t state;
    int64_t started_us;
    lv_timer_t *timer;
    lv_bottom_sheet_t *sheet;
} battery_protection_ctx_t;

static battery_protection_ctx_t s_battery_protection_ctx;

static bool battery_shutdown_active(void)
{
    return s_battery_protection_ctx.state != BATTERY_SHUTDOWN_IDLE;
}

static void enter_power_off_sleep(bool low_battery)
{
    esp_sleep_disable_wakeup_source(ESP_SLEEP_WAKEUP_ALL);

    /* NOTE: don't cut PIN_EN_POWER (GPIO46) here — it may power the USB/UART
     * bridge and break download-mode auto-reset. Deep sleep already powers
     * down the peripherals, so cutting it separately is unnecessary. */
    // gpio_set_level(PIN_EN_POWER, 0);

    /* Power off immediately when the runtime long-press event fires — no wait
     * for release. If the key is still held (HIGH), the EXT1 wake fires right
     * away; app_main then applies the separate power-on hold threshold. */

    /* Configure GPIO9 (WAKEUP_MCU) as input + pulldown to read the current USB plug state */
    {
        rtc_gpio_deinit(NOMADCAST_PIN_USB_WAKEUP);
        gpio_config_t usb_cfg = {
            .pin_bit_mask = BIT64(NOMADCAST_PIN_USB_WAKEUP),
            .mode = GPIO_MODE_INPUT,
            .pull_up_en = GPIO_PULLUP_DISABLE,
            .pull_down_en = GPIO_PULLDOWN_ENABLE,
            .intr_type = GPIO_INTR_DISABLE,
        };
        gpio_config(&usb_cfg);
    }

    /* Wake sources: power key (GPIO5) + WAKEUP_MCU (GPIO9, only when USB is not
     * currently plugged in). If USB is already plugged (GPIO9 is high), do not
     * add GPIO9 as a wake source, or the device would wake immediately after
     * entering deep sleep. */
    rtc_gpio_deinit(NOMADCAST_PIN_KEY_POWER);
    gpio_config_t key_cfg = {};
    key_cfg.pin_bit_mask = BIT64(NOMADCAST_PIN_KEY_POWER);
    key_cfg.mode = GPIO_MODE_INPUT;
    key_cfg.pull_down_en = GPIO_PULLDOWN_ENABLE;
    gpio_config(&key_cfg);

    bool held = low_battery && gpio_get_level(NOMADCAST_PIN_KEY_POWER);
    s_low_battery_wait_release = held;
    uint64_t wake_mask = BIT64(NOMADCAST_PIN_KEY_POWER);
    if (!held && !gpio_get_level(NOMADCAST_PIN_USB_WAKEUP)) {
        wake_mask |= BIT64(NOMADCAST_PIN_USB_WAKEUP);
        rtc_gpio_pulldown_en(NOMADCAST_PIN_USB_WAKEUP);
        rtc_gpio_pullup_dis(NOMADCAST_PIN_USB_WAKEUP);
    }
    esp_sleep_enable_ext1_wakeup(wake_mask, held ? ESP_EXT1_WAKEUP_ANY_LOW
                                              : ESP_EXT1_WAKEUP_ANY_HIGH);

    /* Keep the power key pulled LOW in deep sleep (RTC pull survives sleep),
     * so it only wakes on a real press (HIGH), not a floating pin. Must be
     * configured AFTER the wake source above. */
    rtc_gpio_pulldown_en(NOMADCAST_PIN_KEY_POWER);
    rtc_gpio_pullup_dis(NOMADCAST_PIN_KEY_POWER);

    /* Arm an RTC timer so an upcoming alarm wakes the device out of deep sleep. */
    if (!low_battery) alarm_service_prepare_sleep();

    ESP_LOGI(TAG, "Entering deep sleep now...");
    esp_deep_sleep_start();
}

/* ---- Long-press / idle shutdown ---- */
static void power_off(void)
{
    if (battery_shutdown_active() || battery_is_critical() || ota_is_busy() || ota_boot_verifying()) return;
    ESP_LOGI(TAG, "Power off");
    audio_player_stop();  /* captures and persists local-file resume position */
    log_system_shutdown();
    display_controller_sleep();
    enter_power_off_sleep(false);
}

static void battery_sheet_deleted(lv_event_t *e)
{
    (void)e;
    s_battery_protection_ctx.sheet = NULL;
}

static void battery_sheet_acknowledge(lv_event_t *e)
{
    (void)e;
    if (s_battery_protection_ctx.sheet) lv_bottom_sheet_close(s_battery_protection_ctx.sheet);
}

static void battery_notice_show(bool critical)
{
    if (s_battery_protection_ctx.sheet) lv_obj_delete(s_battery_protection_ctx.sheet->overlay);
    /* The system layer stays above app closing overlays and survives navigation. */
    s_battery_protection_ctx.sheet = lv_bottom_sheet_create(lv_layer_sys());
    if (!s_battery_protection_ctx.sheet) return; /* protection still runs if allocation fails */
    lv_obj_add_event_cb(s_battery_protection_ctx.sheet->overlay, battery_sheet_deleted, LV_EVENT_DELETE, NULL);
    lv_bottom_sheet_set_dismissible(s_battery_protection_ctx.sheet, !critical);
    lv_obj_t *content = lv_bottom_sheet_get_content(s_battery_protection_ctx.sheet);
    lv_obj_set_style_text_font(content, g_cjk_font, 0);
    lv_obj_set_style_text_color(content, lv_color_black(), 0);
    lv_obj_set_flex_flow(content, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_row(content, 14, 0);
    if (!critical) {
        lv_obj_t *title = lv_label_create(content);
        lv_label_set_text(title, tr(STR_BATTERY_LOW));
    }
    lv_obj_t *message = lv_label_create(content);
    lv_obj_set_width(message, LV_PCT(100));
    lv_label_set_text(message, tr(critical ? STR_BATTERY_SHUTDOWN : STR_BATTERY_LOW_WARN));
    if (!critical) {
        lv_obj_t *button = lv_button_create(content);
        lv_obj_set_width(button, LV_PCT(100));
        lv_obj_t *label = lv_label_create(button);
        lv_label_set_text(label, tr(STR_CONFIRM));
        lv_obj_center(label);
        lv_obj_add_event_cb(button, battery_sheet_acknowledge, LV_EVENT_CLICKED, NULL);
    }
}

/* Paused during normal operation. A CRITICAL event activates this bounded
 * shutdown state machine on the LVGL owner task, without battery polling. */
static void battery_shutdown_timer_cb(lv_timer_t *timer)
{
    if (!battery_shutdown_active()) {
        lv_timer_pause(timer);
        return;
    }

    int64_t elapsed = esp_timer_get_time() - s_battery_protection_ctx.started_us;
    /* First tick is 100 ms after the event: render the notice before stop
     * callbacks perform synchronous SD writes. */
    if (s_battery_protection_ctx.state == BATTERY_SHUTDOWN_ANNOUNCING) {
        s_battery_protection_ctx.state = BATTERY_SHUTDOWN_STOPPING;
        log_uploader_pause(true);
        /* Cooperative app stop saves playback and cancels/joins its workers.
         * Download journals/partial files remain available for the next boot. */
        app_manager_delete();
        usb_storage_set_callbacks(NULL, NULL); /* no new workers on USB exit */
    }
    if (s_battery_protection_ctx.state == BATTERY_SHUTDOWN_STOPPING) {
        if (usb_storage_enabled() && !usb_storage_busy()) usb_storage_set_enabled(false);
        usb_storage_process();
        if ((!app_manager_is_app_running() && !usb_storage_enabled() && !usb_storage_busy()) ||
            elapsed >= 10000000) {
            audio_player_stop();
            log_system_shutdown();
            lv_image_cache_drop(NULL);
            lv_image_header_cache_drop(NULL);
            /* Existing SD handles may finish/close, but new work cannot start. */
            sd_access_guard_block(true);
            s_battery_protection_ctx.state = BATTERY_SHUTDOWN_DRAINING;
        }
    }
    /* Leave the notice visible for at least 3 seconds. Bound cleanup so a
     * broken network/storage worker cannot drain the battery indefinitely. */
    if ((s_battery_protection_ctx.state == BATTERY_SHUTDOWN_DRAINING &&
         !usb_storage_enabled() && !usb_storage_busy() &&
         sd_access_guard_idle() && elapsed >= 3000000) ||
        elapsed >= 12000000) {
        if (app_manager_is_app_running() || !sd_access_guard_idle())
            ESP_LOGW(TAG, "Low-battery shutdown cleanup deadline reached");
        lv_timer_pause(timer);
        display_controller_sleep();
        enter_power_off_sleep(true);
    }
}

static void on_battery_event(app_event_t event, const void *data)
{
    if (battery_shutdown_active() || !data) return;
    if (event == APP_EVENT_BATTERY_LOW) {
        sleep_monitor_wake();
        display_controller_wake();
        battery_notice_show(false);
    } else if (event == APP_EVENT_BATTERY_CRITICAL) {
        ota_cancel(); /* protect the running slot; let critical shutdown proceed */
        const app_event_battery_t *battery = (const app_event_battery_t *)data;
        s_battery_protection_ctx.state = BATTERY_SHUTDOWN_ANNOUNCING;
        s_battery_protection_ctx.started_us = esp_timer_get_time();
        sleep_monitor_wake();
        display_controller_wake();
        sleep_monitor_set_auto_power_off_timeout(0);
        sleep_monitor_set_timeout(0);
        battery_notice_show(true);
        lv_timer_reset(s_battery_protection_ctx.timer);
        lv_timer_resume(s_battery_protection_ctx.timer);
        ESP_LOGW(TAG, "Critical battery (%d%%): saving state before shutdown", battery->percent);
    }
}

static void battery_protection_init(void)
{
    if (s_battery_protection_ctx.timer) return;
    /* Reserve timer memory at initialization; no periodic work until CRITICAL. */
    s_battery_protection_ctx.timer = lv_timer_create(battery_shutdown_timer_cb, 100, NULL);
    ESP_ERROR_CHECK(s_battery_protection_ctx.timer ? ESP_OK : ESP_ERR_NO_MEM);
    lv_timer_pause(s_battery_protection_ctx.timer);
    ESP_ERROR_CHECK(app_event_register(on_battery_event) ? ESP_OK : ESP_ERR_NO_MEM);
}

/* ---- Key event callback ---- */
static void on_key_event(input_event_t event, void *data)
{
    if (ota_is_busy()) return; /* consume keys without replay after a failed OTA */
    switch (event) {
    case INPUT_EVENT_VOL_DOWN:
        ESP_LOGI(TAG, "KEY: Vol-");
        app_event_fire(APP_EVENT_KEY_VOL_DOWN, NULL);
        break;
    case INPUT_EVENT_VOL_UP:
        ESP_LOGI(TAG, "KEY: Vol+");
        app_event_fire(APP_EVENT_KEY_VOL_UP, NULL);
        break;
    case INPUT_EVENT_PLAY_PAUSE:
        ESP_LOGI(TAG, "KEY: Play/Pause");
        app_event_fire(APP_EVENT_KEY_PLAY_PAUSE, NULL);
        break;
    case INPUT_EVENT_PREV_TRACK:    ESP_LOGI(TAG, "KEY: Prev track");  app_event_fire(APP_EVENT_KEY_PREV_TRACK, NULL); break;
    case INPUT_EVENT_NEXT_TRACK:    ESP_LOGI(TAG, "KEY: Next track");  app_event_fire(APP_EVENT_KEY_NEXT_TRACK, NULL); break;
    case INPUT_EVENT_SCREEN_TOGGLE: ESP_LOGI(TAG, "KEY: Screen toggle"); break;
    case INPUT_EVENT_POWER_OFF:     power_off(); break;
    }
}

/* ======================================================================== */

/* ---- After wake from power-off: check whether the power key is held long enough to power on ---- */
static void check_power_on_hold(void)
{
    if (esp_sleep_get_wakeup_cause() != ESP_SLEEP_WAKEUP_EXT1) {
        return;   /* Not an EXT1 wake (e.g. reset / USB-OTG) — nothing to do */
    }

    /* WAKEUP_MCU (GPIO9) plug-in wake → boot directly (screen-on is handled by the normal startup flow); no long-press confirmation needed */
    if (esp_sleep_get_ext1_wakeup_status() & BIT64(NOMADCAST_PIN_USB_WAKEUP)) {
        ESP_LOGI(TAG, "Boot via USB plug-in");
        rtc_gpio_deinit(NOMADCAST_PIN_USB_WAKEUP);
        return;
    }

    /* Reconfigure GPIO5 as a normal input (restore from RTC mode after wake) */
    rtc_gpio_deinit(NOMADCAST_PIN_KEY_POWER);
    gpio_config_t key_cfg = {
        .pin_bit_mask = BIT64(NOMADCAST_PIN_KEY_POWER),
        .mode = GPIO_MODE_INPUT,
        .pull_up_en = GPIO_PULLUP_DISABLE,
        .pull_down_en = GPIO_PULLDOWN_ENABLE,
        .intr_type = GPIO_INTR_DISABLE,
    };
    gpio_config(&key_cfg);

    /* Poll for POWER_ON_LONG_PRESS_MS to see whether the user keeps holding */
    bool long_pressed = true;
    int check_ticks = POWER_ON_LONG_PRESS_MS / 10;
    while (check_ticks-- > 0) {
        if (!gpio_get_level(NOMADCAST_PIN_KEY_POWER)) {
            long_pressed = false;
            break;
        }
        vTaskDelay(pdMS_TO_TICKS(10));
    }

    /* Held shorter than the power-on threshold (accidental short press) → go back to deep sleep and stay off */
    if (!long_pressed) {
        ESP_LOGI(TAG, "Boot canceled: key not held %d ms, returning to sleep",
                 POWER_ON_LONG_PRESS_MS);
        esp_sleep_enable_ext1_wakeup(BIT64(NOMADCAST_PIN_KEY_POWER), ESP_EXT1_WAKEUP_ANY_HIGH);
        rtc_gpio_pulldown_en(NOMADCAST_PIN_KEY_POWER);
        rtc_gpio_pullup_dis(NOMADCAST_PIN_KEY_POWER);
        esp_deep_sleep_start();
    }

    ESP_LOGI(TAG, "Power-on long press confirmed (%d ms), booting immediately...",
             POWER_ON_LONG_PRESS_MS);
    /* No longer wait for release — the boot immunity window (see input.c) swallows the stray short press on release */
}

/* ---- Application startup orchestration ---- */

typedef struct {
    esp_lcd_panel_handle_t panel;
    lv_indev_t            *touch_indev;
    lv_obj_t              *boot_splash;
} app_context_t;

static void board_power_init(void)
{
    gpio_config_t pwr = {
        .pin_bit_mask = BIT64(PIN_EN_POWER),
        .mode = GPIO_MODE_OUTPUT,
        .pull_up_en = GPIO_PULLUP_DISABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_DISABLE,
    };
    gpio_config(&pwr);
    gpio_set_level(PIN_EN_POWER, 1);    /* board-wide peripheral power rail */
    nomadcast_display_power_on();
    hw_reset();
}

static void lvgl_display_init(esp_lcd_panel_handle_t panel)
{
    lv_init();
    esp_err_t font_err = font_resource_init();
    s_font_resource_compatible = font_err == ESP_OK;
    if (font_err != ESP_OK) {
        ESP_LOGW(TAG, "Font resource unavailable (%s); using built-in emergency font",
                 esp_err_to_name(font_err));
    }
    memcpy(&s_font_harmony_with_fb, font_resource_get(), sizeof(lv_font_t));
    s_font_harmony_with_fb.fallback = &lv_font_montserrat_14;

    lv_display_t *display = lv_display_create(LCD_W, LCD_H);
    lv_display_set_user_data(display, panel);
    lv_display_set_flush_cb(display, lvgl_flush_cb);
    /* Render directly in the byte order ST7789 expects (big-endian RGB565) so the
     * flush callback needs no per-pixel swap, and hand flush_ready to the panel's
     * async color-transfer-done callback. */
    lv_display_set_color_format(display, LV_COLOR_FORMAT_RGB565_SWAPPED);
    nomadcast_display_set_flush_done_cb(lvgl_flush_ready_cb, display);

    size_t buf_sz = LCD_W * 40 * sizeof(uint16_t); /* RGB565, not LVGL's RGB888 lv_color_t */
    lv_color_t *buf1 = (lv_color_t *)heap_caps_malloc(
        buf_sz, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    lv_color_t *buf2 = (lv_color_t *)heap_caps_malloc(
        buf_sz, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    ESP_ERROR_CHECK(buf1 && buf2 ? ESP_OK : ESP_ERR_NO_MEM);
    lv_display_set_buffers(display, buf1, buf2, buf_sz,
                           LV_DISPLAY_RENDER_MODE_PARTIAL);
    lv_theme_default_init(display,
                          lv_palette_main(LV_PALETTE_BLUE),
                          lv_palette_main(LV_PALETTE_RED),
                          LV_THEME_DEFAULT_DARK,
                          g_cjk_font);
}

static lv_obj_t *boot_splash_show(void)
{
    lv_obj_t *splash = lv_obj_create(NULL);
    lv_obj_set_style_bg_color(splash, lv_color_black(), 0);
    lv_obj_set_style_bg_opa(splash, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(splash, 0, 0);

    lv_obj_t *logo = lv_label_create(splash);
    lv_label_set_text(logo, "NomadCast");
    lv_obj_set_style_text_color(logo, lv_color_white(), 0);
    lv_obj_set_style_text_font(logo, &lv_font_montserrat_20, 0);
    lv_obj_align(logo, LV_ALIGN_CENTER, 0, -12);

    lv_obj_t *subtitle = lv_label_create(splash);
    lv_label_set_text(subtitle, "Starting...");
    lv_obj_set_style_text_color(subtitle, lv_color_hex(0x888888), 0);
    lv_obj_set_style_text_font(subtitle, &lv_font_montserrat_14, 0);
    lv_obj_align(subtitle, LV_ALIGN_CENTER, 0, 16);

    lv_scr_load(splash);
    lv_timer_handler();
    vTaskDelay(pdMS_TO_TICKS(50));
    ESP_ERROR_CHECK(display_controller_wake());
    ESP_LOGI(TAG, "Boot splash shown");
    return splash;
}

static lv_indev_t *app_touch_init(void)
{
    static i2c_master_bus_handle_t bus;
    i2c_master_bus_config_t config = {};
    config.i2c_port = I2C_NUM_0;
    config.sda_io_num = PIN_I2C_SDA;
    config.scl_io_num = PIN_I2C_SCL;
    config.clk_source = I2C_CLK_SRC_DEFAULT;
    config.glitch_ignore_cnt = 7;
    config.flags.enable_internal_pullup = true;
    esp_err_t err = i2c_new_master_bus(&config, &bus);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Shared I2C bus unavailable: %s", esp_err_to_name(err));
        return NULL;
    }
    lv_indev_t *touch_indev = NULL;
    err = touch_controller_init(bus, lv_display_get_default(), &touch_indev);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "CST836U unavailable: %s", esp_err_to_name(err));
    }
    /* ES8156 remains available even if touch initialization fails. */
    audio_player_codec_init(bus);
    return touch_indev;
}

static void lvgl_tick_start(void)
{
    esp_timer_create_args_t tick_args = {
        .callback = lvgl_tick_cb,
        .arg = NULL,
        .dispatch_method = ESP_TIMER_TASK,
        .name = "lv_tick",
        .skip_unhandled_events = false,
    };
    esp_timer_handle_t tick_handle;
    ESP_ERROR_CHECK(esp_timer_create(&tick_args, &tick_handle));
    ESP_ERROR_CHECK(esp_timer_start_periodic(tick_handle, 1000));
}

static void system_services_init(const app_context_t *app)
{
    lv_status_bar_init();
    input_init(on_key_event, NULL);

    /* Keep peripheral power on during screen-off so downloads can continue. */
    sleep_monitor_init(app->panel, app->touch_indev, 0);
    sleep_monitor_set_backlight_pin(PIN_BACKLIGHT);

    /* Settings consumers depend on flash_store being initialized first. */
    flash_store_init();
    lang_init();
    clock_init();
    alarm_service_init();
    battery_protection_init();
    battery_init();

    /* Auto power-off: default 15 min idle, persisted by Settings → General.
     * The action is the same deep-sleep shutdown as a long-press power key.
     * The safety gate (registered by the podcast controller) keeps it from
     * firing while playback or a download is active. */
    sleep_monitor_set_auto_power_off_timeout(flash_get_i32("settings", "auto_power_off", 15));
    sleep_monitor_set_power_off_action(power_off);
}

static bool wifi_ssid_is_visible(const char *ssid,
                                 const hal_wifi_ap_t *networks,
                                 int network_count)
{
    for (int i = 0; i < network_count; i++) {
        if (strcmp(networks[i].ssid, ssid) == 0) {
            return true;
        }
    }
    return false;
}

static bool wifi_connect_saved_credential(const wifi_cred_t *cred)
{
    ESP_LOGI(TAG, "Boot: trying '%s'…", cred->ssid);

    bool connected = false;
    const char *error = NULL;
    int reason = 0;

    /* Re-scan between transient failures so each retry has fresh AP data. */
    for (int attempt = 0; attempt < 3; attempt++) {
        hal_wifi_connect(cred->ssid, cred->password);
        hal_wifi_get_connect_result(&connected, &error);
        if (connected) break;

        reason = hal_wifi_get_disconnect_reason();
        if (reason == 15 || reason == 202) break; /* bad password */

        if (attempt < 2) {
            ESP_LOGW(TAG, "Boot: '%s' transient fail (reason %d), re-scanning…",
                     cred->ssid, reason);
            hal_wifi_ap_t *refreshed_networks = NULL;
            hal_wifi_scan(&refreshed_networks);
            if (refreshed_networks) free(refreshed_networks);
        }
    }

    if (connected) {
        ESP_LOGI(TAG, "Boot: connected to '%s'", cred->ssid);
        wifi_cred_save(cred->ssid, cred->password);
        return true;
    }

    bool bad_password = (reason == 15 || reason == 202);
    ESP_LOGW(TAG, "Boot: '%s' failed (reason %d, %s)%s",
             cred->ssid, reason, error ? error : "?",
             bad_password ? " — deleting" : " — keeping");
    if (bad_password) wifi_cred_delete(cred->ssid);
    return false;
}

static void wifi_auto_connect(void)
{
    if (!flash_get_bool("settings", "wifi", true)) {
        return;
    }

    ESP_LOGI(TAG, "Boot: enabling WiFi…");
    hal_wifi_init();

    hal_wifi_ap_t *networks = NULL;
    int network_count = hal_wifi_scan(&networks);

    /* Give the driver time to sync scan results into its connection cache. */
    vTaskDelay(pdMS_TO_TICKS(500));

    wifi_cred_t credentials[MAX_WIFI_CREDS];
    int credential_count = wifi_cred_load_all(credentials, MAX_WIFI_CREDS);
    for (int i = 0; i < credential_count; i++) {
        if (!wifi_ssid_is_visible(credentials[i].ssid, networks, network_count)) {
            continue;
        }
        if (wifi_connect_saved_credential(&credentials[i])) {
            break;
        }
    }

    if (networks) free(networks);
}

static void ota_services_init(void)
{
    /* Auto-update is opt-in.  The settings namespace is cleared by factory
     * reset, so the single persisted flag remains the source of truth. */
    bool auto_update = flash_get_bool("settings", "autoup", false);
    s_ota_auto_check_pending = auto_update && hal_wifi_is_connected();
}

static void launcher_start(app_context_t *app)
{
    app_manager_init();
    podcast_app_register();
    radio_app_register();
    player_app_register();
    weather_app_register();
    alarm_app_register();
    settings_app_register();

    if (app->boot_splash) {
        lv_obj_del(app->boot_splash);
        app->boot_splash = NULL;
    }
    launcher_home_ui();
    launcher_gesture_init(app->touch_indev);
    ESP_LOGI(TAG, "=== Ready ===");
}

static void lvgl_prepare_for_storage(void)
{
    /* Render once before SDMMC claims DMA resources. */
    lv_timer_handler();
    vTaskDelay(pdMS_TO_TICKS(50));
}

#define SD_MOUNT_POINT "/sdcard"

static void *sd_fs_open(lv_fs_drv_t *, const char *path, lv_fs_mode_t mode)
{
    char full_path[256];
    snprintf(full_path, sizeof(full_path), SD_MOUNT_POINT "/%s", path);
    return fopen(full_path, mode == LV_FS_MODE_WR ? "wb" : "rb");
}

static lv_fs_res_t sd_fs_close(lv_fs_drv_t *, void *file)
{
    return fclose((FILE *)file) == 0 ? LV_FS_RES_OK : LV_FS_RES_UNKNOWN;
}

static lv_fs_res_t sd_fs_read(lv_fs_drv_t *, void *file, void *buffer,
                              uint32_t bytes_to_read, uint32_t *bytes_read)
{
    *bytes_read = (uint32_t)fread(buffer, 1, bytes_to_read, (FILE *)file);
    return (*bytes_read > 0 || bytes_to_read == 0)
               ? LV_FS_RES_OK
               : LV_FS_RES_UNKNOWN;
}

static lv_fs_res_t sd_fs_seek(lv_fs_drv_t *, void *file, uint32_t position,
                              lv_fs_whence_t whence)
{
    int origin = (whence == LV_FS_SEEK_SET)
                     ? SEEK_SET
                     : (whence == LV_FS_SEEK_CUR) ? SEEK_CUR : SEEK_END;
    return fseek((FILE *)file, (long)position, origin) == 0
               ? LV_FS_RES_OK
               : LV_FS_RES_UNKNOWN;
}

static lv_fs_res_t sd_fs_tell(lv_fs_drv_t *, void *file, uint32_t *position)
{
    long current_position = ftell((FILE *)file);
    *position = (uint32_t)(current_position >= 0 ? current_position : 0);
    return current_position >= 0 ? LV_FS_RES_OK : LV_FS_RES_UNKNOWN;
}

static void lvgl_sd_filesystem_register(void)
{
    static lv_fs_drv_t fs_driver;
    lv_fs_drv_init(&fs_driver);
    fs_driver.letter = 'S';
    fs_driver.cache_size = 4096;
    fs_driver.open_cb  = sd_fs_open;
    fs_driver.close_cb = sd_fs_close;
    fs_driver.read_cb  = sd_fs_read;
    fs_driver.seek_cb  = sd_fs_seek;
    fs_driver.tell_cb  = sd_fs_tell;
    lv_fs_drv_register(&fs_driver);
    ESP_LOGI(TAG, "LVGL FS driver (S:) → " SD_MOUNT_POINT "/");
}

static void storage_init(void)
{
    esp_err_t result = usb_storage_mount();
    if (result != ESP_OK) {
        ESP_LOGW(TAG, "SD card not available (%s), downloads disabled",
                 esp_err_to_name(result));
        return;
    }

    ESP_LOGI(TAG, "SD card mounted at %s", SD_MOUNT_POINT);
    lvgl_sd_filesystem_register();
    log_system_init();
}

static void ota_runtime_render(void);

static void main_event_loop(void)
{
    while (1) {
        sleep_monitor_set_inhibited(ota_is_busy() || ota_boot_verifying());
        if (!battery_shutdown_active()) app_event_process();
        if (battery_shutdown_active()) {
            /* Keep cooperative teardown/rendering alive, without processing
             * keys, new playback, alarms or app/network events. */
            lv_timer_handler();
            vTaskDelay(pdMS_TO_TICKS(10));
            continue;
        }
        if (ota_is_busy()) input_discard_pending();
        else input_process();
        hal_wifi_process();
        settings_app_process();
        usb_storage_process();
        if (usb_storage_enabled() || usb_storage_busy()) sleep_monitor_notify_activity();
        controller_process_download();
        audio_player_process();
        if (!ota_is_busy()) alarm_service_process();

        uint32_t delay = lv_timer_handler();
        ota_runtime_render();
        ota_process(); /* heartbeat only after a complete owner-loop iteration */
        if (s_ota_auto_check_pending && !ota_boot_verifying() && !ota_is_busy()) {
            s_ota_auto_check_pending = false;
            char update_url[256];
            flash_get_str("settings", "upd_url", update_url, sizeof(update_url), "");
            ota_auto_update_check(update_url[0] ? update_url : OTA_DEFAULT_MANIFEST_URL);
        }
        /* Service non-LVGL events even when LVGL has no imminent timers. */
        if (delay > 10) delay = 10;
        TickType_t ticks = pdMS_TO_TICKS(delay);
        vTaskDelay(ticks > 0 ? ticks : 1);
    }
}

static void storage_prepare_usb(void)
{
    podcast_controller_suspend_storage();
    audio_player_stop();
    log_uploader_pause(true);
    log_system_shutdown();
    lv_image_cache_drop(NULL);
    lv_image_header_cache_drop(NULL);
}

static void storage_resume_local(void)
{
    lv_image_cache_drop(NULL);
    lv_image_header_cache_drop(NULL);
    log_system_init();
    log_uploader_pause(false);
    if (hal_wifi_is_connected()) log_uploader_on_wifi_connected();
    podcast_controller_restore_storage();
}

typedef struct {
    bool started, storage_blocked, db_suspended, logs_stopped;
    lv_obj_t *overlay, *bar;
} ota_runtime_ctx_t;
static ota_runtime_ctx_t s_ota_runtime_ctx;

/* Runs on the owner thread. Never free resources still owned by an app/worker.
 * The system-layer overlay prevents launching work during cooperative stop. */
static ota_prepare_result_t ota_runtime_prepare(void)
{
    if (battery_shutdown_active() || battery_is_critical() || battery_get_percent() < 30 ||
        usb_storage_enabled() || usb_storage_busy()) return OTA_PREPARE_REJECT;
    if (!s_ota_runtime_ctx.started) {
        s_ota_runtime_ctx.started = true;
        sleep_monitor_set_inhibited(true);
        sleep_monitor_wake();
        s_ota_runtime_ctx.overlay = lv_obj_create(lv_layer_sys());
        lv_obj_set_size(s_ota_runtime_ctx.overlay, LV_PCT(100), LV_PCT(100));
        lv_obj_set_style_bg_opa(s_ota_runtime_ctx.overlay, LV_OPA_COVER, 0);
        lv_obj_t *label = lv_label_create(s_ota_runtime_ctx.overlay);
        lv_obj_set_width(label, LV_PCT(100));
        lv_obj_set_style_text_font(label, g_cjk_font, 0);
        lv_label_set_recolor(label, true);
        lv_label_set_text(label, tr(STR_UPGRADING));
        s_ota_runtime_ctx.bar = lv_bar_create(s_ota_runtime_ctx.overlay);
        lv_obj_set_width(s_ota_runtime_ctx.bar, LV_PCT(100));
        lv_obj_align(s_ota_runtime_ctx.bar, LV_ALIGN_CENTER, 0, 25);
        alarm_service_dismiss();
        log_uploader_pause(true);
        podcast_controller_suspend_storage();
        app_manager_delete();
        audio_player_stop();
    }
    if (app_manager_is_app_running() || audio_player_is_active() || !alarm_tone_is_stopped())
        return OTA_PREPARE_WAIT;
    if (!s_ota_runtime_ctx.storage_blocked) {
        s_ota_runtime_ctx.db_suspended = true;
        if (!media_db_suspend()) return OTA_PREPARE_REJECT;
        log_system_shutdown();
        s_ota_runtime_ctx.logs_stopped = true;
        lv_image_cache_drop(NULL);
        lv_image_header_cache_drop(NULL);
        sd_access_guard_block(true);
        s_ota_runtime_ctx.storage_blocked = true;
    }
    return sd_access_guard_idle() ? OTA_PREPARE_READY : OTA_PREPARE_WAIT;
}

static void ota_runtime_release(void)
{
    if (s_ota_runtime_ctx.storage_blocked) sd_access_guard_block(false);
    if (s_ota_runtime_ctx.db_suspended) media_db_resume();
    if (s_ota_runtime_ctx.logs_stopped && !battery_shutdown_active()) log_system_init();
    if (s_ota_runtime_ctx.started && !battery_shutdown_active()) {
        log_uploader_pause(false);
        podcast_controller_restore_storage();
    }
    if (s_ota_runtime_ctx.overlay) lv_obj_delete(s_ota_runtime_ctx.overlay);
    memset(&s_ota_runtime_ctx, 0, sizeof(s_ota_runtime_ctx));
    sleep_monitor_set_inhibited(ota_boot_verifying());
    lv_toast_show(tr(STR_UPDATE_FAILED), 3000);
}

static void ota_runtime_render(void)
{
    if (s_ota_runtime_ctx.bar && ota_get_progress() >= 0)
        lv_bar_set_value(s_ota_runtime_ctx.bar, ota_get_progress(), LV_ANIM_OFF);
    if (ota_is_busy() && battery_is_critical()) ota_cancel();
}

extern "C" void app_main(void)
{
    ESP_LOGI(TAG, "=== NomadCast Starting ===");

    app_context_t app = {};

    if (s_low_battery_wait_release && esp_sleep_get_wakeup_cause() == ESP_SLEEP_WAKEUP_EXT1) {
        s_low_battery_wait_release = false;
        enter_power_off_sleep(true);
    }
    ESP_ERROR_CHECK(app_event_init() ? ESP_OK : ESP_ERR_NO_MEM);
    battery_probe();
    bool boot_blocked = battery_is_critical();
    if (!boot_blocked) check_power_on_hold();
    flash_store_init();
    ota_init(); /* supervise display/touch and application startup too */
    board_power_init();
    ESP_ERROR_CHECK(usb_storage_init());
    app.panel = nomadcast_display_init(LCD_W * 40 * 2);
    ESP_ERROR_CHECK(display_controller_init(app.panel, PIN_BACKLIGHT));

    lvgl_display_init(app.panel);
    lvgl_tick_start();
    lang_init();
    if (boot_blocked) {
        /* No splash, launcher, audio, WiFi, SD mount, or alarm service on a
         * critically depleted boot, including a power-key/USB/timer wake. */
        lv_obj_t *screen = lv_screen_active();
        lv_obj_set_style_bg_color(screen, lv_color_black(), 0);
        lv_obj_t *message = lv_label_create(screen);
        lv_obj_set_width(message, LCD_W - 32);
        lv_obj_set_style_text_font(message, g_cjk_font, 0);
        lv_obj_set_style_text_color(message, lv_color_white(), 0);
        lv_obj_set_style_text_align(message, LV_TEXT_ALIGN_CENTER, 0);
        lv_label_set_text(message, tr(STR_BATTERY_BOOT_BLOCKED));
        lv_obj_center(message);
        lv_refr_now(NULL);
        display_controller_wake();
        int64_t until = esp_timer_get_time() + 3000000;
        while (esp_timer_get_time() < until) {
            lv_timer_handler();
            vTaskDelay(pdMS_TO_TICKS(10));
        }
        display_controller_sleep();
        enter_power_off_sleep(true);
    }
    app.boot_splash = boot_splash_show();

    app.touch_indev = app_touch_init();
    system_services_init(&app);

    wifi_auto_connect();

    ota_services_init();
    launcher_start(&app);
    monitor_init();

    lvgl_prepare_for_storage();

    storage_init();
    usb_storage_set_callbacks(storage_prepare_usb, storage_resume_local);

    const ota_runtime_hooks_t ota_hooks = { ota_runtime_prepare, ota_runtime_release };
    ota_set_runtime_hooks(&ota_hooks);
    ota_boot_ready(s_font_resource_compatible && app.touch_indev != NULL &&
                   lv_display_get_default() != NULL && audio_player_codec_ready());

    main_event_loop();
}
