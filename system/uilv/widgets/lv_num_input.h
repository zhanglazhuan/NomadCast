#ifndef LV_NUM_INPUT_H
#define LV_NUM_INPUT_H

#ifdef __cplusplus
extern "C" {
#endif

#include <lvgl.h>

/**
 * @brief Create a number input widget
 * @param parent      Parent container
 * @param title       Title (NULL = hidden)
 * @param initial_val Initial value
 * @param step        Step size
 * @param unit        Unit text (NULL = hidden)
 * @param min         Minimum value (decrement stops here; the text box is also clamped to it)
 * @return Widget root object
 */
lv_obj_t * lv_number_input_create(lv_obj_t * parent, const char * title, int initial_val, int step, const char * unit, int min);

/**
 * @brief Set widget height (scales the +/- buttons and input box together)
 * @param obj Widget root object
 * @param h   Target height (default 40)
 */
void lv_num_input_set_height(lv_obj_t * obj, lv_coord_t h);

/**
 * @brief Read the widget's current value
 * @param obj Widget root object
 * @return Current value (0 for an invalid object)
 */
int lv_num_input_get_value(lv_obj_t * obj);

#ifdef __cplusplus
}
#endif

#endif /* LV_NUM_INPUT_H */
