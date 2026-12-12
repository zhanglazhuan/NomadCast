/**
 * @file lv_num_input.c
 * @brief Number input widget (LVGL v9 API)
 */
#include <stdio.h>
#include "lvgl.h"
#include "lv_num_input.h"

typedef struct {
    lv_obj_t * main_cont;
    lv_obj_t * ta;
    lv_obj_t * btn_plus;
    lv_obj_t * btn_minus;
    int step;
    int min;
    int current_val;
    lv_coord_t item_h;
    bool updating;  /* Re-entrancy guard flag */
} lv_num_input_ctx_t;

static void ctx_store_cb(lv_event_t * e) { (void)e; }

static void notify_value_changed(lv_num_input_ctx_t * ctx, int new_val) {
    if (ctx && ctx->main_cont)
        lv_obj_send_event(ctx->main_cont, LV_EVENT_VALUE_CHANGED, (void*)(intptr_t)new_val);
}

static void step_btn_event_cb(lv_event_t * e) {
    lv_num_input_ctx_t * ctx = lv_event_get_user_data(e);
    lv_obj_t * target = lv_event_get_current_target(e);
    if (!ctx) return;
    int delta = (target == ctx->btn_plus) ? ctx->step : -(ctx->step);
    ctx->current_val += delta;
    if (ctx->current_val < ctx->min) ctx->current_val = ctx->min;
    if (ctx->ta) {
        char buf[16]; snprintf(buf, sizeof(buf), "%d", ctx->current_val);
        ctx->updating = true;
        lv_textarea_set_text(ctx->ta, buf);
        ctx->updating = false;
    }
    notify_value_changed(ctx, ctx->current_val);
}

static void ta_event_cb(lv_event_t * e) {
    lv_num_input_ctx_t * ctx = lv_event_get_user_data(e);
    if (!ctx || !ctx->ta) return;
    if (ctx->updating) return;  /* programmatic set_text, skip */
    const char * txt = lv_textarea_get_text(ctx->ta);
    if (!txt || !txt[0]) return;
    int val = atoi(txt);
    if (val < ctx->min) {
        val = ctx->min;
        char buf[16]; snprintf(buf, sizeof(buf), "%d", val);
        lv_textarea_set_text(ctx->ta, buf);
    }
    ctx->current_val = val;
    notify_value_changed(ctx, val);
}

static void component_delete_cb(lv_event_t * e) {
    lv_num_input_ctx_t * ctx = lv_event_get_user_data(e);
    if (ctx) lv_free(ctx);
}

lv_obj_t * lv_number_input_create(lv_obj_t * parent, const char * title, int initial_val, int step, const char * unit, int min) {
    lv_num_input_ctx_t * ctx = lv_malloc(sizeof(lv_num_input_ctx_t));
    if (!ctx) return NULL;
    ctx->step = step;
    ctx->min = min;
    ctx->current_val = initial_val < min ? min : initial_val;
    ctx->item_h = 40; // default height
    ctx->updating = false;

    ctx->main_cont = lv_obj_create(parent);
    lv_obj_remove_style_all(ctx->main_cont);
    lv_obj_set_size(ctx->main_cont, LV_SIZE_CONTENT, LV_SIZE_CONTENT);
    lv_obj_set_flex_flow(ctx->main_cont, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(ctx->main_cont, LV_FLEX_ALIGN_SPACE_BETWEEN, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_add_event_cb(ctx->main_cont, component_delete_cb, LV_EVENT_DELETE, ctx);
    lv_obj_add_event_cb(ctx->main_cont, ctx_store_cb, LV_EVENT_LAST, ctx);

    if (title) {
        lv_obj_t * lt = lv_label_create(ctx->main_cont);
        lv_label_set_text(lt, title);
    }

    lv_obj_t * input_cont = lv_obj_create(ctx->main_cont);
    lv_obj_remove_style_all(input_cont);
    lv_obj_set_size(input_cont, LV_SIZE_CONTENT, LV_SIZE_CONTENT);
    lv_obj_set_flex_flow(input_cont, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(input_cont, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);

    ctx->btn_minus = lv_button_create(input_cont);
    lv_obj_set_width(ctx->btn_minus, 40); // height managed centrally below
    lv_obj_t * lm = lv_label_create(ctx->btn_minus);
    lv_label_set_text_fmt(lm, "-%d", step);
    lv_obj_center(lm);
    lv_obj_add_event_cb(ctx->btn_minus, step_btn_event_cb, LV_EVENT_CLICKED, ctx);

    ctx->ta = lv_textarea_create(input_cont);
    lv_textarea_set_one_line(ctx->ta, true);
    lv_obj_set_width(ctx->ta, 60); // height managed centrally below
    lv_obj_set_style_text_align(ctx->ta, LV_TEXT_ALIGN_CENTER, 0);
    lv_textarea_set_accepted_chars(ctx->ta, "0123456789");
    lv_textarea_set_cursor_click_pos(ctx->ta, true);
    lv_obj_clear_flag(ctx->ta, LV_OBJ_FLAG_SCROLLABLE);
    
    // [Fix] remove the high-frequency jitter that the blinking cursor block's own size causes to centered alignment
    lv_obj_set_style_width(ctx->ta, 0, LV_PART_CURSOR);
    lv_obj_set_style_pad_all(ctx->ta, 0, LV_PART_CURSOR);

    char buf[16]; snprintf(buf, sizeof(buf), "%d", ctx->current_val);
    lv_textarea_set_text(ctx->ta, buf);
    lv_obj_add_event_cb(ctx->ta, ta_event_cb, LV_EVENT_READY, ctx);

    ctx->btn_plus = lv_button_create(input_cont);
    lv_obj_set_width(ctx->btn_plus, 40); // height managed centrally below
    lv_obj_t * lp = lv_label_create(ctx->btn_plus);
    lv_label_set_text_fmt(lp, "+%d", step);
    lv_obj_center(lp);
    lv_obj_add_event_cb(ctx->btn_plus, step_btn_event_cb, LV_EVENT_CLICKED, ctx);

    if (unit) {
        lv_obj_t * lu = lv_label_create(ctx->main_cont);
        lv_label_set_text(lu, unit);
    }

    // [Fix] at init, run height control once so the default 40 height also gets perfect sizing
    lv_num_input_set_height(ctx->main_cont, ctx->item_h);

    return ctx->main_cont;
}

static lv_num_input_ctx_t * find_ctx(lv_obj_t * obj) {
    if (!obj) return NULL;
    uint32_t n = lv_obj_get_event_count(obj);
    for (uint32_t i = 0; i < n; i++) {
        lv_event_dsc_t * dsc = lv_obj_get_event_dsc(obj, i);
        if (!dsc) continue;
        if (lv_event_dsc_get_cb(dsc) == ctx_store_cb)
            return lv_event_dsc_get_user_data(dsc);
    }
    return NULL;
}

int lv_num_input_get_value(lv_obj_t * obj) {
    lv_num_input_ctx_t * ctx = find_ctx(obj);
    return ctx ? ctx->current_val : 0;
}

void lv_num_input_set_height(lv_obj_t * obj, lv_coord_t h) {
    if (!obj) return;
    lv_num_input_ctx_t * ctx = find_ctx(obj);
    if (!ctx) return;
    ctx->item_h = h;

    // 1. Apply a fixed physical height to the +/- buttons on both sides
    lv_obj_set_height(ctx->btn_minus, h);
    lv_obj_set_height(ctx->btn_plus,  h);

    // 2. Dynamically shrink the middle text area (core logic fix)
    const lv_font_t * font = lv_obj_get_style_text_font(ctx->ta, LV_PART_MAIN);
    int32_t font_h = font ? lv_font_get_line_height(font) : 16;
    int32_t border_w = lv_obj_get_style_border_width(ctx->ta, LV_PART_MAIN);

    // Precisely derive the top/bottom padding the inner text needs to hit the target height h
    int32_t total_pad = h - font_h - (border_w * 2);
    if (total_pad < 0) total_pad = 0;

    int32_t pad_top = total_pad / 2;
    int32_t pad_bottom = total_pad - pad_top;

    // Dynamically reset the text area padding
    lv_obj_set_style_pad_top(ctx->ta, pad_top, 0);
    lv_obj_set_style_pad_bottom(ctx->ta, pad_bottom, 0);
    lv_obj_set_style_pad_left(ctx->ta, 4, 0);
    lv_obj_set_style_pad_right(ctx->ta, 4, 0);

    // Final touch: set the text area back to LV_SIZE_CONTENT!
    // Combined with the padding computed above, its final physical height equals h exactly,
    // and since the height is CONTENT-sized, the internal vertical scroll range
    // (max_scroll_y) is pinned to 0 px, which physically removes any chance of
    // the text jumping up/down inside the box.
    lv_obj_set_height(ctx->ta, LV_SIZE_CONTENT);
}