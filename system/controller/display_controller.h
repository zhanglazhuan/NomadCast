#pragma once
#include <stdbool.h>
#include "driver/gpio.h"
#include "esp_lcd_panel_ops.h"
#include "esp_err.h"
#ifdef __cplusplus
extern "C" {
#endif
/* Call from the LVGL thread. The caller owns the panel and its power/reset.
 * Init applies display-off and backlight-off before the first rendered frame. */
esp_err_t display_controller_init(esp_lcd_panel_handle_t panel, gpio_num_t backlight_pin);
esp_err_t display_controller_set_backlight_pin(gpio_num_t pin);
esp_err_t display_controller_wake(void);
esp_err_t display_controller_sleep(void);
/* Reapply ST7789 configuration after the shared LCD/TP reset, keeping the
 * display/backlight off so the caller can repaint before wake. */
esp_err_t display_controller_restore_after_reset(void);
bool display_controller_is_awake(void);
#ifdef __cplusplus
}
#endif
