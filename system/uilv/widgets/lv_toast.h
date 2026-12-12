#ifndef LV_TOAST_H
#define LV_TOAST_H

#include <lvgl.h>

/**
 * @brief Show a toast notification that auto-dismisses
 * @param message      Notification text
 * @param duration_ms  Display duration (ms); the toast deletes itself when it expires
 *
 * Appearance: black 75% opaque background + white text + rounded corners, centered at the bottom
 */
void lv_toast_show(const char *message, int duration_ms);

#endif
