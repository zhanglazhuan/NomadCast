#ifndef PODCAST_UI_IDENTITY_H
#define PODCAST_UI_IDENTITY_H
#include "identity.h"
#include "lvgl.h"

/* The object owns a copy, not a pointer into a reallocatable model array. */
bool podcast_ui_set_key(lv_obj_t *object, podcast_key_t key);
podcast_key_t podcast_ui_get_key(lv_obj_t *object);
#endif
