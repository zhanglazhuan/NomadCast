#ifndef PODCAST_VIEW_TAB_BAR_H
#define PODCAST_VIEW_TAB_BAR_H

#include <lvgl.h>

struct PodcastApp;

// Bottom 4-tab constants
#define TAB_BAR_HEIGHT 40
#define TAB_COUNT 4

typedef enum {
    TAB_NETWORK = 0,
    TAB_LOCAL,
    TAB_PLAYER,
    TAB_PROFILE,
} main_tab_t;

/**
 * @brief Create the bottom navigation bar
 * @param parent  parent object
 * @param active  currently active tab
 * @return bottom bar object
 */
lv_obj_t* podcast_view_create_bottom_tab_bar(lv_obj_t* parent, main_tab_t active);

#endif // PODCAST_VIEW_TAB_BAR_H
