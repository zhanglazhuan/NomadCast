/* Bounded recent-play view. Row callbacks own the displayed path snapshot. */
#include "view_recently_played.h"
#include "../app.h"
#include "../view.h"
#include "lang.h"
#include "lv_page.h"
#include "view_player.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#ifndef _WIN32
#include "play_history.h"
extern PodcastApp g_podcast_app;
typedef struct {
    lv_obj_t *content;
    play_history_entry_t entries[PLAY_HISTORY_PAGE_SIZE];
    int count, total, page;
} recent_page_ctx_t;
static void render_recent(recent_page_ctx_t *ctx, int64_t cursor, bool previous);
static void on_row_clicked(lv_event_t *e) {
    const play_history_entry_t *entry = lv_event_get_user_data(e);
    if (!entry || !entry->path[0])
        return;
    player_open_arg_t *arg = calloc(1, sizeof(*arg));
    if (!arg)
        return;
    snprintf(arg->path, sizeof(arg->path), "%s", entry->path);
    PAGE_NAVIGATE_TO((&g_podcast_app), PAGE_RECENTLY_PLAYED, PAGE_PLAYER, arg);
}
static void on_page(lv_event_t *e) {
    recent_page_ctx_t *ctx = lv_event_get_user_data(e);
    bool previous = lv_obj_get_user_data(lv_event_get_current_target_obj(e)) != NULL;
    if (!ctx->count)
        return;
    int64_t cursor = ctx->entries[previous ? 0 : ctx->count - 1].order;
    ctx->page += previous ? -1 : 1;
    render_recent(ctx, cursor, previous);
}
static void on_delete(lv_event_t *e) { free(lv_event_get_user_data(e)); }
static void render_recent(recent_page_ctx_t *ctx, int64_t cursor, bool previous) {
    /* Use a second bounded buffer so failed queries preserve displayed rows. */
    play_history_entry_t *rows = calloc(PLAY_HISTORY_PAGE_SIZE, sizeof(*rows));
    int count = 0, total = 0;
    if (!rows)
        return;
    if (!play_history_cursor_page(cursor, previous, rows, &count, &total)) {
        free(rows);
        return;
    }
    if (!count && cursor) {
        ctx->page = 0;
        if (!play_history_cursor_page(0, false, rows, &count, &total)) {
            free(rows);
            return;
        }
    }
    lv_obj_clean(ctx->content);
    memcpy(ctx->entries, rows, sizeof(ctx->entries));
    free(rows);
    ctx->count = count;
    ctx->total = total;
    if (!count) {
        lv_obj_t *label = lv_label_create(ctx->content);
        lv_label_set_text(label, tr(STR_NO_RECENT_PLAYS));
        lv_obj_set_style_text_font(label, g_cjk_font, 0);
        return;
    }
    lv_obj_t *pager = lv_obj_create(ctx->content);
    lv_obj_set_size(pager, LV_PCT(100), 40);
    lv_obj_set_style_pad_all(pager, 2, 0);
    lv_obj_set_flex_flow(pager, LV_FLEX_FLOW_ROW);
    for (int i = 0; i < 2; i++) {
        lv_obj_t *button = lv_button_create(pager);
        lv_obj_set_size(button, 60, 30);
        lv_obj_set_user_data(button, i == 0 ? ctx : NULL);
        lv_obj_t *label = lv_label_create(button);
        lv_label_set_text(label, i == 0 ? "<" : ">");
        lv_obj_center(label);
        if ((i == 0 && ctx->page == 0) || (i == 1 && count < PLAY_HISTORY_PAGE_SIZE))
            lv_obj_add_state(button, LV_STATE_DISABLED);
        lv_obj_add_event_cb(button, on_page, LV_EVENT_CLICKED, ctx);
    }
    lv_obj_t *label = lv_label_create(pager);
    lv_label_set_text_fmt(label, "%d / %d", ctx->page + 1, (total + 19) / 20);
    for (int i = 0; i < count; i++) {
        play_history_entry_t *entry = &ctx->entries[i];
        const char *title = entry->title[0] ? entry->title : strrchr(entry->path, '/');
        if (!entry->title[0])
            title = title ? title + 1 : entry->path;
        lv_obj_t *row = lv_button_create(ctx->content);
        lv_obj_set_size(row, LV_PCT(100), 56);
        lv_obj_set_flex_flow(row, LV_FLEX_FLOW_ROW);
        lv_obj_t *name = lv_label_create(row);
        lv_label_set_text(name, title);
        lv_obj_set_style_text_font(name, g_cjk_font, 0);
        lv_label_set_long_mode(name, LV_LABEL_LONG_CLIP);
        lv_obj_set_flex_grow(name, 1);
        lv_obj_t *time = lv_label_create(row);
        lv_label_set_text_fmt(time, "%d:%02d", entry->resume_sec / 60, entry->resume_sec % 60);
        lv_obj_add_event_cb(row, on_row_clicked, LV_EVENT_CLICKED, entry);
    }
}
#endif
static lv_obj_t *build_recently_played_page(struct PodcastApp *app, void *user_data) {
    (void)user_data;
    Page page =
        lv_page_create(tr(STR_RECENTLY_PLAYED), true, page_navigator_navigate_back, &app->view->page_nav);
    lv_obj_set_flex_flow(page.container, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_scroll_dir(page.container, LV_DIR_VER);
#ifndef _WIN32
    recent_page_ctx_t *ctx = calloc(1, sizeof(*ctx));
    if (!ctx)
        return page.screen;
    ctx->content = page.container;
    lv_obj_add_event_cb(page.screen, on_delete, LV_EVENT_DELETE, ctx);
    render_recent(ctx, 0, false);
#else
    lv_obj_t *label = lv_label_create(page.container);
    lv_label_set_text(label, tr(STR_NO_RECENT_PLAYS));
    lv_obj_set_style_text_font(label, g_cjk_font, 0);
#endif
    return page.screen;
}
void podcast_view_recently_played_init_registry(struct PodcastApp *app) {
    PAGE_REGISTE(app, PAGE_RECENTLY_PLAYED, build_recently_played_page);
}
