#pragma once
#include "driver/i2c_master.h"
#include "esp_err.h"
#include "lvgl.h"
#ifdef __cplusplus
extern "C" {
#endif
/* Bus is owned by the caller; shared LCD/TP reset must precede display init.
 * Call on the LVGL thread. Polling pauses when the indev is disabled. */
esp_err_t touch_controller_init(i2c_master_bus_handle_t bus, lv_display_t *display,
                                lv_indev_t **indev);
/* Hardware deep sleep (no touch/gesture wake). The sleep monitor gates LVGL
 * input around these calls. Wake pulses shared LCD/TP RST: restore the LCD and
 * redraw before turning its backlight on. No-op when touch is unavailable. */
esp_err_t touch_controller_sleep(void);
esp_err_t touch_controller_wake(void);
#ifdef __cplusplus
}
#endif
