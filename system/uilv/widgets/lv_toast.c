/**
 * @file lv_toast.c
 * @brief Toast notification — black semi-transparent background + white text, auto-dismisses
 */
#include "lv_toast.h"
#include "esp_log.h"

static const char *TAG = "toast";

/* Shared CJK font (registered by the app). Toast messages may contain Chinese,
 * which the ASCII-only montserrat font can't render — fall back only if unset. */
extern const struct _lv_font_t *g_cjk_font;

/* ── Timer callback: auto-delete toast ──────────────────────────────────── */

static void toast_delete_cb(lv_timer_t *timer)
{
    lv_obj_t *toast = (lv_obj_t *)lv_timer_get_user_data(timer);
    if (toast) {
        lv_obj_del(toast);
    }
    lv_timer_del(timer);
}

/* ── Public interface ───────────────────────────────────────────────────── */

void lv_toast_show(const char *message, int duration_ms)
{
    if (!message) return;

    /* Place on the top layer, floating above all content */
    lv_obj_t *toast = lv_label_create(lv_layer_top());

    /* Appearance: black 75% opaque background + white text + rounded corners */
    lv_obj_set_style_bg_color(toast, lv_color_black(), 0);
    lv_obj_set_style_bg_opa(toast, 191 /* 75% */, 0);
    lv_obj_set_style_text_color(toast, lv_color_white(), 0);
    lv_obj_set_style_text_font(toast, g_cjk_font ? g_cjk_font : &lv_font_montserrat_14, 0);
    lv_obj_set_style_radius(toast, 8, 0);
    lv_obj_set_style_pad_hor(toast, 20, 0);
    lv_obj_set_style_pad_ver(toast, 10, 0);

    /* Shadow adds depth */
    lv_obj_set_style_shadow_width(toast, 10, 0);
    lv_obj_set_style_shadow_color(toast, lv_color_black(), 0);
    lv_obj_set_style_shadow_opa(toast, LV_OPA_30, 0);

    lv_label_set_text(toast, message);

    /* Centered at the bottom */
    lv_obj_align(toast, LV_ALIGN_BOTTOM_MID, 0, -40);

    /* Auto-dismiss timer (self-deletes in the callback, one-shot) */
    lv_timer_create(toast_delete_cb, (uint32_t)duration_ms, toast);

    ESP_LOGI(TAG, "\"%s\" (%d ms)", message, duration_ms);
}
