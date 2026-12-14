#include "../podcast_store.h"
/**
 * @file view_album.c
 * @brief Channel detail page — async track loading via RSS feed
 *
 * Shows album info immediately, polls for tracks loaded from backend RSS parse.
 */
#include <stdio.h>
#include "../ui_identity.h"

#include <stdlib.h>
#include <string.h>
#include "esp_heap_caps.h"
#include "view_channel.h"
#include "../view.h"
#include "../app.h"
#include "../model.h"
#include "../controller.h"
#include "../library_store.h"
#include "../hal.h"
#include "view_player.h"
#include "lv_page.h"
#include "lv_bottom_sheet.h"
#include "lv_toast.h"
#include "lang.h"

extern PodcastApp g_podcast_app;
extern const lv_image_dsc_t ic_info;

/* Local episode list sort modes. Default ascending = network feed order (default). */
typedef enum {
    SORT_ASC = 0,    /* default ascending — match the network episode list order */
    SORT_DESC,       /* default descending — reverse of the network order */
    SORT_NEWEST,     /* newest download — newest download first */
    SORT_OLDEST,     /* oldest download — oldest download first */
} local_sort_mode_t;

typedef struct {
    lv_obj_t  *sel_label;
    lv_obj_t **track_cbs;
    bool      *track_checked;
    int        episode_count;
    lv_obj_t  *action_bar;
    lv_obj_t  *list_container;
    lv_obj_t  *loading_label;
    lv_timer_t *poll_timer;
    podcast_key_t channel_id;
    int        cur_page;         /* 0-indexed current page */
    int        total_pages;
    lv_obj_t  *page_label;      /* "Page 1/3" label in header */
    lv_obj_t  *prev_btn;
    lv_obj_t  *next_btn;
    bool       is_local;        /* true when listing a downloaded (Local) channel */
    podcast_store_cursor_t local_cursor;
    bool local_previous;
    int        sort_mode;       /* local_sort_mode_t — local list ordering */
    lv_bottom_sheet_t *sort_sheet;      /* Sort-options popup */
    lv_bottom_sheet_t *confirm_sheet;   /* Delete-confirmation popup */
} ChannelPageCtx;

/* Live channel-page ctx — used to guard the confirm/sort sheet DELETE handlers
 * against writing to a ctx already freed by channel_ctx_cleanup (LVGL deletes
 * the screen, and thus frees ctx, before deleting its child overlays). */
static ChannelPageCtx *s_active_channel_page = NULL;

static void format_duration(int sec, char *buf, int sz) {
    snprintf(buf, sz, "%d:%02d", sec / 60, sec % 60);
}

static void set_all_checked(ChannelPageCtx *ctx, bool val) {
    for (int i = 0; i < ctx->episode_count; i++) {
        if (!ctx->track_cbs[i]) continue;   /* downloaded — not selectable */
        ctx->track_checked[i] = val;
        if (val) lv_obj_add_state(ctx->track_cbs[i], LV_STATE_CHECKED);
        else     lv_obj_remove_state(ctx->track_cbs[i], LV_STATE_CHECKED);
    }
}

static void update_sel_label(ChannelPageCtx *ctx) {
    int n = 0;
    for (int i = 0; i < ctx->episode_count; i++)
        if (ctx->track_checked[i]) n++;
    if (ctx->sel_label) lv_label_set_text_fmt(ctx->sel_label, "%d", n);
    if (ctx->action_bar) {
        if (n > 0) lv_obj_clear_flag(ctx->action_bar, LV_OBJ_FLAG_HIDDEN);
        else       lv_obj_add_flag(ctx->action_bar, LV_OBJ_FLAG_HIDDEN);
    }
}

static void on_select_all_switch(lv_event_t *e) {
    ChannelPageCtx *ctx = lv_event_get_user_data(e);
    lv_obj_t *sw = lv_event_get_current_target_obj(e);
    set_all_checked(ctx, lv_obj_has_state(sw, LV_STATE_CHECKED));
    update_sel_label(ctx);
}

static void on_checkbox_changed(lv_event_t *e) {
    lv_obj_t *cb = lv_event_get_current_target_obj(e);
    int idx = (int)(uintptr_t)lv_obj_get_user_data(cb);
    ChannelPageCtx *ctx = lv_event_get_user_data(e);
    ctx->track_checked[idx] = lv_obj_has_state(cb, LV_STATE_CHECKED);
    update_sel_label(ctx);
}

/* Minimum press→release travel (px) below which a release counts as a tap.
 * Below this a slow drag near the scroll edge never starts a scroll, so LVGL
 * still reports CLICKED; the distance guard suppresses it. */
#define CLICK_SLOP_PX       10
/* A tap landing this soon after the list last scrolled is treated as a scroll
 * interaction, not a selection. */
#define SCROLL_STOP_TAP_MS  300

static uint32_t   s_last_scroll_ms = 0;  /* lv_tick_get() of the last scroll */
static lv_point_t s_press_pt = { 0, 0 }; /* press origin, for the slop guard */

static void on_list_scrolled(lv_event_t *e) {
    (void)e;
    s_last_scroll_ms = lv_tick_get();
}

static void on_track_pressed(lv_event_t *e) {
    (void)e;
    lv_indev_t *indev = lv_indev_active();
    if (indev) lv_indev_get_point(indev, &s_press_pt);
}

static void on_track_clicked(lv_event_t *e) {
    lv_obj_t *row = lv_event_get_current_target_obj(e);
    ChannelPageCtx *ctx = (ChannelPageCtx *)lv_event_get_user_data(e);

    lv_indev_t *indev = lv_indev_active();
    if (indev) {
        /* A swipe must not fire the tap handler. gesture_dir catches a flick (incl.
         * at the scroll edge, where no scroll starts); press_moved catches any
         * meaningful pointer movement during the press (see view_local.c). */
        if (lv_indev_get_gesture_dir(indev) != LV_DIR_NONE ||
            lv_indev_get_press_moved(indev))
            return;

        /* A press that travelled is a drag, not a tap (see CLICK_SLOP_PX). */
        lv_point_t p;
        lv_indev_get_point(indev, &p);
        int32_t dx = p.x - s_press_pt.x;
        int32_t dy = p.y - s_press_pt.y;
        if (dx * dx + dy * dy > CLICK_SLOP_PX * CLICK_SLOP_PX)
            return;
    }

    /* Suppress a tap used to stop a scroll (see SCROLL_STOP_TAP_MS). */
    if (lv_tick_elaps(s_last_scroll_ms) < SCROLL_STOP_TAP_MS)
        return;

    podcast_key_t track_id = podcast_ui_get_key(row);

    /* Local assets and direct network streams both open the player. */
    if (podcast_controller_episode_playable(&g_podcast_app, track_id)) {
        player_open_arg_t *arg = malloc(sizeof(player_open_arg_t));
        if (!arg) return;
        memset(arg, 0, sizeof(*arg));
        arg->episode_id = track_id;
        PAGE_NAVIGATE_TO((&g_podcast_app), PAGE_CHANNEL, PAGE_PLAYER, arg);
        return;
    }

    /* A row without a usable media source remains selectable for download. */
    if (!ctx) return;
    for (int i = 0; i < ctx->episode_count; i++) {
        if (!ctx->track_cbs[i]) continue;   /* downloaded — not selectable */
        lv_obj_t *r = lv_obj_get_parent(ctx->track_cbs[i]);
        if (!podcast_key_equal(podcast_ui_get_key(r), track_id)) continue;
        bool checked = !ctx->track_checked[i];
        ctx->track_checked[i] = checked;
        if (checked) lv_obj_add_state(ctx->track_cbs[i], LV_STATE_CHECKED);
        else         lv_obj_remove_state(ctx->track_cbs[i], LV_STATE_CHECKED);
        update_sel_label(ctx);
        return;
    }
}

static lv_obj_t *create_track_row(lv_obj_t *parent, const Episode *track, int index, int episode_num, ChannelPageCtx *ctx) {
    lv_obj_t *row = lv_obj_create(parent);
    if (!row) return NULL;  /* heap exhausted */
    lv_obj_set_size(row, LV_PCT(100), 48);
    lv_obj_set_style_border_width(row, 0, 0);
    lv_obj_set_style_bg_color(row, lv_color_hex(0xFFFFFF), 0);
    lv_obj_set_style_pad_all(row, 0, 0);
    lv_obj_set_scrollbar_mode(row, LV_SCROLLBAR_MODE_OFF);
    lv_obj_set_style_clip_corner(row, true, 0);
    if (!podcast_ui_set_key(row, track->id)) { lv_obj_delete(row); return NULL; }
    lv_obj_add_event_cb(row, on_track_clicked, LV_EVENT_CLICKED, ctx);
    lv_obj_add_event_cb(row, on_track_pressed, LV_EVENT_PRESSED, NULL);

    /* In a NETWORK channel, an already-downloaded episode shows a green check
     * instead of a selectable checkbox — re-downloading is pointless, and the
     * check can't be toggled. In a LOCAL channel every episode IS downloaded by
     * definition, so the checkbox stays (selection → play/download still works). */
    if (!ctx->is_local && podcast_controller_is_downloaded(&g_podcast_app, track->id)) {
        lv_obj_t *ok = lv_label_create(row);
        lv_label_set_text(ok, LV_SYMBOL_OK);
        lv_obj_align(ok, LV_ALIGN_LEFT_MID, 4, 0);
        lv_obj_set_style_text_color(ok, lv_color_hex(0x4CAF50), 0);
        ctx->track_cbs[index] = NULL;   /* not selectable — no checkbox object */
    } else {
        lv_obj_t *cb = lv_checkbox_create(row);
        lv_obj_set_width(cb, 24);
        lv_obj_align(cb, LV_ALIGN_LEFT_MID, 4, 0);
        lv_obj_set_style_pad_all(cb, 0, 0);
        lv_obj_set_user_data(cb, (void *)(uintptr_t)index);
        lv_obj_add_event_cb(cb, on_checkbox_changed, LV_EVENT_VALUE_CHANGED, ctx);
        ctx->track_cbs[index] = cb;
    }

    char buf[16];
    snprintf(buf, sizeof(buf), "%02d", episode_num);
    lv_obj_t *n = lv_label_create(row);
    if (!n) return row;  /* heap exhausted — bail gracefully */
    lv_label_set_text(n, buf);
    lv_obj_align(n, LV_ALIGN_LEFT_MID, 32, 0);
    lv_obj_set_style_text_color(n, lv_color_hex(0x999999), 0);

    /* Title — 2 lines max, overflow clipped by row's clip_corner.
     * Available width: screen 240 - pad 8×2 - checkbox 24 - gaps to left(56) - right duration ~48 */
    lv_obj_t *t = lv_label_create(row);
    lv_label_set_text(t, track->title);
    lv_label_set_long_mode(t, LV_LABEL_LONG_WRAP);
    lv_obj_set_style_text_font(t, g_cjk_font, 0);
    lv_obj_set_width(t, LV_PCT(57));  /* ~128 px on 240-wide screen */
    lv_obj_set_style_max_height(t, 36, 0);  /* 2 × line_height (18px) */
    lv_obj_align(t, LV_ALIGN_LEFT_MID, 56, 0);
    lv_obj_set_style_text_color(t, lv_color_hex(0x333333), 0);

    /* Duration — hidden when unknown (duration_sec<=0) so an unverified feed
     * value or a corrupt local file doesn't show a wrong "0:00"/"1:05". */
    if (track->duration_sec > 0) {
        char ds[16]; format_duration(track->duration_sec, ds, sizeof(ds));
        lv_obj_t *d = lv_label_create(row);
        lv_label_set_text(d, ds);
        lv_obj_align(d, LV_ALIGN_RIGHT_MID, -8, 0);
        lv_obj_set_style_text_color(d, lv_color_hex(0x999999), 0);
    }

    lv_obj_t *line = lv_obj_create(row);
    lv_obj_set_size(line, LV_PCT(100), 1);
    lv_obj_align(line, LV_ALIGN_BOTTOM_MID, 0, 0);
    lv_obj_set_style_bg_color(line, lv_color_hex(0xEEEEEE), 0);
    lv_obj_set_style_border_width(line, 0, 0);
    return row;
}

static void render_page(ChannelPageCtx *ctx);
static void render_local_list(ChannelPageCtx *ctx);
static void show_loading_and_poll(ChannelPageCtx *ctx);
static void page_poll_cb(lv_timer_t *timer);

static void on_prev_page(lv_event_t *e) {
    ChannelPageCtx *ctx = (ChannelPageCtx *)lv_event_get_user_data(e);
    if (ctx && ctx->cur_page > 0) {
        ctx->cur_page--;
        if (ctx->is_local) {
            const Episode *edge = podcast_model_get_current_channel_episode(&g_podcast_app, 0);
            if (edge) ctx->local_cursor = (podcast_store_cursor_t){edge->storage_order, edge->id, true};
            ctx->local_previous = true;
            render_local_list(ctx); return;
        }
        controller_rss_reparse(ctx->cur_page * EPISODES_PER_PAGE, EPISODES_PER_PAGE);
        show_loading_and_poll(ctx);
    }
}
static void on_next_page(lv_event_t *e) {
    ChannelPageCtx *ctx = (ChannelPageCtx *)lv_event_get_user_data(e);
    if (ctx && ctx->cur_page < ctx->total_pages - 1) {
        ctx->cur_page++;
        if (ctx->is_local) {
            const Episode *edge = podcast_model_get_current_channel_episode(&g_podcast_app, ctx->episode_count - 1);
            if (edge) ctx->local_cursor = (podcast_store_cursor_t){edge->storage_order, edge->id, true};
            ctx->local_previous = false;
            render_local_list(ctx); return;
        }
        controller_rss_reparse(ctx->cur_page * EPISODES_PER_PAGE, EPISODES_PER_PAGE);
        show_loading_and_poll(ctx);
    }
}

/* Import the freshly-fetched page (g_rss_result) into the model and build the
 * visible rows. The model holds ONLY this page's episodes, so per-page RAM stays
 * constant regardless of how many pages (100+) the feed has. */
static void render_page(ChannelPageCtx *ctx) {
    if (!ctx || !lv_obj_is_valid(ctx->list_container)) return;
    PodcastApp *app = &g_podcast_app;
    lv_obj_t *list = ctx->list_container;
    rss_feed_t *rss = g_rss_result();

    if (!rss || rss->episode_count <= 0) return;

    /* Clear old rows + per-page arrays. */
    free(ctx->track_checked); ctx->track_checked = NULL;
    free(ctx->track_cbs);     ctx->track_cbs = NULL;
    ctx->episode_count = 0;
    lv_obj_clean(list);

    int n = rss->episode_count;
    int start = ctx->cur_page * EPISODES_PER_PAGE;

    /* Identity comes from channel + full GUID/URL, independent of page order. */
    Episode *tracks = (Episode *)heap_caps_calloc(n, sizeof(Episode), MALLOC_CAP_SPIRAM);
    if (!tracks) { printf("[ERR] calloc tracks failed\n"); return; }
    for (int i = 0; i < n; i++) {
        Episode *t = &tracks[i];
        rss_episode_t *re = &rss->episodes[i];
        t->id         = re->id;
        t->collection_id = podcast_model_get_channel_by_id(app, ctx->channel_id)->collection_id;
        t->channel_id = ctx->channel_id;
        strncpy(t->title, re->title, sizeof(t->title) - 1);
        strncpy(t->audio_url, re->audio_url, sizeof(t->audio_url) - 1);
        strncpy(t->pub_date, re->pub_date, sizeof(t->pub_date) - 1);
        if (re->duration[0]) {
            char *colon = strchr(re->duration, ':');
            t->duration_sec = colon ? atoi(re->duration) * 60 + atoi(colon + 1) : atoi(re->duration);
        }
    }
    podcast_store_episodes(tracks, n);
    podcast_model_set_current_channel(app,
        podcast_model_get_channel_by_id(app, ctx->channel_id),
        tracks, n);
    app->model->current_channel_total_episodes = rss->total_episodes;

    /* Pagination bookkeeping. */
    int total = rss->total_episodes;
    ctx->total_pages = (total + EPISODES_PER_PAGE - 1) / EPISODES_PER_PAGE;
    if (ctx->total_pages < 1) ctx->total_pages = 1;
    if (ctx->cur_page >= ctx->total_pages) ctx->cur_page = ctx->total_pages - 1;
    if (ctx->cur_page < 0) ctx->cur_page = 0;

    /* Build rows — the model holds only this page, so index is 0..n-1. */
    ctx->track_checked = (bool *)calloc(n, sizeof(bool));
    ctx->track_cbs     = (lv_obj_t **)calloc(n, sizeof(lv_obj_t *));
    for (int i = 0; i < n; i++) {
        const Episode *ep = podcast_model_get_current_channel_episode(app, i);
        if (ep) create_track_row(list, ep, i, start + i + 1, ctx);
    }
    ctx->episode_count = n;

    /* Page label + prev/next state. */
    if (ctx->page_label)
        lv_label_set_text_fmt(ctx->page_label, "%d/%d", ctx->cur_page + 1, ctx->total_pages);
    if (ctx->prev_btn)
        lv_obj_set_style_bg_color(ctx->prev_btn,
            ctx->cur_page > 0 ? lv_color_hex(0x1976D2) : lv_color_hex(0xCCCCCC), 0);
    if (ctx->next_btn)
        lv_obj_set_style_bg_color(ctx->next_btn,
            ctx->cur_page < ctx->total_pages - 1 ? lv_color_hex(0x1976D2) : lv_color_hex(0xCCCCCC), 0);

    if (ctx->sel_label) lv_label_set_text(ctx->sel_label, "0");
    if (ctx->action_bar) lv_obj_add_flag(ctx->action_bar, LV_OBJ_FLAG_HIDDEN);
}

/* Clear the list, show "Loading...", and arm the poll timer that renders the
 * page once the async RSS fetch (already triggered by the caller) completes. */
static void show_loading_and_poll(ChannelPageCtx *ctx) {
    if (!ctx || !lv_obj_is_valid(ctx->list_container)) return;

    free(ctx->track_checked); ctx->track_checked = NULL;
    free(ctx->track_cbs);     ctx->track_cbs = NULL;
    ctx->episode_count = 0;
    lv_obj_clean(ctx->list_container);

    ctx->loading_label = lv_label_create(ctx->list_container);
    lv_label_set_text(ctx->loading_label, tr(STR_LOADING));
    lv_obj_set_width(ctx->loading_label, LV_PCT(100));
    lv_obj_set_style_text_align(ctx->loading_label, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_style_margin_top(ctx->loading_label, 16, 0);
    lv_obj_set_style_text_color(ctx->loading_label, lv_color_hex(0x999999), 0);

    if (ctx->poll_timer) lv_timer_del(ctx->poll_timer);
    ctx->poll_timer = lv_timer_create(page_poll_cb, 300, ctx);
}

static void page_poll_cb(lv_timer_t *timer) {
    ChannelPageCtx *ctx = (ChannelPageCtx *)lv_timer_get_user_data(timer);
    if (!ctx || !lv_obj_is_valid(ctx->list_container)) {
        lv_timer_del(timer); ctx->poll_timer = NULL; return;
    }

    if (!g_rss_done()) return;
    if (!podcast_key_equal(g_rss_channel_id(), ctx->channel_id)) return;

    lv_timer_del(timer); ctx->poll_timer = NULL;
    if (ctx->loading_label) { lv_obj_del(ctx->loading_label); ctx->loading_label = NULL; }

    if (g_rss_ok() && g_rss_result() && g_rss_result()->episode_count > 0) {
        render_page(ctx);
        printf("[INF] Channel: page %d, %d episodes\n",
               ctx->cur_page + 1, g_rss_result()->episode_count); fflush(stdout);
    } else {
        lv_obj_t *empty = lv_label_create(ctx->list_container);
        const char *err = (g_rss_result() && g_rss_result()->error[0])
                          ? g_rss_result()->error
                          : tr(STR_FAILED_LOAD_EPISODES);
        lv_label_set_text(empty, err);
        lv_obj_set_width(empty, LV_PCT(100));
        lv_obj_set_style_text_color(empty, lv_color_hex(0x999999), 0);
        lv_obj_set_style_text_align(empty, LV_TEXT_ALIGN_CENTER, 0);
        lv_obj_set_style_margin_top(empty, 16, 0);
    }
}

static void on_download_clicked(lv_event_t *e) {
    ChannelPageCtx *ctx = (ChannelPageCtx *)lv_event_get_user_data(e);
    if (!ctx) return;

    /* Download tasks persist to the SD card. If the card isn't mounted,
     * task_store_create() fails (its /sdcard JSON write fails) and the task
     * silently never lands in the download-task list — so fail loudly here
     * instead of the misleading "queued" toast. */
    if (!hal_sdcard_is_mounted()) {
        lv_toast_show(tr(STR_NO_SD_CARD), 2500);
        return;
    }

    podcast_key_t cid = ctx->channel_id;
    const Channel *ch = podcast_model_get_channel_by_id(&g_podcast_app, cid);
    const char *ch_name = ch ? ch->title : tr(STR_UNKNOWN);
    int submitted = 0;
    for (int i = 0; i < ctx->episode_count; i++) {
        if (!ctx->track_checked[i] || !ctx->track_cbs[i]) continue;
        lv_obj_t *row = lv_obj_get_parent(ctx->track_cbs[i]);
        podcast_key_t eid = podcast_ui_get_key(row);
        const Episode *ep = podcast_model_get_episode_by_id(&g_podcast_app, eid);
        if (ep && ep->audio_url[0]) {
            podcast_controller_download_episode_ex2(&g_podcast_app, ep->audio_url, ep->title, ch_name, cid, eid, ep->duration_sec, ch->collection_id, ep->pub_date);
            submitted++;
        }
    }
    if (submitted > 0)
        lv_toast_show(tr(STR_DOWNLOAD_QUEUED), 2000);
}

/* Play selected episodes: collect checked episodes, build a queue, and navigate
 * to the player page (where the playlist bottom sheet shows them). */
static void on_play_selected_clicked(lv_event_t *e) {
    ChannelPageCtx *ctx = (ChannelPageCtx *)lv_event_get_user_data(e);
    if (!ctx || ctx->episode_count <= 0) return;

    /* Count checked */
    int n = 0;
    for (int i = 0; i < ctx->episode_count; i++)
        if (ctx->track_checked[i]) n++;
    if (n == 0) return;

    podcast_key_t *ids = malloc(sizeof(*ids) * n);
    if (!ids) return;
    if (!ids) return;
    int wi = 0;
    for (int i = 0; i < ctx->episode_count; i++) {
        if (!ctx->track_checked[i] || !ctx->track_cbs[i]) continue;
        lv_obj_t *row = lv_obj_get_parent(ctx->track_cbs[i]);
        ids[wi++] = podcast_ui_get_key(row);
    }
    if(!podcast_model_set_queue(&g_podcast_app,ids,n)){free(ids);return;}
    player_open_arg_t *arg = malloc(sizeof(player_open_arg_t));
    if (!arg) { free(ids); return; }
    memset(arg, 0, sizeof(*arg));
    arg->episode_id = ids[0];
    free(ids);
    PAGE_NAVIGATE_TO((&g_podcast_app), PAGE_CHANNEL, PAGE_PLAYER, arg);
}

/* ── Local episode delete (gray "Delete" button replaces "Download") ── */

static int count_checked(ChannelPageCtx *ctx) {
    int n = 0;
    for (int i = 0; i < ctx->episode_count; i++)
        if (ctx->track_checked[i] && ctx->track_cbs[i]) n++;
    return n;
}

static void on_confirm_sheet_delete(lv_event_t *e) {
    ChannelPageCtx *ctx = lv_event_get_user_data(e);
    /* The overlay is a child of the page screen; on teardown this fires after
     * channel_ctx_cleanup has freed ctx.  Only null the pointer when the sheet's
     * page is still the live one (backdrop-click / cancel / confirm). */
    if (ctx && s_active_channel_page == ctx) ctx->confirm_sheet = NULL;
}

static void on_delete_cancel(lv_event_t *e) {
    ChannelPageCtx *ctx = lv_event_get_user_data(e);
    if (ctx && ctx->confirm_sheet) {
        lv_bottom_sheet_close(ctx->confirm_sheet);
        ctx->confirm_sheet = NULL;
    }
}

static void on_delete_confirm(lv_event_t *e) {
    ChannelPageCtx *ctx = lv_event_get_user_data(e);
    if (!ctx) return;
    if (ctx->confirm_sheet) {
        lv_bottom_sheet_close(ctx->confirm_sheet);
        ctx->confirm_sheet = NULL;
    }

    /* Re-collect checked episode ids — checkbox state is still valid. */
    int n = count_checked(ctx);
    if (n <= 0) return;
    podcast_key_t cid = ctx->channel_id;

    for (int i = 0; i < ctx->episode_count; i++) {
        if (!ctx->track_checked[i] || !ctx->track_cbs[i]) continue;
        lv_obj_t *row = lv_obj_get_parent(ctx->track_cbs[i]);
        podcast_key_t eid = podcast_ui_get_key(row);
        podcast_controller_delete_episode_local(&g_podcast_app, eid);
    }

    /* Refresh the view. If the channel still has episodes, rebuild its episode
     * list; if every episode was deleted the channel is gone — go back to Local. */
    if (podcast_model_get_channel_for_view(&g_podcast_app, cid, true)) {
        podcast_channel_ref_t *id_ptr = malloc(sizeof(*id_ptr));
        if (!id_ptr) return;
        *id_ptr = (podcast_channel_ref_t){cid, true};
        page_navigator_navigate_to(&g_podcast_app.view->page_nav, &g_podcast_app,
                                   PAGE_CHANNEL, id_ptr);
    } else {
        page_navigator_navigate_to(&g_podcast_app.view->page_nav, &g_podcast_app,
                                   PAGE_LOCAL, NULL);
    }
}

static void on_delete_selected_clicked(lv_event_t *e) {
    ChannelPageCtx *ctx = lv_event_get_user_data(e);
    if (!ctx || ctx->confirm_sheet) return;

    int n = count_checked(ctx);
    if (n <= 0) return;

    /* Build the confirmation message from the selected episode title(s). */
    char msg[512];
    if (n == 1) {
        const char *title = NULL;
        for (int i = 0; i < ctx->episode_count; i++) {
            if (!ctx->track_checked[i] || !ctx->track_cbs[i]) continue;
            lv_obj_t *row = lv_obj_get_parent(ctx->track_cbs[i]);
            podcast_key_t eid = podcast_ui_get_key(row);
            const Episode *ep = podcast_model_get_episode_by_id(&g_podcast_app, eid);
            title = ep ? ep->title : NULL;
            break;
        }
        snprintf(msg, sizeof(msg), tr(STR_DELETE_QUOTED), title ? title : "");
    } else {
        snprintf(msg, sizeof(msg), tr(STR_DELETE_EPISODES), n);
    }

    lv_obj_t *scr = lv_screen_active();
    ctx->confirm_sheet = lv_bottom_sheet_create(scr);
    lv_obj_add_event_cb(ctx->confirm_sheet->overlay, on_confirm_sheet_delete,
                        LV_EVENT_DELETE, ctx);

    lv_obj_t *content = lv_bottom_sheet_get_content(ctx->confirm_sheet);
    lv_obj_set_flex_flow(content, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_all(content, 16, 0);
    lv_obj_set_style_pad_row(content, 12, 0);

    lv_obj_t *label = lv_label_create(content);
    lv_label_set_text(label, msg);
    lv_obj_set_style_text_font(label, g_cjk_font, 0);
    lv_obj_set_style_text_color(label, lv_color_hex(0x333333), 0);

    /* Confirm button */
    lv_obj_t *confirm = lv_button_create(content);
    lv_obj_set_size(confirm, LV_PCT(100), 44);
    lv_obj_set_style_bg_color(confirm, lv_color_hex(0xE53935), 0);
    lv_obj_set_style_radius(confirm, 8, 0);
    lv_obj_set_style_border_width(confirm, 0, 0);
    lv_obj_set_style_shadow_width(confirm, 0, 0);
    lv_obj_add_event_cb(confirm, on_delete_confirm, LV_EVENT_CLICKED, ctx);
    lv_obj_t *cfl = lv_label_create(confirm);
    lv_label_set_text(cfl, tr(STR_CONFIRM));
    lv_obj_set_style_text_color(cfl, lv_color_hex(0xFFFFFF), 0);
    lv_obj_set_style_text_font(cfl, g_cjk_font, 0);
    lv_obj_center(cfl);

    /* Cancel button */
    lv_obj_t *cancel = lv_button_create(content);
    lv_obj_set_size(cancel, LV_PCT(100), 44);
    lv_obj_set_style_bg_color(cancel, lv_color_hex(0xCCCCCC), 0);
    lv_obj_set_style_radius(cancel, 8, 0);
    lv_obj_set_style_border_width(cancel, 0, 0);
    lv_obj_set_style_shadow_width(cancel, 0, 0);
    lv_obj_add_event_cb(cancel, on_delete_cancel, LV_EVENT_CLICKED, ctx);
    lv_obj_t *cl = lv_label_create(cancel);
    lv_label_set_text(cl, tr(STR_CANCEL));
    lv_obj_set_style_text_color(cl, lv_color_hex(0xFFFFFF), 0);
    lv_obj_set_style_text_font(cl, g_cjk_font, 0);
    lv_obj_center(cl);
}

static void on_sheet_delete(lv_event_t *e) {
    /* lv_bottom_sheet's own delete_event_cb already frees the struct.
     * We only need this callback if we had context to clear. */
    (void)e;
}

static void on_info_clicked(lv_event_t *e) {
    ChannelPageCtx *ctx = lv_event_get_user_data(e);
    const Channel *channel = podcast_model_get_channel_by_id(&g_podcast_app, ctx->channel_id);
    if (!channel) return;

    lv_obj_t *scr = lv_screen_active();
    lv_bottom_sheet_t *bs = lv_bottom_sheet_create(scr);
    lv_obj_add_event_cb(bs->overlay, on_sheet_delete, LV_EVENT_DELETE, bs);

    lv_obj_t *content = lv_bottom_sheet_get_content(bs);
    lv_obj_set_flex_flow(content, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_row(content, 8, 0);
    lv_obj_set_style_pad_all(content, 16, 0);

    /* Artist */
    lv_obj_t *artist_label = lv_label_create(content);
    lv_label_set_text(artist_label, channel->artist);
    lv_obj_set_style_text_font(artist_label, g_cjk_font, 0);
    lv_obj_set_style_text_color(artist_label, lv_color_hex(0x333333), 0);

    /* Update time */
    if (channel->upload_time[0]) {
        lv_obj_t *time_label = lv_label_create(content);
        lv_label_set_text(time_label, channel->upload_time);
        lv_obj_set_style_text_font(time_label, g_cjk_font, 0);
        lv_obj_set_style_text_color(time_label, lv_color_hex(0x999999), 0);
    }

    /* Description — full text, wrapped */
    if (channel->description[0]) {
        lv_obj_t *desc_label = lv_label_create(content);
        lv_label_set_text(desc_label, channel->description);
        lv_label_set_long_mode(desc_label, LV_LABEL_LONG_WRAP);
        lv_obj_set_width(desc_label, LV_PCT(100));
        lv_obj_set_style_text_font(desc_label, g_cjk_font, 0);
        lv_obj_set_style_text_color(desc_label, lv_color_hex(0x666666), 0);
    }
}

/* Local rows are a 20-row SQL keyset page. No global Episode array, title
 * matching, filename migration, or per-channel insertion sort. */
static void render_local_list(ChannelPageCtx *ctx) {
    if (!ctx || !lv_obj_is_valid(ctx->list_container)) return;
    Episode *rows = calloc(PODCAST_STORE_PAGE, sizeof(*rows));
    if (!rows) return;
    int count = 0, total = 0;
    if (!podcast_store_local_page(ctx->channel_id, ctx->sort_mode, &ctx->local_cursor, ctx->local_previous, rows, &count, &total)) { free(rows); return; }
    free(ctx->track_checked); free(ctx->track_cbs);
    ctx->track_checked = calloc((size_t)(count ? count : 1), sizeof(bool));
    ctx->track_cbs = calloc((size_t)(count ? count : 1), sizeof(lv_obj_t *));
    if (!ctx->track_checked || !ctx->track_cbs) { free(rows); return; }
    ctx->episode_count = count;
    ctx->total_pages = (total + PODCAST_STORE_PAGE - 1) / PODCAST_STORE_PAGE;
    if (ctx->total_pages < 1) ctx->total_pages = 1;
    lv_obj_clean(ctx->list_container);
    const Channel *channel = podcast_model_get_current_channel(&g_podcast_app);
    podcast_model_set_current_channel(&g_podcast_app, channel, rows, count);
    g_podcast_app.model->current_channel_total_episodes = total;
    for (int i = 0; i < count; ++i) create_track_row(ctx->list_container, &rows[i], i, ctx->cur_page * PODCAST_STORE_PAGE + i + 1, ctx);
    if (ctx->page_label) lv_label_set_text_fmt(ctx->page_label, "%d/%d", ctx->cur_page + 1, ctx->total_pages);
    if (ctx->sel_label) lv_label_set_text(ctx->sel_label, "0");
    if (ctx->action_bar) lv_obj_add_flag(ctx->action_bar, LV_OBJ_FLAG_HIDDEN);
}

/* Sort-options popup — replaces the channel-info "i" button on local channels. */
static void on_sort_sheet_delete(lv_event_t *e) {
    ChannelPageCtx *ctx = lv_event_get_user_data(e);
    /* Same guard as on_confirm_sheet_delete — never touch a freed ctx. */
    if (ctx && s_active_channel_page == ctx) ctx->sort_sheet = NULL;
}

static void on_sort_option_clicked(lv_event_t *e) {
    lv_obj_t *row = lv_event_get_current_target_obj(e);
    ChannelPageCtx *ctx = lv_event_get_user_data(e);
    int mode = (int)(uintptr_t)lv_obj_get_user_data(row);
    if (!ctx) return;
    if (ctx->sort_sheet) { lv_bottom_sheet_close(ctx->sort_sheet); ctx->sort_sheet = NULL; }
    ctx->sort_mode = mode;
    ctx->cur_page = 0;
    ctx->local_cursor.valid = false;
    ctx->local_previous = false;
    render_local_list(ctx);
}

static void on_sort_clicked(lv_event_t *e) {
    ChannelPageCtx *ctx = lv_event_get_user_data(e);
    if (!ctx) return;

    lv_obj_t *scr = lv_screen_active();
    ctx->sort_sheet = lv_bottom_sheet_create(scr);
    lv_obj_add_event_cb(ctx->sort_sheet->overlay, on_sort_sheet_delete, LV_EVENT_DELETE, ctx);
    lv_bottom_sheet_add_header(ctx->sort_sheet, tr(STR_SORT));

    lv_obj_t *content = lv_bottom_sheet_get_content(ctx->sort_sheet);
    lv_obj_set_flex_flow(content, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_all(content, 8, 0);
    lv_obj_set_style_pad_row(content, 4, 0);

    static const int modes[4] = { SORT_ASC, SORT_DESC, SORT_NEWEST, SORT_OLDEST };
    static const int keys[4]  = { STR_SORT_ASC, STR_SORT_DESC, STR_SORT_NEWEST, STR_SORT_OLDEST };
    for (int i = 0; i < 4; i++) {
        lv_obj_t *row = lv_button_create(content);
        lv_obj_set_size(row, LV_PCT(100), 44);
        lv_obj_set_style_bg_color(row, lv_color_hex(0xFFFFFF), 0);
        lv_obj_set_style_border_width(row, 0, 0);
        lv_obj_set_style_shadow_width(row, 0, 0);
        lv_obj_set_style_pad_all(row, 0, 0);

        lv_obj_t *lbl = lv_label_create(row);
        lv_label_set_text(lbl, tr(keys[i]));
        lv_obj_align(lbl, LV_ALIGN_LEFT_MID, 12, 0);
        lv_obj_set_style_text_font(lbl, g_cjk_font, 0);
        lv_obj_set_style_text_color(lbl, lv_color_hex(0x333333), 0);

        if (ctx->sort_mode == modes[i]) {
            lv_obj_t *ok = lv_label_create(row);
            lv_label_set_text(ok, LV_SYMBOL_OK);
            lv_obj_align(ok, LV_ALIGN_RIGHT_MID, -12, 0);
            lv_obj_set_style_text_color(ok, lv_color_hex(0x1976D2), 0);
        }

        lv_obj_set_user_data(row, (void *)(uintptr_t)modes[i]);
        lv_obj_add_event_cb(row, on_sort_option_clicked, LV_EVENT_CLICKED, ctx);
    }
}

/* ── Bottom action bar (selected count | spacer | Download | Play) ──
 * Floating bottom-anchored layer: attached to page.screen, FLOATING, bottom-aligned, floating above the list.
 * (Same structure as build_action_bar in view_download_task.c.) */
static lv_obj_t *build_action_bar(lv_obj_t *parent, ChannelPageCtx *ctx, podcast_key_t channel_id) {
    lv_obj_t *bar = lv_obj_create(parent);
    lv_obj_set_size(bar, LV_PCT(100), 40);
    lv_obj_set_style_border_width(bar, 0, 0);
    lv_obj_set_style_bg_color(bar, lv_color_hex(0xFFFFFF), 0);
    lv_obj_set_style_bg_opa(bar, LV_OPA_90, 0);
    lv_obj_set_style_shadow_width(bar, 20, 0);
    lv_obj_set_style_shadow_color(bar, lv_color_hex(0x000000), 0);
    lv_obj_set_style_shadow_opa(bar, LV_OPA_20, 0);
    lv_obj_set_style_pad_all(bar, 4, 0);
    lv_obj_set_flex_flow(bar, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(bar, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_column(bar, 8, 0);
    lv_obj_set_scrollbar_mode(bar, LV_SCROLLBAR_MODE_OFF);
    lv_obj_add_flag(bar, LV_OBJ_FLAG_FLOATING);
    lv_obj_add_flag(bar, LV_OBJ_FLAG_HIDDEN);
    lv_obj_align(bar, LV_ALIGN_BOTTOM_MID, 0, 0);
    ctx->action_bar = bar;

    /* Selected count */
    ctx->sel_label = lv_label_create(bar);
    lv_obj_set_width(ctx->sel_label, 30);
    lv_label_set_text(ctx->sel_label, "0");
    lv_obj_set_style_text_align(ctx->sel_label, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_style_text_color(ctx->sel_label, lv_color_hex(0x1976D2), 0);

    /* Flexible spacer */
    lv_obj_t *sp = lv_obj_create(bar);
    lv_obj_remove_style_all(sp);
    lv_obj_set_flex_grow(sp, 1);

    /* Download button — swapped for a gray Delete button on a local channel */
    lv_obj_t *da = lv_button_create(bar);
    lv_obj_set_size(da, 80, 28);
    lv_obj_set_style_bg_color(da,
        ctx->is_local ? lv_color_hex(0x9E9E9E) : lv_color_hex(0x4CAF50), 0);
    lv_obj_t *dal = lv_label_create(da);
    lv_label_set_text(dal, ctx->is_local ? tr(STR_DELETE) : tr(STR_DOWNLOAD));
    lv_obj_center(dal);
    lv_obj_set_style_text_color(dal, lv_color_hex(0xFFFFFF), 0);
    lv_obj_add_event_cb(da,
        ctx->is_local ? on_delete_selected_clicked : on_download_clicked,
        LV_EVENT_CLICKED, ctx);

    /* Play button */
    lv_obj_t *pa = lv_button_create(bar);
    lv_obj_set_size(pa, 80, 28);
    lv_obj_set_style_bg_color(pa, lv_color_hex(0x1976D2), 0);
    lv_obj_t *pal = lv_label_create(pa);
    lv_label_set_text(pal, tr(STR_PLAY));
    lv_obj_center(pal);
    lv_obj_set_style_text_color(pal, lv_color_hex(0xFFFFFF), 0);
    lv_obj_add_event_cb(pa, on_play_selected_clicked, LV_EVENT_CLICKED, ctx);

    return bar;
}

static void channel_ctx_cleanup(lv_event_t *e) {
    ChannelPageCtx *ctx = lv_event_get_user_data(e);
    if (!ctx) return;
    /* Clear the singleton before freeing so the sheet DELETE handlers (which
     * run after this, parent-before-child) never touch freed memory. Guarded by
     * `== ctx` so a rebuild that already repointed it to the new page is kept. */
    if (s_active_channel_page == ctx) s_active_channel_page = NULL;
    if (ctx->poll_timer) { lv_timer_del(ctx->poll_timer); ctx->poll_timer = NULL; }
    if (ctx->track_checked) { free(ctx->track_checked); ctx->track_checked = NULL; }
    if (ctx->track_cbs) { free(ctx->track_cbs); ctx->track_cbs = NULL; }
    free(ctx);
}

static lv_obj_t *build_channel_page(struct PodcastApp *app, void *user_data) {
    podcast_key_t channel_id = PODCAST_KEY_NONE;
    bool local_view = false;
    if (user_data) {
        podcast_channel_ref_t *ref = user_data;
        channel_id = ref->channel_id;
        local_view = ref->local_view;
        free(user_data);
    } else {
        /* Popping back restores both the identity and the local/remote intent
         * from the owned current-channel snapshot. */
        const Channel *ch = podcast_model_get_current_channel(app);
        if (ch) {
            channel_id = ch->id;
            local_view = ch->downloaded;
        } else {
            podcast_key_t episode_id = podcast_model_get_current_episode_id(app);
            const Episode *episode = podcast_model_get_episode_by_id(app, episode_id);
            if (episode) channel_id = episode->channel_id;
        }
    }

    const Channel *channel = podcast_model_get_channel_for_view(app, channel_id, local_view);
    if (channel) {
        podcast_model_set_current_channel(app, channel, NULL, 0);
        channel = podcast_model_get_current_channel(app);
    }

    /* Network channel → fetch RSS */
    if (channel && !local_view)
        podcast_controller_fetch_channel_episodes(app, channel_id);
    if (!channel) {
        Page page = lv_page_create(NULL, true, page_navigator_navigate_back, &app->view->page_nav);
        lv_obj_t *l = lv_label_create(page.container);
        lv_label_set_text(l, tr(STR_CHANNEL_NOT_FOUND)); lv_obj_center(l);
        return page.screen;
    }

    Page page = lv_page_create(channel->title, true, page_navigator_navigate_back, &app->view->page_nav);
    lv_obj_set_style_bg_color(page.screen, lv_color_hex(0xF0F0F0), 0);

    ChannelPageCtx *ctx = (ChannelPageCtx *)calloc(1, sizeof(ChannelPageCtx));
    ctx->channel_id = channel_id;
    ctx->cur_page = 0;
    ctx->total_pages = 1;
    ctx->is_local = local_view;
    s_active_channel_page = ctx;
    lv_obj_add_event_cb(page.screen, channel_ctx_cleanup, LV_EVENT_DELETE, ctx);

    /* Right header slot — the local (downloaded) channel gets a sort button in
     * place of the channel-info "i" icon; network channels keep the info sheet. */
    if (page.header_right) {
        if (ctx->is_local) {
            lv_obj_set_width(page.header_right, 48);
            lv_obj_t *sort_btn = lv_button_create(page.header_right);
            lv_obj_set_size(sort_btn, 48, 24);
            lv_obj_set_style_bg_opa(sort_btn, LV_OPA_TRANSP, 0);
            lv_obj_set_style_border_width(sort_btn, 0, 0);
            lv_obj_set_style_shadow_width(sort_btn, 0, 0);
            lv_obj_set_style_pad_all(sort_btn, 0, 0);
            lv_obj_add_event_cb(sort_btn, on_sort_clicked, LV_EVENT_CLICKED, ctx);
            lv_obj_t *sort_label = lv_label_create(sort_btn);
            lv_label_set_text(sort_label, tr(STR_SORT));
            lv_obj_center(sort_label);
            lv_obj_set_style_text_font(sort_label, g_cjk_font, 0);
            lv_obj_set_style_text_color(sort_label, lv_color_hex(0x1976D2), 0);
        } else {
            lv_obj_t *info_btn = lv_button_create(page.header_right);
            lv_obj_set_size(info_btn, 24, 24);
            lv_obj_set_style_bg_opa(info_btn, LV_OPA_TRANSP, 0);
            lv_obj_set_style_border_width(info_btn, 0, 0);
            lv_obj_set_style_shadow_width(info_btn, 0, 0);
            lv_obj_set_style_pad_all(info_btn, 0, 0);
            lv_obj_add_event_cb(info_btn, on_info_clicked, LV_EVENT_CLICKED, ctx);
            lv_obj_t *info_img = lv_image_create(info_btn);
            lv_image_set_src(info_img, &ic_info);
            lv_obj_center(info_img);
            lv_obj_set_style_img_recolor(info_img, lv_color_hex(0x666666), 0);
            lv_obj_set_style_img_recolor_opa(info_img, LV_OPA_COVER, 0);
        }
    }

    /* ── Episode list header ── */
    lv_obj_t *lh = lv_obj_create(page.container);
    lv_obj_set_size(lh, LV_PCT(100), 28);
    lv_obj_set_style_border_width(lh, 0, 0);
    lv_obj_set_style_bg_color(lh, lv_color_hex(0xFAFAFA), 0);
    lv_obj_set_style_pad_all(lh, 0, 0);

    lv_obj_t *sw = lv_switch_create(lh);
    lv_obj_set_size(sw, 40, 22);
    lv_obj_align(sw, LV_ALIGN_LEFT_MID, 4, 0);
    lv_obj_add_event_cb(sw, on_select_all_switch, LV_EVENT_VALUE_CHANGED, ctx);

    lv_obj_t *sw_label = lv_label_create(lh);
    lv_label_set_text(sw_label, tr(STR_ALL));
    lv_obj_align(sw_label, LV_ALIGN_LEFT_MID, 48, 0);
    lv_obj_set_style_text_font(sw_label, g_cjk_font, 0);
    lv_obj_set_style_text_color(sw_label, lv_color_hex(0x666666), 0);

    /* Page nav: < X/N > */
    ctx->prev_btn = lv_button_create(lh);
    lv_obj_set_size(ctx->prev_btn, 28, 22);
    lv_obj_align(ctx->prev_btn, LV_ALIGN_RIGHT_MID, -110, 0);
    lv_obj_set_style_pad_all(ctx->prev_btn, 0, 0);
    lv_obj_set_style_bg_opa(ctx->prev_btn, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(ctx->prev_btn, 0, 0);
    lv_obj_set_style_shadow_width(ctx->prev_btn, 0, 0);
    lv_obj_t *pt = lv_label_create(ctx->prev_btn);
    lv_label_set_text(pt, "<"); lv_obj_center(pt);
    lv_obj_set_style_text_color(pt, lv_color_hex(0x1976D2), 0);
    lv_obj_set_style_text_font(pt, g_cjk_font, 0);

    ctx->page_label = lv_label_create(lh);
    lv_label_set_text(ctx->page_label, "1/1");
    lv_obj_align(ctx->page_label, LV_ALIGN_RIGHT_MID, -78, 0);
    lv_obj_set_style_text_color(ctx->page_label, lv_color_hex(0x666666), 0);
    lv_obj_set_style_text_font(ctx->page_label, g_cjk_font, 0);

    ctx->next_btn = lv_button_create(lh);
    lv_obj_set_size(ctx->next_btn, 28, 22);
    lv_obj_align(ctx->next_btn, LV_ALIGN_RIGHT_MID, -48, 0);
    lv_obj_set_style_pad_all(ctx->next_btn, 0, 0);
    lv_obj_set_style_bg_opa(ctx->next_btn, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(ctx->next_btn, 0, 0);
    lv_obj_set_style_shadow_width(ctx->next_btn, 0, 0);
    lv_obj_t *nt = lv_label_create(ctx->next_btn);
    lv_label_set_text(nt, ">"); lv_obj_center(nt);
    lv_obj_set_style_text_color(nt, lv_color_hex(0x1976D2), 0);
    lv_obj_set_style_text_font(nt, g_cjk_font, 0);
    lv_obj_add_event_cb(ctx->prev_btn, on_prev_page, LV_EVENT_CLICKED, ctx);
    lv_obj_add_event_cb(ctx->next_btn, on_next_page, LV_EVENT_CLICKED, ctx);

    /* ── Episode list container ── */
    lv_obj_t *list = lv_obj_create(page.container);
    lv_obj_set_width(list, LV_PCT(100));
    lv_obj_set_flex_grow(list, 1);
    lv_obj_set_style_border_width(list, 0, 0);
    lv_obj_set_style_bg_color(list, lv_color_hex(0xFFFFFF), 0);
    lv_obj_set_style_pad_all(list, 0, 0);
    lv_obj_set_style_pad_row(list, 2, 0);
    lv_obj_set_flex_flow(list, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_scroll_dir(list, LV_DIR_VER);
    lv_obj_set_scrollbar_mode(list, LV_SCROLLBAR_MODE_OFF);
    /* Track the last scroll time so a scroll-stopping tap isn't taken for a click. */
    lv_obj_add_event_cb(list, on_list_scrolled, LV_EVENT_SCROLL, NULL);
    ctx->list_container = list;

    /* ── Bottom action bar (floating over list) ── */
    build_action_bar(page.screen, ctx, channel_id);

    /* ── Build episode list ── */
    if (local_view) {
        ctx->sort_mode = SORT_ASC;   /* default: ascending = network feed order */
        render_local_list(ctx);
    } else {
        /* Network channel — async fetch page 0 (already triggered above), then
         * show loading and poll for the result. */
        ctx->cur_page = 0;
        ctx->total_pages = 1;
        show_loading_and_poll(ctx);
    }

    printf("[INF] Channel page: %s\n", channel->title); fflush(stdout);
    return page.screen;
}

void podcast_view_album_init_registry(struct PodcastApp *app) {
    PAGE_REGISTE(app, PAGE_CHANNEL, build_channel_page);
}
