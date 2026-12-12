#ifndef LV_PAGE_WIDGET_H
#define LV_PAGE_WIDGET_H

#include <lvgl.h>
#include "lv_status_bar.h"

/** Header height — change this value to adjust it globally */
#define LV_PAGE_HEADER_HEIGHT 28

/**
 * @brief Standard page skeleton
 *
 * lv_page_create() builds a standard page: status bar (top), header (back button +
 * title + right slot), and container (content area). Add all custom content to it.
 *
 * Usage:
 *   Page page = lv_page_create("Title", true, navigate_back_cb, &nav);
 *   // build content into page.container
 *   lv_obj_t *btn = lv_button_create(page.container);
 *   return page.screen;
 */
typedef struct {
    lv_obj_t *screen;           // Root screen object
    lv_status_bar_t *status_bar; // Global status bar (singleton, shared across pages)
    lv_obj_t *header;           // Top bar (flex row: back button | title | right slot)
    lv_obj_t *header_right;     // Right slot (for custom icon buttons)
    lv_obj_t *container;        // Content container (flex column, explicit height)
} Page;

/**
 * @brief Create a standard page
 * @param title      Title text (NULL = no title)
 * @param allow_back Whether to show the back button
 * @param back_cb    Back button callback (LV_EVENT_CLICKED)
 * @param user_data  Callback user data (usually &page_navigator)
 * @return Page struct
 */
Page lv_page_create(const char *title, bool allow_back, lv_event_cb_t back_cb, void *user_data);

#endif
