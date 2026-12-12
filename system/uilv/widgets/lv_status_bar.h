#ifndef LV_STATUS_BAR_H
#define LV_STATUS_BAR_H

#include <lvgl.h>
#include <stdbool.h>

/** Status bar height */
#define LV_STATUS_BAR_HEIGHT 24

/**
 * @brief Global status bar — singleton on lv_layer_top(), shared by all pages.
 *
 * Layout: [time HH:MM] ...flex space... [timer] [download] [WiFi] [battery]
 *
 * Call lv_status_bar_init() once in app_main.
 * Subsequent pages obtain the same instance via lv_status_bar_get();
 * WiFi/battery/time state is automatically preserved across page switches.
 */
typedef struct {
    lv_obj_t *bar;              // Root container (LV_PCT(100) x 24)
    lv_obj_t *time_label;       // Time text "HH:MM"
    lv_obj_t *timer_icon;       // Scheduled shutdown (ic_timer)
    lv_obj_t *download_icon;    // Downloading (ic_downloading)
    lv_obj_t *speed_label;      // Download speed text (left of WiFi, shown only while downloading)
    lv_obj_t *wifi_icon;        // WiFi     (ic_wifi)
    lv_obj_t *battery_icon;     // Battery  (dynamic: 0-6 bars / full / charging)
} lv_status_bar_t;

/**
 * @brief Initialize the global status bar (call once, e.g. in app_main).
 *        Created on lv_layer_top(), so it is automatically visible on all pages.
 */
lv_status_bar_t *lv_status_bar_init(void);

/**
 * @brief Get the global status bar instance (auto-created if not yet initialized).
 */
lv_status_bar_t *lv_status_bar_get(void);

/** Deprecated — equivalent to lv_status_bar_get(); ignores the parent argument. */
lv_status_bar_t *lv_status_bar_create(lv_obj_t *parent);

/** Update time */
void lv_status_bar_update_time(lv_status_bar_t *sb, int hour, int minute);

/** Set scheduled-shutdown icon visibility */
void lv_status_bar_set_timer_active(lv_status_bar_t *sb, bool active);

/** Set download icon visibility */
void lv_status_bar_set_download_active(lv_status_bar_t *sb, bool active);

/** Set download speed text (bytes/sec). Pass <0 to hide the label; unit auto KB/s / MB/s. */
void lv_status_bar_set_download_speed(lv_status_bar_t *sb, int speed_bps);

/** Set WiFi icon visibility */
void lv_status_bar_set_wifi_connected(lv_status_bar_t *sb, bool connected);

/** Update battery icon */
void lv_status_bar_update_battery(lv_status_bar_t *sb, int percentage, bool is_charging);

#endif
