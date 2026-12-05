#include "ui_identity.h"
#include <stdlib.h>

static void podcast_ui_key_cleanup(lv_event_t *event)
{
    free(lv_event_get_user_data(event));
}

bool podcast_ui_set_key(lv_obj_t *object, podcast_key_t key)
{
    if (!object || !podcast_key_valid(key) || lv_obj_get_user_data(object)) return false;
    podcast_key_t *copy = malloc(sizeof(*copy));
    if (!copy) return false;
    *copy = key;
    lv_obj_set_user_data(object, copy);
    if (!lv_obj_add_event_cb(object, podcast_ui_key_cleanup, LV_EVENT_DELETE, copy)) {
        lv_obj_set_user_data(object, NULL);
        free(copy);
        return false;
    }
    return true;
}

podcast_key_t podcast_ui_get_key(lv_obj_t *object)
{
    const podcast_key_t *key = object ? lv_obj_get_user_data(object) : NULL;
    return key ? *key : PODCAST_KEY_NONE;
}
