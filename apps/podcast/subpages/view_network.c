/**
 * @file view_network.c
 * @brief Network page — async network loading, Loading animation → content/error/offline
 *
 * Flow: open page → Loading animation → timer polls the model
 *       → data ready: show content
 *       → timeout: show error + retry button
 *       → offline: show offline hint + local link
 */
#include <stdio.h>
#include "../ui_identity.h"

#include <stdlib.h>
#include <string.h>
#include "view_network.h"
#include "view_tab_bar.h"
#include "../view.h"
#include "../app.h"
#include "../model.h"
#include "../controller.h"
#include "../hal.h"
#include "lv_page.h"
#include "../lv_channel_card.h"
#include "launcher.h"
#include "app_manager.h"
#include "lang.h"
#include "app_event.h"

extern PodcastApp g_podcast_app;
extern const lv_image_dsc_t ic_forward_media;

/* Fetch timeout (ms), easy to adjust later */
#define NETWORK_FETCH_TIMEOUT_MS 30000
/* Loading animation refresh interval (ms) */
#define LOADING_ANIM_INTERVAL_MS 400

#define CAT_ALL  (-1)   /* dropdown index for "All" */

typedef struct {
    lv_obj_t* dropdown;
    lv_obj_t* content;      /* single scrollable content area */
    int       active_cat;   /* CAT_ALL or 0..CHANNEL_CATEGORY_COUNT-1 */
    lv_timer_t* build_timer; /* chunked card-build timer (owned by this ctx) */
} NetworkPageCtx;

/* ── Page state ────────────────────────────────────────────────────────── */
typedef enum {
    NP_STATE_LOADING,   // Loading animation running
    NP_STATE_ONLINE,    // content ready
    NP_STATE_OFFLINE,   // no network
    NP_STATE_ERROR,     // backend error
} NetworkPageState;

typedef struct {
    NetworkPageState state;
    lv_obj_t*        container;       // parent container
    lv_obj_t*        loading_label;   // "Loading." text
    lv_timer_t*      anim_timer;      // loading-animation timer
    lv_timer_t*      timeout_timer;   // timeout timer
    lv_timer_t*      poll_timer;      // model-polling timer
    NetworkPageCtx*  ctx;             // online-content context
    bool              content_built;  // whether content has been built
    int               dot_count;      // loading-animation dot count
    int               dot_dir;        // loading-animation direction
} NetworkPage;

/* Active network page — the artwork-ready event refreshes it in place. */
static NetworkPage *s_active_net_page = NULL;
static bool         s_net_evt_registered = false;

/* Forward declarations — referenced in timer callbacks */
static void stop_all_timers(NetworkPage* np);
static void cancel_build_timer(NetworkPageCtx* ctx);
static lv_obj_t* build_loading(lv_obj_t* parent);
static void build_online_content(NetworkPageCtx* ctx, lv_obj_t* parent);
static void build_error(lv_obj_t* parent, const char* msg, NetworkPage* np);
static void on_card_clicked(lv_event_t* e);
static void on_card_pressed(lv_event_t* e);
static void on_list_scrolled(lv_event_t* e);

/* ── Fetch trigger (one-shot timer) — calls blocking HTTP fetch ───────── */

static void fetch_chart_trigger_cb(lv_timer_t* timer) {
    (void)timer;
    printf("[INF] Network page: starting chart fetch...\n"); fflush(stdout);
    podcast_controller_fetch_chart(&g_podcast_app);
    lv_timer_del(timer);
}

/* ── WiFi offline UI — "No network" + Open Settings button ─────────────── */

static void deferred_open_settings(lv_timer_t* timer) {
    if (app_manager_is_app_running()) return;
    launcher_open_app("Settings");
    lv_timer_del(timer);
}

static void on_open_settings_clicked(lv_event_t* e) {
    (void)e;
    /* Close Podcast app, then open Settings (deferred to avoid use-after-free) */
    app_manager_delete();
    lv_timer_create(deferred_open_settings, 300, NULL);
}

static void build_wifi_offline(lv_obj_t* parent, NetworkPage* np) {
    (void)np;
    lv_obj_t* label = lv_label_create(parent);
    lv_label_set_text(label, tr(STR_NO_NETWORK));
    lv_obj_set_style_text_color(label, lv_color_hex(0x666666), 0);
    lv_obj_set_style_text_font(label, g_cjk_font, 0);
    /* FLOATING detaches it from page.container's flex so lv_obj_align centering works */
    lv_obj_add_flag(label, LV_OBJ_FLAG_FLOATING);
    lv_obj_set_size(label, LV_PCT(100), LV_SIZE_CONTENT);
    lv_label_set_long_mode(label, LV_LABEL_LONG_WRAP);
    lv_obj_set_style_text_align(label, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_align(label, LV_ALIGN_CENTER, 0, -30);

    /* Open Settings button */
    lv_obj_t* btn = lv_button_create(parent);
    lv_obj_add_flag(btn, LV_OBJ_FLAG_FLOATING);
    lv_obj_set_size(btn, 160, 40);
    lv_obj_set_style_bg_color(btn, lv_color_hex(0x1976D2), 0);
    lv_obj_set_style_border_width(btn, 0, 0);
    lv_obj_set_style_radius(btn, 8, 0);
    lv_obj_add_event_cb(btn, on_open_settings_clicked, LV_EVENT_CLICKED, NULL);
    lv_obj_align(btn, LV_ALIGN_CENTER, 0, 24);

    lv_obj_t* btn_label = lv_label_create(btn);
    lv_label_set_text(btn_label, tr(STR_OPEN_SETTINGS));
    lv_obj_set_style_text_color(btn_label, lv_color_hex(0xFFFFFF), 0);
    lv_obj_set_style_text_font(btn_label, g_cjk_font, 0);
    lv_obj_center(btn_label);
}

static void on_page_delete(lv_event_t* e) {
    NetworkPage* np = lv_event_get_user_data(e);
    if (!np) return;
    stop_all_timers(np);
    if (np->ctx) {
        /* Write the list scroll position + selected category back to the model
         * before page teardown, so returning restores them. */
        PodcastModel *m = g_podcast_app.model;
        if (m && np->ctx->content && lv_obj_is_valid(np->ctx->content)) {
            m->network_scroll_y  = lv_obj_get_scroll_y(np->ctx->content);
            m->network_tab_index = (np->ctx->active_cat == CAT_ALL)
                                   ? 0 : (np->ctx->active_cat + 1);
        }
        cancel_build_timer(np->ctx);
        free(np->ctx); np->ctx = NULL;
    }
    if (s_active_net_page == np) s_active_net_page = NULL;
    free(np);
    printf("[INF] Network page timers stopped\n"); fflush(stdout);
}

/* Page-level async callback: simulates a delayed backend response */
static void stop_all_timers(NetworkPage* np) {
    if (np->anim_timer)    { lv_timer_del(np->anim_timer);    np->anim_timer = NULL; }
    if (np->timeout_timer) { lv_timer_del(np->timeout_timer); np->timeout_timer = NULL; }
    if (np->poll_timer)    { lv_timer_del(np->poll_timer);    np->poll_timer = NULL; }
}

/* ── Loading animation: dots cycle 1→3→1 ──────────────────────────────── */

static void loading_anim_cb(lv_timer_t* timer) {
    NetworkPage* np = lv_timer_get_user_data(timer);
    if (!np || !np->loading_label) return;

    np->dot_count += np->dot_dir;
    if (np->dot_count >= 3) { np->dot_count = 3; np->dot_dir = -1; }
    if (np->dot_count <= 1) { np->dot_count = 1; np->dot_dir =  1; }

    char buf[16];
    snprintf(buf, sizeof(buf), "%s%.*s", tr(STR_LOADING), np->dot_count, "...");
    lv_label_set_text(np->loading_label, buf);
}

/* ── Timeout / poll checks ────────────────────────────────────────────── */

static void fetch_timeout_cb(lv_timer_t* timer) {
    NetworkPage* np = lv_timer_get_user_data(timer);
    if (!np || np->content_built) return;

    net_state_t st = podcast_model_get_net_state(&g_podcast_app);
    if (st == NET_STATE_READY) return;

    /* Timeout → show error */
    np->state = NP_STATE_ERROR;
    stop_all_timers(np);
    lv_obj_clean(np->container);
    build_error(np->container, tr(STR_REQUEST_TIMED_OUT), np);
    np->content_built = true;
}

/* Poll the model state + detect WiFi reconnection */
static void poll_ready_cb(lv_timer_t* timer) {
    NetworkPage* np = lv_timer_get_user_data(timer);
    if (!np || np->content_built) {
        lv_timer_del(timer);
        if (np) np->poll_timer = NULL;  /* prevent double-free in stop_all_timers */
        return;
    }

    net_state_t st = podcast_model_get_net_state(&g_podcast_app);

    if (st == NET_STATE_READY) {
        stop_all_timers(np);
        np->state = NP_STATE_ONLINE;

        /* Data ready → build content */
        lv_obj_clean(np->container);
        NetworkPageCtx* ctx = malloc(sizeof(NetworkPageCtx));
        memset(ctx, 0, sizeof(NetworkPageCtx));
        np->ctx = ctx;
        build_online_content(ctx, np->container);
        np->content_built = true;
        printf("[INF] Network page built (online) container=%p screen=%p active_screen=%p\n",
               (void*)np->container, (void*)lv_obj_get_screen(np->container),
               (void*)lv_screen_active()); fflush(stdout);
        return;
    }

    if (st == NET_STATE_ERROR && np->state == NP_STATE_LOADING) {
        /* Fetch completed with error */
        stop_all_timers(np);
        np->state = NP_STATE_ERROR;
        lv_obj_clean(np->container);
        const char* err = podcast_model_get_net_error(&g_podcast_app);
        build_error(np->container, err ? err : tr(STR_FAILED_TO_LOAD_CONTENT), np);
        np->content_built = true;
        printf("[INF] Network page built (error)\n"); fflush(stdout);
        return;
    }

    /* WiFi reconnection detection: user went to Settings, connected WiFi, came back */
    if ((np->state == NP_STATE_OFFLINE || np->state == NP_STATE_ERROR)
        && hal_wifi_is_connected()) {
        stop_all_timers(np);
        np->state = NP_STATE_LOADING;
        lv_obj_clean(np->container);
        np->loading_label = build_loading(np->container);
        np->dot_count = 1; np->dot_dir = 1;
        np->anim_timer    = lv_timer_create(loading_anim_cb, LOADING_ANIM_INTERVAL_MS, np);
        np->timeout_timer = lv_timer_create(fetch_timeout_cb, NETWORK_FETCH_TIMEOUT_MS, np);
        np->poll_timer    = lv_timer_create(poll_ready_cb, 200, np);
        lv_timer_create(fetch_chart_trigger_cb, 100, np);
        printf("[INF] Network page: WiFi reconnected, fetching chart\n"); fflush(stdout);
    }
}

/* ── Loading view ─────────────────────────────────────────────────────── */

static lv_obj_t* build_loading(lv_obj_t* parent) {
    lv_obj_t* label = lv_label_create(parent);
    lv_label_set_text(label, tr(STR_LOADING));
    lv_obj_set_style_text_color(label, lv_color_hex(0x999999), 0);
    lv_obj_set_style_text_font(label, g_cjk_font, 0);
    lv_obj_set_width(label, LV_PCT(100));
    lv_obj_set_style_text_align(label, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_style_margin_top(label, 16, 0);

    return label;
}

/* ── Chunked card creation to avoid watchdog ──────────────────────────────── */

#define CARDS_PER_TICK 6  /* create this many cards per LVGL tick */

typedef struct {
    NetworkPageCtx *ctx;      /* owning ctx — cleared when the timer is torn down */
    lv_obj_t      *row;
    const Channel **albums;
    int             count;
    int             card_h;
    int             next;     /* next index to create */
    int             restore_y; /* scroll_y to restore once the last chunk is built */
} card_build_ctx_t;

static void build_card_chunk_cb(lv_timer_t *timer) {
    card_build_ctx_t *bc = (card_build_ctx_t *)lv_timer_get_user_data(timer);
    if (!bc || !bc->row || !lv_obj_is_valid(bc->row)) {
        if (bc) {
            if (bc->ctx) bc->ctx->build_timer = NULL;
            if (bc->albums) free((void *)bc->albums);
            free(bc);
        }
        lv_timer_del(timer);
        return;
    }

    int end = bc->next + CARDS_PER_TICK;
    if (end > bc->count) end = bc->count;

    for (int i = bc->next; i < end; i++) {
        lv_obj_t *card = lv_channel_card_create(bc->row, bc->albums[i]);
        lv_obj_add_event_cb(card, on_card_clicked, LV_EVENT_SHORT_CLICKED, NULL);
        lv_obj_add_event_cb(card, on_card_pressed, LV_EVENT_PRESSED, NULL);
    }
    bc->next = end;

    if (bc->next >= bc->count) {
        if (bc->restore_y > 0) {
            lv_obj_update_layout(bc->row);
            lv_obj_scroll_to_y(bc->row, bc->restore_y, LV_ANIM_OFF);
            /* Restore visibility once scrolled into place (hidden via opa during chunked build; see refresh_list) */
            lv_obj_set_style_opa(bc->row, LV_OPA_COVER, 0);
        }
        if (bc->ctx) bc->ctx->build_timer = NULL;
        free((void *)bc->albums);
        free(bc);
        lv_timer_del(timer);
    }
}

/* Cancel a pending chunked card-build, releasing its batch.  Called before a
 * list is rebuilt in place and when the page is deleted, so a timer never
 * outlives the page (and its `row`) it was building into. */
static void cancel_build_timer(NetworkPageCtx *ctx) {
    if (!ctx || !ctx->build_timer) return;
    card_build_ctx_t *bc = (card_build_ctx_t *)lv_timer_get_user_data(ctx->build_timer);
    lv_timer_del(ctx->build_timer);
    ctx->build_timer = NULL;
    if (bc) {
        if (bc->ctx) bc->ctx->build_timer = NULL;
        if (bc->albums) free((void *)bc->albums);
        free(bc);
    }
}

static void refresh_list(NetworkPageCtx* ctx, int cat, int restore_y) {
    lv_obj_t* page = ctx->content;
    if (!page) return;

    /* A previous chunked build may still be in flight; drop it so it can't
     * touch `page` after we clean/rebuild it below. */
    cancel_build_timer(ctx);
    lv_obj_clean(page);

    int total = 0;
    const Channel **albums = NULL;

    if (cat == CAT_ALL) {
        /* Collect all channels across categories */
        for (int c = 0; c < CHANNEL_CATEGORY_COUNT; c++) {
            int n = 0;
            const Channel **a = podcast_model_get_network_page(&g_podcast_app,
                (channel_category_t)c, 0, NETWORK_PAGE_SIZE, &n);
            if (n > 0) {
                albums = (const Channel **)realloc(albums,
                            (total + n) * sizeof(Channel *));
                memcpy(albums + total, a, n * sizeof(Channel *));
                total += n;
            }
            free((void *)a);  /* get_network_page returns a freshly copied array */
        }
    } else {
        albums = podcast_model_get_network_page(&g_podcast_app,
            (channel_category_t)cat, 0, NETWORK_PAGE_SIZE, &total);
    }

    printf("[refresh] cat=%d count=%d\n", cat, total); fflush(stdout);

    lv_obj_set_style_pad_top(page, CARD_PAD, 0);
    lv_obj_set_style_pad_left(page, 8, 0);
    lv_obj_set_style_pad_row(page, CARD_PAD, 0);
    lv_obj_set_style_bg_color(page, lv_color_hex(0xF5F5F5), 0);
    lv_obj_set_flex_flow(page, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_scroll_dir(page, LV_DIR_VER);
    lv_obj_set_scrollbar_mode(page, LV_SCROLLBAR_MODE_OFF);
    lv_obj_add_flag(page, LV_OBJ_FLAG_SCROLL_MOMENTUM);

    if (total == 0) { free(albums); return; }

    /* When restoring scroll, hide the list via opa during the chunked build to
     * avoid a "flash at the top then jump" transition. LV_OBJ_FLAG_HIDDEN won't
     * work: objects with that flag are skipped by layout (lv_obj_pos.c), so the
     * scrollable range of lv_obj_scroll_to_y is computed as 0. opa doesn't
     * affect layout. */
    lv_obj_set_style_opa(page, restore_y > 0 ? LV_OPA_TRANSP : LV_OPA_COVER, 0);

    card_build_ctx_t *bc = (card_build_ctx_t *)calloc(1, sizeof(card_build_ctx_t));
    bc->ctx    = ctx;
    bc->row    = page;
    bc->albums = albums;
    bc->count  = total;
    bc->restore_y = restore_y;
    ctx->build_timer = lv_timer_create(build_card_chunk_cb, 1, bc);
}

/* ── Artwork ready → rebuild the list so cached JPEGs show ───────────── */

static void on_artwork_ready(app_event_t event, const void *data) {
    (void)data;
    if (event != APP_EVENT_ARTWORK_READY) return;
    /* Only act while the podcast app is actually running — the listener is
     * registered once and the app global is memset on stop, so guard against a
     * late/queued event firing after teardown. */
    if (!g_podcast_app.model || !g_podcast_app.view) return;
    NetworkPage *np = s_active_net_page;
    if (!np || !np->content_built || np->state != NP_STATE_ONLINE) return;
    if (!lv_obj_is_valid(np->container)) return;
    NetworkPageCtx *ctx = np->ctx;
    if (!ctx || !ctx->content) return;
    refresh_list(ctx, ctx->active_cat, 0);
}

static void on_dropdown_changed(lv_event_t* e) {
    NetworkPageCtx* ctx = lv_event_get_user_data(e);
    uint32_t sel = lv_dropdown_get_selected(lv_event_get_current_target_obj(e));
    ctx->active_cat = (sel == 0) ? CAT_ALL : (int)(sel - 1);

    /* Filter the already-loaded channel list by the selected category. */
    refresh_list(ctx, ctx->active_cat, 0);
}

static void on_search_bar_clicked(lv_event_t* e) {
    (void)e;
    PAGE_NAVIGATE_TO((&g_podcast_app), PAGE_NETWORK, PAGE_SEARCH, NULL);
}

static void build_online_content(NetworkPageCtx* ctx, lv_obj_t* parent) {
    /* Top bar: [search flex] --gap-- [dropdown 35%] = 95% wide */
    lv_obj_t *top_bar = lv_obj_create(parent);
    lv_obj_set_size(top_bar, LV_PCT(95), LV_SIZE_CONTENT);
    lv_obj_set_flex_flow(top_bar, LV_FLEX_FLOW_ROW);
    lv_obj_set_style_pad_all(top_bar, 0, 0);
    lv_obj_set_style_pad_left(top_bar, 8, 0);
    lv_obj_set_style_pad_column(top_bar, 6, 0);
    lv_obj_set_style_border_width(top_bar, 0, 0);
    lv_obj_set_style_bg_opa(top_bar, LV_OPA_TRANSP, 0);
    lv_obj_set_scrollbar_mode(top_bar, LV_SCROLLBAR_MODE_OFF);

    /* Search bar — matches dropdown */
    lv_obj_t *search_btn = lv_button_create(top_bar);
    lv_obj_set_flex_grow(search_btn, 1);
    lv_obj_set_height(search_btn, 32);
    lv_obj_set_style_bg_color(search_btn, lv_color_hex(0xFFFFFF), 0);
    lv_obj_set_style_border_width(search_btn, 2, 0);
    lv_obj_set_style_border_color(search_btn, lv_color_hex(0xCCCCCC), 0);
    lv_obj_set_style_border_opa(search_btn, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(search_btn, 6, 0);
    lv_obj_set_style_shadow_width(search_btn, 0, 0);
    lv_obj_add_event_cb(search_btn, on_search_bar_clicked, LV_EVENT_CLICKED, NULL);
    lv_obj_t *search_lbl = lv_label_create(search_btn);
    lv_label_set_text(search_lbl, tr(STR_SEARCH_PLACEHOLDER));
    lv_obj_set_style_text_color(search_lbl, lv_color_hex(0x999999), 0);
    lv_obj_align(search_lbl, LV_ALIGN_LEFT_MID, 8, 0);

    /* Category dropdown */
    ctx->dropdown = lv_dropdown_create(top_bar);
    lv_dropdown_set_options(ctx->dropdown, tr(STR_CATEGORY_OPTIONS));
    lv_obj_set_style_text_font(ctx->dropdown, g_cjk_font, 0);
    lv_obj_set_width(ctx->dropdown, LV_PCT(35));
    lv_obj_set_height(ctx->dropdown, 32);
    lv_obj_set_style_border_width(ctx->dropdown, 2, 0);
    lv_obj_set_style_border_color(ctx->dropdown, lv_color_hex(0xCCCCCC), 0);
    lv_obj_set_style_border_opa(ctx->dropdown, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(ctx->dropdown, 6, 0);
    lv_obj_set_style_pad_hor(ctx->dropdown, 8, 0);
    lv_obj_add_event_cb(ctx->dropdown, on_dropdown_changed,
                        LV_EVENT_VALUE_CHANGED, ctx);

    /* Prevent dropdown list from extending past the right edge */
    lv_obj_t *dd_list = lv_dropdown_get_list(ctx->dropdown);
    lv_obj_set_width(dd_list, lv_pct(55));
    lv_obj_set_style_pad_hor(dd_list, 6, 0);
    lv_obj_set_style_text_font(dd_list, g_cjk_font, 0);

    /* Content area — scrollable card list */
    ctx->content = lv_obj_create(parent);
    lv_obj_set_size(ctx->content, LV_PCT(100), LV_PCT(100));
    lv_obj_set_flex_grow(ctx->content, 1);
    /* Track the last scroll time so a momentum-stop tap isn't taken for a click. */
    lv_obj_add_event_cb(ctx->content, on_list_scrolled, LV_EVENT_SCROLL, NULL);

    /* Restore the last category and scroll position (kept within the session) */
    PodcastModel *m = g_podcast_app.model;
    int tab_index = m ? m->network_tab_index : 0;
    if (tab_index < 0 || tab_index > CHANNEL_CATEGORY_COUNT) tab_index = 0;
    ctx->active_cat = (tab_index == 0) ? CAT_ALL : (tab_index - 1);
    lv_dropdown_set_selected(ctx->dropdown, tab_index);
    refresh_list(ctx, ctx->active_cat, m ? m->network_scroll_y : 0);
}

/* ── Search / local link ───────────────────────────────────────────────── */

static void on_forward_clicked(lv_event_t* e) {
    NetworkPage* np = (NetworkPage*)lv_event_get_user_data(e);
    NetworkPageCtx* ctx = np ? np->ctx : NULL;
    if (!ctx || ctx->active_cat == CAT_ALL) return;

    channel_category_t cat = (channel_category_t)ctx->active_cat;
    int total = podcast_model_get_network_total(&g_podcast_app, cat);
    int shown = podcast_model_get_network_shown(&g_podcast_app, cat);

    int offset = shown + NETWORK_PAGE_SIZE;
    if (offset >= total) offset = 0;
    g_podcast_app.model->network_channels_shown[cat] = offset;

    fprintf(stderr, "[FWD] cat=%d total=%d offset=%d\n", cat, total, offset);
    refresh_list(ctx, cat, 0);
}

/* ── Click handling ───────────────────────────────────────────────────── */

/* Minimum press→release travel (px) below which a release counts as a tap.
 * Below this a slow drag near the scroll edge never starts a scroll, so LVGL
 * still reports SHORT_CLICKED; the distance guard suppresses it. */
#define CLICK_SLOP_PX       10
/* A tap landing this soon after the list last scrolled is a momentum-stop
 * tap (user taps to halt a fling), not a selection. */
#define SCROLL_STOP_TAP_MS  300

static uint32_t   s_last_scroll_ms = 0;  /* lv_tick_get() of the last scroll */
static lv_point_t s_press_pt = { 0, 0 }; /* press origin, for the slop guard */

static void on_list_scrolled(lv_event_t* e) {
    (void)e;
    s_last_scroll_ms = lv_tick_get();
}

static void on_card_pressed(lv_event_t* e) {
    (void)e;
    lv_indev_t *indev = lv_indev_active();
    if (indev) lv_indev_get_point(indev, &s_press_pt);
}

static void on_card_clicked(lv_event_t* e) {
    lv_obj_t* card = lv_event_get_current_target_obj(e);

    lv_indev_t *indev = lv_indev_active();
    if (indev) {
        /* A swipe must not fire the tap handler. At the scroll edge LVGL can't
         * start a scroll (scroll_obj stays NULL), so the release is still
         * reported as SHORT_CLICKED; gesture_dir disambiguates a flick, and
         * press_moved catches any meaningful pointer movement during the press. */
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

    /* Suppress a tap used to stop a momentum scroll (see SCROLL_STOP_TAP_MS). */
    if (lv_tick_elaps(s_last_scroll_ms) < SCROLL_STOP_TAP_MS)
        return;

    podcast_key_t channel_id = podcast_ui_get_key(card);
    printf("[INF] Card clicked, channel_id=%s\n", channel_id.text); fflush(stdout);
    podcast_channel_ref_t *id_ptr = malloc(sizeof(*id_ptr));
    if (!id_ptr) return;
    *id_ptr = (podcast_channel_ref_t){channel_id, false};
    PAGE_NAVIGATE_TO((&g_podcast_app), PAGE_NETWORK, PAGE_CHANNEL, id_ptr);
}

#define FAB_SIZE  40
#define FAB_MARGIN_RIGHT 12

static void create_forward_fab(lv_obj_t* screen, NetworkPage* np) {
    lv_obj_t* fab = lv_button_create(screen);
    lv_obj_set_size(fab, FAB_SIZE, FAB_SIZE);
    lv_obj_set_style_radius(fab, FAB_SIZE / 2, 0);
    lv_obj_set_style_bg_color(fab, lv_color_hex(0x1976D2), 0);
    lv_obj_set_style_border_width(fab, 0, 0);
    lv_obj_set_style_shadow_width(fab, 20, 0);
    lv_obj_set_style_shadow_color(fab, lv_color_hex(0x000000), 0);
    lv_obj_set_style_shadow_opa(fab, LV_OPA_30, 0);
    lv_obj_add_flag(fab, LV_OBJ_FLAG_FLOATING);
    lv_obj_add_event_cb(fab, on_forward_clicked, LV_EVENT_CLICKED, np);
    lv_obj_align(fab, LV_ALIGN_BOTTOM_RIGHT, -FAB_MARGIN_RIGHT, -96);

    lv_obj_t* img = lv_image_create(fab);
    lv_image_set_src(img, &ic_forward_media);
    lv_obj_center(img);
    lv_obj_set_style_img_recolor(img, lv_color_hex(0xFFFFFF), 0);
    lv_obj_set_style_img_recolor_opa(img, LV_OPA_COVER, 0);
}

/* ── Error page: error message + retry button ─────────────────────────── */

static void on_retry_clicked(lv_event_t* e) {
    NetworkPage* np = lv_event_get_user_data(e);
    if (!hal_wifi_is_connected()) {
        /* WiFi still not connected → show offline */
        lv_obj_clean(np->container);
        np->state = NP_STATE_OFFLINE;
        build_wifi_offline(np->container, np);
        np->content_built = true;
        np->poll_timer = lv_timer_create(poll_ready_cb, 2000, np);
        return;
    }

    /* Reset loading state + trigger fetch */
    lv_obj_clean(np->container);
    np->state = NP_STATE_LOADING;
    np->content_built = false;
    np->loading_label = build_loading(np->container);
    podcast_model_set_net_state(&g_podcast_app, NET_STATE_IDLE, NULL);

    /* One-shot fetch timer */
    lv_timer_create(fetch_chart_trigger_cb, 100, np);

    /* Animation + timeout + poll */
    np->dot_count = 1; np->dot_dir = 1;
    np->anim_timer    = lv_timer_create(loading_anim_cb, LOADING_ANIM_INTERVAL_MS, np);
    np->timeout_timer = lv_timer_create(fetch_timeout_cb, NETWORK_FETCH_TIMEOUT_MS, np);
    np->poll_timer    = lv_timer_create(poll_ready_cb, 200, np);
}

static void build_error(lv_obj_t* parent, const char* msg, NetworkPage* np) {
    lv_obj_t* line1 = lv_label_create(parent);
    lv_label_set_text(line1, msg ? msg : tr(STR_FAILED_TO_LOAD_CONTENT));
    lv_obj_set_style_text_color(line1, lv_color_hex(0x666666), 0);
    lv_obj_set_style_text_font(line1, g_cjk_font, 0);
    /* page.container is a flex COLUMN whose default cross-align is START (left),
     * so a fixed-width 200px label sits left and lv_obj_align(CENTER) is ignored.
     * FLOATING detaches it from the flex layout, full width + centered text keeps
     * the (possibly wrapped) CJK/English message horizontally centered. */
    lv_obj_add_flag(line1, LV_OBJ_FLAG_FLOATING);
    lv_obj_set_size(line1, LV_PCT(100), LV_SIZE_CONTENT);
    lv_obj_set_style_pad_hor(line1, 10, 0);
    lv_label_set_long_mode(line1, LV_LABEL_LONG_WRAP);
    lv_obj_set_style_text_align(line1, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_align(line1, LV_ALIGN_CENTER, 0, -30);

    /* Retry button — centered below, floating */
    lv_obj_t* retry_btn = lv_button_create(parent);
    lv_obj_add_flag(retry_btn, LV_OBJ_FLAG_FLOATING);
    lv_obj_set_size(retry_btn, 120, 40);
    lv_obj_set_style_bg_color(retry_btn, lv_color_hex(0x1976D2), 0);
    lv_obj_set_style_border_width(retry_btn, 0, 0);
    lv_obj_set_style_radius(retry_btn, 8, 0);
    lv_obj_add_event_cb(retry_btn, on_retry_clicked, LV_EVENT_CLICKED, np);
    lv_obj_align(retry_btn, LV_ALIGN_CENTER, 0, 30);

    lv_obj_t* retry_label = lv_label_create(retry_btn);
    lv_label_set_text(retry_label, tr(STR_RETRY));
    lv_obj_center(retry_label);
    lv_obj_set_style_text_color(retry_label, lv_color_hex(0xFFFFFF), 0);
    lv_obj_set_style_text_font(retry_label, g_cjk_font, 0);
}

/* ── Page build ───────────────────────────────────────────────────────── */

static lv_obj_t* build_network_page(struct PodcastApp* app, void* user_data) {
    (void)user_data;
    Page page = lv_page_create(NULL, false, NULL, NULL);
    /* Reserve space for bottom tab bar (now floating).
     * Compute height arithmetically — lv_obj_get_height may return 0
     * before LVGL has performed its first layout pass. */
    int container_h = lv_display_get_vertical_resolution(lv_display_get_default())
                      - LV_STATUS_BAR_HEIGHT
                      - TAB_BAR_HEIGHT;
    lv_obj_set_height(page.container, container_h);

    /* Allocate page context (lifetime matches the page) */
    NetworkPage* np = malloc(sizeof(NetworkPage));
    memset(np, 0, sizeof(NetworkPage));
    np->container = page.container;
    s_active_net_page = np;
    if (!s_net_evt_registered) {
        app_event_register(on_artwork_ready);
        s_net_evt_registered = true;
    }

    /* ── WiFi check first — gate all network operations ── */
    if (!hal_wifi_is_connected()) {
        /* ====== No WiFi → offline hint + Open Settings button ====== */
        np->state = NP_STATE_OFFLINE;
        build_wifi_offline(page.container, np);
        np->content_built = true;
        /* Start a slow poll to detect WiFi reconnection */
        np->poll_timer = lv_timer_create(poll_ready_cb, 2000, np);
        printf("[INF] Network page built (no WiFi)\n"); fflush(stdout);
    } else {
        /* WiFi is connected — check if data already loaded */
        net_state_t st = podcast_model_get_net_state(app);
        if (st == NET_STATE_READY) {
            /* ====== Data cached → show content directly ====== */
            np->state = NP_STATE_ONLINE;
            NetworkPageCtx* ctx = malloc(sizeof(NetworkPageCtx));
            memset(ctx, 0, sizeof(NetworkPageCtx));
            np->ctx = ctx;
            build_online_content(ctx, np->container);
            np->content_built = true;
            printf("[INF] Network page built (cached)\n"); fflush(stdout);
        } else {
            /* ====== WiFi OK, no data → Loading + trigger fetch ====== */
            np->state = NP_STATE_LOADING;
            np->loading_label = build_loading(page.container);

            /* One-shot timer triggers the blocking HTTP fetch (lets UI render first) */
            lv_timer_create(fetch_chart_trigger_cb, 100, np);

            /* Animation + timeout + poll timers */
            np->dot_count = 1; np->dot_dir = 1;
            np->anim_timer    = lv_timer_create(loading_anim_cb, LOADING_ANIM_INTERVAL_MS, np);
            np->timeout_timer = lv_timer_create(fetch_timeout_cb, NETWORK_FETCH_TIMEOUT_MS, np);
            np->poll_timer    = lv_timer_create(poll_ready_cb, 200, np);

            printf("[INF] Network page built (loading, WiFi OK)\n"); fflush(stdout);
        }
    }

    /* Forward button + bottom bar (shown in all states) */
    create_forward_fab(page.screen, np);
    podcast_view_create_bottom_tab_bar(page.screen, TAB_NETWORK);

    /* Clean up timers on page teardown to avoid a crash when switching tabs */
    lv_obj_add_event_cb(page.screen, on_page_delete, LV_EVENT_DELETE, np);

    return page.screen;
}

void podcast_view_network_init_registry(struct PodcastApp* app) {
    PAGE_REGISTE(app, PAGE_NETWORK, build_network_page);
}

/* Tear down the page-level artwork listener.  The listener is registered once
 * (guarded by s_net_evt_registered) and would otherwise survive the app's
 * stop, leaving a callback that dereferences a stale s_active_net_page / the
 * memset global on a later, queued APP_EVENT_ARTWORK_READY. */
void podcast_view_network_deinit(void) {
    if (s_net_evt_registered) {
        app_event_unregister(on_artwork_ready);
        s_net_evt_registered = false;
    }
    s_active_net_page = NULL;
}
