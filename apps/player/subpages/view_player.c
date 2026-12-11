#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "view_player.h"
#include "view_tab_bar.h"
#include "../view.h"
#include "../app.h"
#include "../model.h"
#include "../controller.h"
#include "audio_player.h"
#include "lv_page.h"
#include "lang.h"

extern PlayerApp g_player_app;
extern const lv_font_t *g_cjk_font;

typedef struct {
    lv_obj_t   *pbar;
    lv_obj_t   *time_label;
    lv_obj_t   *total_label;
    lv_obj_t   *pp_label;
    lv_obj_t   *loop_label;    /* loop icon glyph — text/color signal the mode */
    lv_obj_t   *title_box;
    lv_obj_t   *title_label;
    char        last_title[PLAYER_PATH_MAX];
    int         duration;
    bool        dragging;      /* user is dragging the seek slider */
    lv_timer_t *pos_timer;
} PlayerCtx;

static void fmt_time(int sec, char *buf, int sz) {
    if (sec < 0) sec = 0;
    snprintf(buf, sz, "%d:%02d", sec / 60, sec % 60);
}

static const char *basename_of(const char *path) {
    const char *s = strrchr(path, '/');
    return s ? s + 1 : path;
}

/* Reflect the current loop mode on the loop button's icon: sequential = plain
 * gray loop; single-track repeat = loop + "1", highlighted orange. */
static void player_update_loop_ui(PlayerCtx *ctx) {
    bool single = g_player_app.model && g_player_app.model->loop_mode == PLAYER_LOOP_SINGLE;
    if (!ctx || !ctx->loop_label || !lv_obj_is_valid(ctx->loop_label)) return;
    lv_label_set_text(ctx->loop_label, single ? LV_SYMBOL_LOOP "1" : LV_SYMBOL_LOOP);
    lv_obj_set_style_text_color(ctx->loop_label,
        single ? lv_color_hex(0xFF7043) : lv_color_hex(0x888888), 0);
}

/* (Re)build the title label inside `box` with marquee for overlong names. */
static lv_obj_t *rebuild_title(lv_obj_t *box, const char *tname, lv_obj_t *old) {
    if (old && lv_obj_is_valid(old)) lv_obj_delete(old);

    lv_point_t tsz;
    lv_text_get_size(&tsz, tname, g_cjk_font, 0, 0, LV_COORD_MAX, LV_TEXT_FLAG_NONE);
    int32_t screen_w = lv_display_get_horizontal_resolution(lv_display_get_default());
    int32_t title_w = screen_w * 85 / 100;

    lv_obj_t *tn = lv_label_create(box);
    lv_label_set_text(tn, tname);
    lv_obj_set_style_text_font(tn, g_cjk_font, 0);

    if (tsz.x > title_w) {
        lv_obj_align(tn, LV_ALIGN_LEFT_MID, 0, 0);
        int32_t scroll_end = title_w - tsz.x;
        uint32_t dur = (uint32_t)(-scroll_end) * 12;
        if (dur < 800) dur = 800;
        lv_anim_t a;
        lv_anim_init(&a);
        lv_anim_set_var(&a, tn);
        lv_anim_set_exec_cb(&a, (lv_anim_exec_xcb_t)lv_obj_set_x);
        lv_anim_set_values(&a, 0, scroll_end);
        lv_anim_set_duration(&a, dur);
        lv_anim_set_repeat_delay(&a, 2000);
        lv_anim_set_repeat_count(&a, LV_ANIM_REPEAT_INFINITE);
        lv_anim_start(&a);
    } else {
        lv_obj_align(tn, LV_ALIGN_CENTER, 0, 0);
    }
    return tn;
}

static void player_pos_timer_cb(lv_timer_t *timer) {
    PlayerCtx *ctx = (PlayerCtx *)lv_timer_get_user_data(timer);
    if (!ctx) return;

    /* A physical next/prev key (or auto-advance) swapped the track while this
     * page stayed visible — refresh the title in place. */
    const char *full = g_player_app.model ? g_player_app.model->current_file : "";
    const char *tname = full[0] ? basename_of(full) : tr(STR_NOTHING_PLAYING);
    if (strcmp(tname, ctx->last_title) != 0) {
        strncpy(ctx->last_title, tname, sizeof(ctx->last_title) - 1);
        ctx->last_title[sizeof(ctx->last_title) - 1] = '\0';
        ctx->title_label = rebuild_title(ctx->title_box, tname, ctx->title_label);
        ctx->duration = 0;   /* force re-read of the new track's duration */
    }

    bool playing = audio_player_is_playing();
    if (ctx->pp_label && lv_obj_is_valid(ctx->pp_label)) {
        lv_label_set_text(ctx->pp_label, playing ? LV_SYMBOL_PAUSE : LV_SYMBOL_PLAY);
    }
    if (!playing) return;

    int pos = audio_player_get_position_sec();
    int real_dur = audio_player_get_duration_sec();
    if (real_dur > 0 && real_dur != ctx->duration) {
        ctx->duration = real_dur;
        if (lv_obj_is_valid(ctx->pbar)) lv_slider_set_range(ctx->pbar, 0, real_dur);
        if (lv_obj_is_valid(ctx->total_label)) {
            char db[16]; fmt_time(real_dur, db, sizeof(db));
            lv_label_set_text(ctx->total_label, db);
        }
    }
    if (ctx->duration > 0 && pos > ctx->duration) pos = ctx->duration;

    /* While dragging, the knob + left label follow the pointer (driven by the
     * slider's VALUE_CHANGED handler), not the live position — otherwise the bar
     * keeps snapping back to the current position during the drag. */
    if (lv_obj_is_valid(ctx->pbar) && !ctx->dragging)
        lv_slider_set_value(ctx->pbar, pos, LV_ANIM_OFF);

    if (!ctx->dragging) {
        char buf[16]; fmt_time(pos, buf, sizeof(buf));
        if (lv_obj_is_valid(ctx->time_label)) lv_label_set_text(ctx->time_label, buf);
    }
}

static void player_ctx_cleanup(lv_event_t *e) {
    PlayerCtx *ctx = (PlayerCtx *)lv_event_get_user_data(e);
    if (!ctx) return;
    if (ctx->pos_timer) { lv_timer_del(ctx->pos_timer); ctx->pos_timer = NULL; }
    free(ctx);
}

static void on_play_pause(lv_event_t *e) {
    lv_obj_t *label = (lv_obj_t *)lv_event_get_user_data(e);
    bool playing = audio_player_is_playing();
    player_controller_toggle_play_pause(&g_player_app);
    if (label && lv_obj_is_valid(label)) {
        lv_label_set_text(label, playing ? LV_SYMBOL_PLAY : LV_SYMBOL_PAUSE);
    }
}

static void on_prev(lv_event_t *e) {
    (void)e;
    player_controller_play_prev(&g_player_app);
}

static void on_next(lv_event_t *e) {
    (void)e;
    player_controller_play_next(&g_player_app);
}

static void on_loop(lv_event_t *e) {
    PlayerCtx *ctx = (PlayerCtx *)lv_event_get_user_data(e);
    player_controller_toggle_loop(&g_player_app);
    if (ctx) player_update_loop_ui(ctx);
}

/* ── Seek slider (drag → release) ───────────────────────────────────────── */
/* While dragging, only the label follows the knob; the audio keeps playing.  On
 * release the target second is handed to audio_player_seek_to_sec, which
 * rebuilds+seeks local MP3/ADTS and no-ops for local MP4/M4A (no byte seek). */

static void on_pbar_pressed(lv_event_t *e) {
    PlayerCtx *ctx = (PlayerCtx *)lv_event_get_user_data(e);
    if (ctx) ctx->dragging = true;
}

static void on_pbar_value_changed(lv_event_t *e) {
    PlayerCtx *ctx = (PlayerCtx *)lv_event_get_user_data(e);
    if (!ctx || !ctx->dragging) return;
    lv_obj_t *sl = lv_event_get_current_target_obj(e);
    int v = (int)lv_slider_get_value(sl);
    char buf[16]; fmt_time(v, buf, sizeof(buf));
    if (ctx->time_label && lv_obj_is_valid(ctx->time_label))
        lv_label_set_text(ctx->time_label, buf);
}

static void on_pbar_released(lv_event_t *e) {
    PlayerCtx *ctx = (PlayerCtx *)lv_event_get_user_data(e);
    if (!ctx) return;
    lv_obj_t *sl = lv_event_get_current_target_obj(e);
    int target = (int)lv_slider_get_value(sl);
    ctx->dragging = false;
    /* ctx->duration is the real decoded length; pass it so ADTS (no in-band
     * duration) can still fall back to a linear byte estimate. */
    audio_player_seek_to_sec(target, ctx->duration);
}

static lv_obj_t *build_player_page(struct PlayerApp *app, void *user_data) {
    (void)user_data;

    const char *full = app->model->current_file;
    const char *tname = full[0] ? basename_of(full) : tr(STR_NOTHING_PLAYING);

    Page page = lv_page_create(NULL, false, page_navigator_navigate_back, &app->view->page_nav);
    /* No header strip — the content uses the freed vertical space, with a single
     * floating back button top-left. */
    int container_h = lv_display_get_vertical_resolution(lv_display_get_default())
                      - LV_STATUS_BAR_HEIGHT - PLAYER_TAB_BAR_HEIGHT;
    lv_obj_set_height(page.container, container_h);

    lv_obj_t *main = page.container;
    lv_obj_set_flex_flow(main, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_flex_align(main, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_all(main, 0, 0);
    lv_obj_set_style_pad_bottom(main, 16, 0);
    lv_obj_set_scrollbar_mode(main, LV_SCROLLBAR_MODE_OFF);
    lv_obj_set_scroll_dir(main, LV_DIR_NONE);

    /* floating back button (top-left) */
    lv_obj_t *btn_back = lv_button_create(page.screen);
    lv_obj_add_flag(btn_back, LV_OBJ_FLAG_FLOATING);
    lv_obj_align(btn_back, LV_ALIGN_TOP_LEFT, 6, LV_STATUS_BAR_HEIGHT + 2);
    lv_obj_set_size(btn_back, 32, 32);
    lv_obj_set_style_bg_opa(btn_back, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(btn_back, 0, 0);
    lv_obj_set_style_shadow_width(btn_back, 0, 0);
    lv_obj_t *back_ic = lv_label_create(btn_back);
    lv_label_set_text(back_ic, LV_SYMBOL_LEFT);
    lv_obj_center(back_ic);
    lv_obj_set_style_text_font(back_ic, &lv_font_montserrat_20, 0);
    lv_obj_set_style_text_color(back_ic, lv_color_hex(0x333333), 0);
    lv_obj_add_event_cb(btn_back, page_navigator_navigate_back, LV_EVENT_CLICKED, &app->view->page_nav);

    int duration = audio_player_get_duration_sec();

    PlayerCtx *pctx = (PlayerCtx *)calloc(1, sizeof(PlayerCtx));
    pctx->duration = duration;
    strncpy(pctx->last_title, tname, sizeof(pctx->last_title) - 1);
    pctx->last_title[sizeof(pctx->last_title) - 1] = '\0';

    /* cover (small) centered, loop-mode icon pinned to the right */
    lv_obj_t *top_row = lv_obj_create(main);
    lv_obj_set_size(top_row, LV_PCT(85), 48);
    lv_obj_set_style_pad_all(top_row, 0, 0);
    lv_obj_set_style_border_width(top_row, 0, 0);
    lv_obj_set_style_bg_opa(top_row, LV_OPA_TRANSP, 0);
    lv_obj_clear_flag(top_row, LV_OBJ_FLAG_SCROLLABLE);

    lv_obj_t *cover = lv_obj_create(top_row);
    lv_obj_set_size(cover, 44, 44);
    lv_obj_align(cover, LV_ALIGN_CENTER, 0, 0);
    lv_obj_set_style_bg_color(cover, lv_color_hex(0xFF7043), 0);
    lv_obj_set_style_border_width(cover, 0, 0);
    lv_obj_set_style_radius(cover, 8, 0);
    lv_obj_clear_flag(cover, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_t *ci = lv_label_create(cover);
    lv_label_set_text(ci, LV_SYMBOL_AUDIO);
    lv_obj_center(ci);
    lv_obj_set_style_text_color(ci, lv_color_hex(0xFFFFFF), 0);
    lv_obj_set_style_text_font(ci, g_cjk_font, 0);

    /* loop mode toggle (icon) — changeable glyph, right-aligned: gray loop
     * for sequential, orange loop + "1" for single-track repeat. */
    lv_obj_t *loop_btn = lv_button_create(top_row);
    lv_obj_set_size(loop_btn, 32, 32);
    lv_obj_align(loop_btn, LV_ALIGN_RIGHT_MID, 0, 0);
    lv_obj_set_style_radius(loop_btn, 16, 0);
    lv_obj_set_style_bg_color(loop_btn, lv_color_hex(0xEEEEEE), 0);
    lv_obj_set_style_border_width(loop_btn, 0, 0);
    lv_obj_t *loop_ic = lv_label_create(loop_btn);
    lv_obj_center(loop_ic);
    lv_obj_set_style_text_font(loop_ic, &lv_font_montserrat_18, 0);
    pctx->loop_label = loop_ic;
    lv_obj_add_event_cb(loop_btn, on_loop, LV_EVENT_CLICKED, pctx);
    player_update_loop_ui(pctx);

    /* title (marquee if too long) */
    lv_obj_t *tn_box = lv_obj_create(main);
    lv_obj_set_size(tn_box, LV_PCT(85), 24);
    lv_obj_set_style_pad_all(tn_box, 0, 0);
    lv_obj_set_style_border_width(tn_box, 0, 0);
    lv_obj_set_style_bg_opa(tn_box, LV_OPA_TRANSP, 0);
    lv_obj_set_style_margin_top(tn_box, 8, 0);
    lv_obj_clear_flag(tn_box, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_clear_flag(tn_box, LV_OBJ_FLAG_OVERFLOW_VISIBLE);
    pctx->title_box = tn_box;
    pctx->title_label = rebuild_title(tn_box, tname, NULL);

    /* progress bar (draggable seek slider) */
    lv_obj_t *pbar = lv_slider_create(main);
    lv_obj_set_size(pbar, LV_PCT(85), 6);
    lv_obj_set_style_pad_hor(pbar, 0, 0);
    lv_obj_set_style_radius(pbar, 3, LV_PART_MAIN);
    lv_obj_set_style_radius(pbar, 3, LV_PART_INDICATOR);
    lv_obj_set_style_pad_all(pbar, 4, LV_PART_KNOB);
    lv_obj_set_style_margin_top(pbar, 12, 0);
    lv_slider_set_range(pbar, 0, duration > 0 ? duration : 1);
    lv_slider_set_value(pbar, audio_player_get_position_sec(), LV_ANIM_OFF);
    pctx->pbar = pbar;
    lv_obj_add_event_cb(pbar, on_pbar_pressed,       LV_EVENT_PRESSED,       pctx);
    lv_obj_add_event_cb(pbar, on_pbar_value_changed, LV_EVENT_VALUE_CHANGED, pctx);
    lv_obj_add_event_cb(pbar, on_pbar_released,      LV_EVENT_RELEASED,      pctx);

    /* time labels */
    lv_obj_t *ptime = lv_obj_create(main);
    lv_obj_set_size(ptime, LV_PCT(85), 18);
    lv_obj_set_style_border_width(ptime, 0, 0);
    lv_obj_set_style_bg_opa(ptime, LV_OPA_TRANSP, 0);
    lv_obj_set_style_pad_all(ptime, 0, 0);
    lv_obj_clear_flag(ptime, LV_OBJ_FLAG_SCROLLABLE);

    char tbuf[16]; fmt_time(audio_player_get_position_sec(), tbuf, sizeof(tbuf));
    lv_obj_t *ct = lv_label_create(ptime);
    lv_label_set_text(ct, tbuf);
    lv_obj_align(ct, LV_ALIGN_LEFT_MID, 0, 0);
    lv_obj_set_style_text_font(ct, g_cjk_font, 0);
    pctx->time_label = ct;

    char dbuf[16]; fmt_time(duration, dbuf, sizeof(dbuf));
    lv_obj_t *dt = lv_label_create(ptime);
    lv_label_set_text(dt, dbuf);
    lv_obj_align(dt, LV_ALIGN_RIGHT_MID, 0, 0);
    lv_obj_set_style_text_font(dt, g_cjk_font, 0);
    pctx->total_label = dt;

    pctx->pos_timer = lv_timer_create(player_pos_timer_cb, 500, pctx);
    lv_obj_add_event_cb(page.screen, player_ctx_cleanup, LV_EVENT_DELETE, pctx);

    /* transport controls: prev / play-pause / next */
    lv_obj_t *controls = lv_obj_create(main);
    lv_obj_set_size(controls, LV_PCT(85), 56);
    lv_obj_set_style_border_width(controls, 0, 0);
    lv_obj_set_style_bg_opa(controls, LV_OPA_TRANSP, 0);
    lv_obj_set_style_pad_all(controls, 0, 0);
    lv_obj_set_style_margin_top(controls, 8, 0);
    lv_obj_clear_flag(controls, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_flex_flow(controls, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(controls, LV_FLEX_ALIGN_SPACE_EVENLY, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);

    /* prev */
    lv_obj_t *pb = lv_button_create(controls);
    lv_obj_set_size(pb, 40, 40);
    lv_obj_set_style_radius(pb, 20, 0);
    lv_obj_set_style_bg_color(pb, lv_color_hex(0xFF7043), 0);
    lv_obj_set_style_shadow_width(pb, 0, 0);
    lv_obj_t *pl = lv_label_create(pb);
    lv_label_set_text(pl, LV_SYMBOL_PREV);
    lv_obj_center(pl);
    lv_obj_set_style_text_color(pl, lv_color_hex(0xFFFFFF), 0);
    lv_obj_set_style_text_font(pl, &lv_font_montserrat_20, 0);
    lv_obj_add_event_cb(pb, on_prev, LV_EVENT_CLICKED, NULL);

    /* play / pause */
    lv_obj_t *b = lv_button_create(controls);
    lv_obj_set_size(b, 52, 52);
    lv_obj_set_style_radius(b, 26, 0);
    lv_obj_set_style_bg_color(b, lv_color_hex(0xFF7043), 0);
    lv_obj_set_style_shadow_width(b, 0, 0);
    lv_obj_t *l = lv_label_create(b);
    lv_label_set_text(l, audio_player_is_playing() ? LV_SYMBOL_PAUSE : LV_SYMBOL_PLAY);
    lv_obj_center(l);
    lv_obj_set_style_text_color(l, lv_color_hex(0xFFFFFF), 0);
    lv_obj_set_style_text_font(l, &lv_font_montserrat_20, 0);
    pctx->pp_label = l;
    lv_obj_add_event_cb(b, on_play_pause, LV_EVENT_CLICKED, l);

    /* next */
    lv_obj_t *nb = lv_button_create(controls);
    lv_obj_set_size(nb, 40, 40);
    lv_obj_set_style_radius(nb, 20, 0);
    lv_obj_set_style_bg_color(nb, lv_color_hex(0xFF7043), 0);
    lv_obj_set_style_shadow_width(nb, 0, 0);
    lv_obj_t *nl = lv_label_create(nb);
    lv_label_set_text(nl, LV_SYMBOL_NEXT);
    lv_obj_center(nl);
    lv_obj_set_style_text_color(nl, lv_color_hex(0xFFFFFF), 0);
    lv_obj_set_style_text_font(nl, &lv_font_montserrat_20, 0);
    lv_obj_add_event_cb(nb, on_next, LV_EVENT_CLICKED, NULL);

    player_view_create_bottom_tab_bar(page.screen, PLAYER_TAB_PLAYER);

    return page.screen;
}

void player_view_player_init_registry(struct PlayerApp *app) {
    PAGE_REGISTE(app, PAGE_PLAYER, build_player_page);
}
