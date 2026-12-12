#ifndef LV_HOME_INDICATOR_H
#define LV_HOME_INDICATOR_H

#include <lvgl.h>

/**
 * @brief Bottom Home indicator bar (iPhone-style black center bar)
 *
 * Creates a centered black rounded bar at the bottom of each app's main screen
 * as a visual cue for the "swipe-up to exit" gesture. Purely decorative and
 * does not intercept touches (clickable/scrollable are both cleared), so the
 * swipe-up gesture is still handled by the global launcher_gesture. Created as
 * FLOATING so it escapes the parent's flex layout and always aligns to the
 * bottom center of the parent object (usually page.screen).
 *
 * @param parent Parent object (usually page.screen)
 * @return The bar object
 */
lv_obj_t *lv_home_indicator_create(lv_obj_t *parent);

#endif // LV_HOME_INDICATOR_H
