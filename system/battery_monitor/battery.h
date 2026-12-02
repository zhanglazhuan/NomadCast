#ifndef SYS_BATTERY_H
#define SYS_BATTERY_H

#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Initialize hardware and sample without LVGL/events (early boot gate).
 * Returns false on a failed sample; failures never become a 0% reading. */
bool battery_probe(void);

/* Init ADC + CHAG, take one sample, and start the 10-second periodic sampler.
 * Fires APP_EVENT_BATTERY_CHANGED when the status-bar icon bucket or charging
 * state changes. Fires LOW below 15% (rearmed at 18%) and CRITICAL below 5%
 * after confirmation, including on charge. Call after protection listeners,
 * LVGL and the status bar are initialized. */
void battery_init(void);

/* Last quantized percent 0..100 (-1 before the first sample). */
int  battery_get_percent(void);

/* Last charging state (CHAG low). */
bool battery_is_charging(void);

/* True only after a valid, confirmed reading below 5%, including on charge. */
bool battery_is_critical(void);

#ifdef __cplusplus
}
#endif

#endif /* SYS_BATTERY_H */
