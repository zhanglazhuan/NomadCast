#pragma once

#include "esp_err.h"
#include "lvgl.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Call once on the UI owner thread before creating screens. Successful mappings
 * are immutable and owned by this module for the lifetime of the firmware.
 * Failure leaves the built-in emergency Chinese/English font available. */
esp_err_t font_resource_init(void);
const lv_font_t *font_resource_get(void);

#ifdef __cplusplus
}
#endif
